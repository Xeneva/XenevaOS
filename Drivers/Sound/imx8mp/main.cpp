/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

/*
 * imx8snd.dll -- the Verdin iMX8M Plus / Dahlia headphone jack as a sound
 * card (see imx8snd.h for the hardware).
 *
 * Bring-up order: the codec makes the I2S clocks from MCLK, and the
 * i.MX8MP only drives MCLK while the SAI transmitter is enabled. So:
 *
 *   1. AUDIOMIX clock gates (SAI1, its MCLK1, SDMA2, SPBA2)
 *   2. SAI1 configured as an I2S clock consumer
 *   3. SDMA2 channel on a ring of silent periods
 *   4. SAI1 TE + DMA requests: MCLK starts, the SDMA fills the FIFO;
 *      there is no BCLK yet, so nothing is sent
 *   5. WM8904 powered up (it needs MCLK), then made I2S master: the first
 *      frame starts with a full FIFO, left word first
 *
 * The ring: AUDIO_PERIODS periods of 1024 frames, one 32 bit FIFO word per
 * sample, one BD each, cyclic. The SDMA clears a BD's DONE when it has
 * moved that period; a 5 ms kernel timer re-arms it, putting silence in
 * every period that has nothing newer queued (an underrun is quiet).
 * write() puts a 4096 byte block (1024 frames of S16LE stereo, what the
 * sound layer hands every card) into the next free period and sleeps
 * while all are queued: the card is the clock the audio daemon runs on.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Hal/sched.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Sound/sound.h>
#include <Sync/spinlock.h>
#include <timer.h>
#include <string.h>
#include <bordoisila_io.h>
#include "imx8snd.h"

#define AUDIOMIX_PHYS     0x30E20000ULL
#define AUDIOMIX_CLKEN0   0x000
#define AUDIOMIX_SAI1_MCLK_SEL 0x300
#define CLKEN0_SAI1_IPG   (1u << 0)
#define CLKEN0_SAI1_MCLK1 (1u << 1)
#define CLKEN0_SDMA2      (1u << 26)
#define CLKEN0_SPBA2      (1u << 28)

#define AUDIO_CHANNEL       1		/* SDMA2 channel for SAI1 TX */
#define AUDIO_FRAMES        1024u	/* per period: one 4096 byte block */
#define AUDIO_PERIODS       6u
#define AUDIO_PERIOD_WORDS  (AUDIO_FRAMES * 2)
#define AUDIO_PERIOD_BYTES  (AUDIO_PERIOD_WORDS * 4)
#define AUDIO_TRACK_MS      5
#define AUDIO_WRITE_TIMEOUT_MS 200

static volatile uint32_t* audio_period[AUDIO_PERIODS];
static uint32_t audio_period_phys[AUDIO_PERIODS];
static sdma_bd_t* audio_bd;
static uint8_t audio_volume = 100;

static Spinlock* audio_lock;
static uint64_t audio_played;	/* periods the SDMA finished since start */
static uint64_t audio_written;	/* periods handed to it */
static uint64_t audio_slot_gen[AUDIO_PERIODS]; /* period index last written to a slot */
static uint32_t audio_restarts;
static bool audio_ready;
static AuSound audio_card;

uint64_t snd_now_ms() {
	return bordoisila_now_us() / 1000ULL;
}

/* sleep when the scheduler can, spin when it cannot (driver load) */
void snd_sleep_ms(uint32_t ms) {
	if (AuSchedYieldMs(ms) < 0)
		bordoisila_delay_us((uint64_t)ms * 1000ULL);
}

static uint32_t bd_flags(uint32_t slot) {
	uint32_t f = SDMA_BD_DONE | SDMA_BD_EXTD | SDMA_BD_CONT;
	if (slot == AUDIO_PERIODS - 1)
		f |= SDMA_BD_WRAP;
	return f;
}

/* hand a slot back to the SDMA; command 0: 32 bit peripheral writes */
static void bd_arm(uint32_t slot) {
	audio_bd[slot].mode = sdma_bd_mode(AUDIO_PERIOD_BYTES, bd_flags(slot), 0);
}

static void period_silence(uint32_t slot) {
	volatile uint32_t* p = audio_period[slot];
	for (uint32_t i = 0; i < AUDIO_PERIOD_WORDS; i++)
		p[i] = 0;
}

/*
 * audio_track -- count the periods the SDMA finished (DONE cleared),
 * silence those with nothing newer queued and give them back.
 * Caller holds audio_lock
 */
static void audio_track() {
	for (uint32_t n = 0; n < AUDIO_PERIODS; n++) {
		uint32_t slot = (uint32_t)(audio_played % AUDIO_PERIODS);
		uint32_t status = (audio_bd[slot].mode >> 16) & 0xFF;
		if (status & SDMA_BD_DONE)
			break;
		if (audio_slot_gen[slot] <= audio_played)
			period_silence(slot);
		bd_arm(slot);
		audio_played++;
	}
	/* stopped (it found a BD it did not own, or hit an error): go on */
	if (!sdma_running(AUDIO_CHANNEL)) {
		audio_restarts++;
		sdma_start(AUDIO_CHANNEL);
	}
	/* an underrun: the writer fell behind, start again just ahead */
	if (audio_written <= audio_played)
		audio_written = audio_played + 1;
}

static void audio_track_timer(void* param) {
	(void)param;
	if (!audio_ready)
		return;
	uint64_t f = AuAcquireSpinlockIrqSave(audio_lock);
	audio_track();
	AuReleaseSpinlockIrqRestore(audio_lock, f);
}

/*
 * audio_write -- sound layer write hook: S16LE stereo, 4096 bytes a call
 */
static int audio_write(uint8_t* buffer, size_t length) {
	if (!audio_ready || !buffer)
		return 1;
	const int16_t* in = (const int16_t*)buffer;
	uint32_t frames = (uint32_t)(length / 4);
	if (frames > AUDIO_FRAMES)
		frames = AUDIO_FRAMES;

	/* wait for a free period; this paces the audio daemon */
	uint64_t start = snd_now_ms();
	uint64_t f;
	for (;;) {
		f = AuAcquireSpinlockIrqSave(audio_lock);
		audio_track();
		if (audio_written - audio_played < AUDIO_PERIODS - 1)
			break;
		AuReleaseSpinlockIrqRestore(audio_lock, f);
		if (snd_now_ms() - start > AUDIO_WRITE_TIMEOUT_MS) {
			UARTDebugOut("[imx8snd]: SDMA stopped advancing (%d restarts), block dropped \r\n",
						 audio_restarts);
			return 1;
		}
		snd_sleep_ms(2);
	}
	uint64_t index = audio_written++;
	uint32_t slot = (uint32_t)(index % AUDIO_PERIODS);
	audio_slot_gen[slot] = index;
	AuReleaseSpinlockIrqRestore(audio_lock, f);

	/* one FIFO word per sample, the sample in bits 15..0 */
	volatile uint32_t* out = audio_period[slot];
	uint32_t vol = audio_volume;
	for (uint32_t i = 0; i < frames * 2; i++) {
		int32_t s = in[i];
		if (vol < 100)
			s = (s * (int32_t)vol) / 100;
		out[i] = (uint32_t)(uint16_t)(int16_t)s;
	}
	for (uint32_t i = frames * 2; i < AUDIO_PERIOD_WORDS; i++)
		out[i] = 0;
	return 0;
}

static int audio_read(uint8_t* buffer, size_t length) {
	(void)buffer;
	(void)length;
	return 0;
}

/* the stream runs for good (silence when idle): no pop at start / stop */
static int audio_start() {
	return 0;
}

static int audio_stop() {
	return 0;
}

static int audio_set_vol(uint8_t vol) {
	audio_volume = vol > 100 ? 100 : vol;
	return 0;
}

static int audio_control(void* data, int code) {
	(void)data;
	(void)code;
	return 0;
}

/* AUDIOMIX blk-ctrl: the SAI1 bus and MCLK1 gates (MCLK1 = the SAI1
 * clock root), SDMA2 and the SPBA2 bus behind which SAI1 sits */
static bool audiomix_gates() {
	volatile uint8_t* mix = (volatile uint8_t*)AuMapMMIO(AUDIOMIX_PHYS, 1);
	if (!mix)
		return false;
	bordoisila_mod32(mix, AUDIOMIX_SAI1_MCLK_SEL, 0x1u, 0);
	bordoisila_mod32(mix, AUDIOMIX_CLKEN0, 0,
					 CLKEN0_SAI1_IPG | CLKEN0_SAI1_MCLK1 | CLKEN0_SDMA2 | CLKEN0_SPBA2);
	bordoisila_dsb();
	return true;
}

/* the ring: periods below 4 GiB (32 bit SDMA addresses), uncached */
static bool ring_alloc() {
	uint32_t pages = (AUDIO_PERIODS * AUDIO_PERIOD_BYTES) / PAGE_SIZE;
	uint64_t phys = AuPmmngrAllocPages(pages, 1, 0xFFFFFFFFULL, AURORA_PAGE_KERNEL);
	if (phys == PMM_INVALID_PHYS || phys + (uint64_t)pages * PAGE_SIZE > 0x100000000ULL)
		return false;
	volatile uint8_t* base = (volatile uint8_t*)AuMapMMIO(phys, pages);
	if (!base)
		return false;
	uint32_t bd_phys;
	audio_bd = sdma_bds(&bd_phys);
	for (uint32_t i = 0; i < AUDIO_PERIODS; i++) {
		audio_period[i] = (volatile uint32_t*)(base + i * AUDIO_PERIOD_BYTES);
		audio_period_phys[i] = (uint32_t)(phys + i * AUDIO_PERIOD_BYTES);
		period_silence(i);
		audio_bd[i].buffer_addr = audio_period_phys[i];
		audio_bd[i].ext_buffer_addr = 0;
		bd_arm(i);
	}
	return true;
}

/* the first periods move and frames arrive: wait up to timeout_ms */
static bool stream_moving(uint32_t timeout_ms) {
	uint64_t t = snd_now_ms();
	while (snd_now_ms() - t < timeout_ms) {
		uint64_t f = AuAcquireSpinlockIrqSave(audio_lock);
		audio_track();
		uint64_t played = audio_played;
		AuReleaseSpinlockIrqRestore(audio_lock, f);
		if (played >= 2)
			return true;
		snd_sleep_ms(2);
	}
	return false;
}

static bool imx8snd_initialize() {
	if (audio_ready)
		return true;
	audio_lock = AuCreateSpinlock(false);

	if (!audiomix_gates() || !sai_init() || !imx_i2c_init())
		return false;
	if (!wm8904_probe())
		return false;
	if (!sdma_init())
		return false;
	if (!ring_alloc()) {
		UARTDebugOut("[imx8snd]: no memory below 4 GiB for the audio ring \r\n");
		return false;
	}
	uint32_t bd_phys;
	sdma_bds(&bd_phys);
	if (!sdma_setup_tx(AUDIO_CHANNEL, SDMA_SAI1_TX_EVENT, (uint32_t)(SAI1_PHYS + SAI_TDR0),
					   SAI_BURST_WORDS * 4, bd_phys))
		return false;
	audio_played = 0;
	audio_written = 1;
	memset(audio_slot_gen, 0, sizeof(audio_slot_gen));

	/* DMA first, then the transmitter (MCLK on): the FIFO fills while
	 * there is no bit clock yet */
	sdma_start(AUDIO_CHANNEL);
	sai_start();
	bordoisila_delay_us(1000);
	uint32_t prefill = sai_fifo_level();

	if (!wm8904_power_up())
		return false;
	sai_clear_flags();
	wm8904_set_master();

	if (!stream_moving(200)) {
		uint32_t csr = sai_status();
		if (!(csr & SAI_CSR_WSF))
			UARTDebugOut("[imx8snd]: no frame clock from the WM8904 (SAI1 TCSR %x): MCLK? \r\n",
						 csr);
		else
			UARTDebugOut("[imx8snd]: frames arrive but the SDMA does not feed SAI1 (TCSR %x, "
						 "FIFO %d words) \r\n",
						 csr, sai_fifo_level());
		sdma_dump(AUDIO_CHANNEL);
		return false;
	}
	wm8904_unmute();
	if (sai_status() & SAI_CSR_FEF)
		UARTDebugOut("[imx8snd]: SAI1 FIFO underran during start-up \r\n");

	memset(&audio_card, 0, sizeof(audio_card));
	{
		static const char name[] = "imx8mp-wm8904";
		for (unsigned i = 0; i < sizeof(name); i++)
			audio_card.name[i] = name[i];
	}
	audio_card.write = audio_write;
	audio_card.read = audio_read;
	audio_card.start_output = audio_start;
	audio_card.stop_output = audio_stop;
	audio_card.set_vol = audio_set_vol;
	audio_card.control = audio_control;
	audio_card._force_write = true;

	audio_ready = true;
	AuroraTimerStartPeriodic(AUDIO_TRACK_MS, audio_track_timer, NULL);
	if (AuSoundRegisterCard(&audio_card)) {
		audio_ready = false;
		UARTDebugOut("[imx8snd]: sound layer refused the card \r\n");
		return false;
	}
	UARTDebugOut("[imx8snd]: headphone jack ready, %d Hz, WM8904 + SAI1 + SDMA2 ch%d "
				 "(FIFO prefill %d words) \r\n",
				 SND_RATE, AUDIO_CHANNEL, prefill);
	return true;
}

/*
 * AuDriverMain -- driver entry, from the driver manager (/board.cnf),
 * after the sound layer and the kernel timers are up
 */
AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	return imx8snd_initialize() ? 0 : 1;
}

/*
 * AuDriverUnload -- the SDMA keeps reading the ring, so the driver stays
 * resident
 */
AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 0;
}
