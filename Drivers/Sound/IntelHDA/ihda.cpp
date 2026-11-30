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
 * Intel High Definition Audio controller driver (ihda.dll).
 *
 * Playback model, matched to the Aurora sound layer (Sound/sndcore.c):
 * DeodhaiAudio writes 4 KiB blocks of 48 kHz, 16 bit stereo PCM to
 * /dev/sound, and a _force_write card's write() is called with each one.
 * The output stream DMAs a ring of HDA_PERIODS such blocks. write() copies
 * the block into the period after the last one written, waiting while it
 * is already HDA_MAX_AHEAD periods ahead of the hardware -- so it returns
 * at the rate the codec plays, which paces the mixer.
 *
 * The mixer stops writing when nothing plays. The stream's interrupt on
 * completion of each period zeroes the periods played since the last one,
 * so the ring never loops old audio, and stops the stream once a whole
 * ring went by without a write. The next write starts it again.
 *
 * DMA memory (command rings, BDL, ring) is mapped uncached, so the driver
 * needs no cache maintenance on any architecture.
 */

#include <Drivers/uart.h>
#include <aucon.h>
#include <stdint.h>
#include <pcie.h>
#include <Hal/lowlevel.h>
#include <Hal/cpu.h>
#include <Hal/irqctl.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Mm/kmalloc.h>
#include <audrv.h>
#include <Sound/sound.h>
#include <string.h>
#include <_null.h>
#include "ihda.h"
#include "codec.h"

HDAudio g_hda;
static AuSound* g_card;

/* ---- register access ---- */
static inline uint8_t rd8(uint32_t r) {
	return *(volatile uint8_t*)(g_hda.mmio + r);
}
static inline uint16_t rd16(uint32_t r) {
	return *(volatile uint16_t*)(g_hda.mmio + r);
}
static inline uint32_t rd32(uint32_t r) {
	return *(volatile uint32_t*)(g_hda.mmio + r);
}
static inline void wr8(uint32_t r, uint8_t v) {
	*(volatile uint8_t*)(g_hda.mmio + r) = v;
}
static inline void wr16(uint32_t r, uint16_t v) {
	*(volatile uint16_t*)(g_hda.mmio + r) = v;
}
static inline void wr32(uint32_t r, uint32_t v) {
	*(volatile uint32_t*)(g_hda.mmio + r) = v;
}

/* wait until (reg & mask) == value, 8/16/32 bit register, up to `us` */
static bool wait8(uint32_t r, uint8_t mask, uint8_t value, uint32_t us) {
	for (uint32_t t = 0; t < us; t += 10) {
		if ((rd8(r) & mask) == value)
			return true;
		AA64SleepUS(10);
	}
	return (rd8(r) & mask) == value;
}
static bool wait16(uint32_t r, uint16_t mask, uint16_t value, uint32_t us) {
	for (uint32_t t = 0; t < us; t += 10) {
		if ((rd16(r) & mask) == value)
			return true;
		AA64SleepUS(10);
	}
	return (rd16(r) & mask) == value;
}
static bool wait32(uint32_t r, uint32_t mask, uint32_t value, uint32_t us) {
	for (uint32_t t = 0; t < us; t += 10) {
		if ((rd32(r) & mask) == value)
			return true;
		AA64SleepUS(10);
	}
	return (rd32(r) & mask) == value;
}

/* physically contiguous, uncached DMA memory */
static void* dma_alloc(uint32_t pages, uint64_t* phys) {
	uint64_t ceiling = g_hda.addr64 ? 0 : 0xFFFFFFFFULL;
	uint64_t p = AuPmmngrAllocPages(pages, 1, ceiling, AURORA_PAGE_NORMAL);
	if (!p || p == (uint64_t)-1)
		return NULL;
	void* v = AuMapMMIO(p, pages);
	if (!v)
		return NULL;
	memset(v, 0, (size_t)pages * PAGE_SIZE);
	*phys = p;
	return v;
}

/* ---- controller reset and command rings (spec 4.2, 4.4.1, 4.4.2) ---- */

static bool hda_reset() {
	wr8(HDA_CORBCTL, 0);
	wr8(HDA_RIRBCTL, 0);
	wait8(HDA_CORBCTL, HDA_CORBCTL_RUN, 0, 1000);
	wait8(HDA_RIRBCTL, HDA_RIRBCTL_RUN, 0, 1000);
	for (int i = 0; i < g_hda.iss + g_hda.oss; i++)
		wr8(HDA_SD_BASE(i) + HDA_SD_CTL, 0);

	wr32(HDA_GCTL, rd32(HDA_GCTL) & ~HDA_GCTL_CRST);
	if (!wait32(HDA_GCTL, HDA_GCTL_CRST, 0, 100000))
		return false;
	AA64SleepUS(100);
	wr32(HDA_GCTL, rd32(HDA_GCTL) | HDA_GCTL_CRST);
	if (!wait32(HDA_GCTL, HDA_GCTL_CRST, HDA_GCTL_CRST, 100000))
		return false;
	/* codecs request their address within 521 us of the reset release */
	AA64SleepMS(2);
	return true;
}

static uint32_t ring_size(uint32_t reg, uint32_t* entries) {
	uint8_t caps = rd8(reg);
	if (caps & (1 << 6)) {
		*entries = 256;
		return 2;
	}
	if (caps & (1 << 5)) {
		*entries = 16;
		return 1;
	}
	*entries = 2;
	return 0;
}

static bool hda_setup_rings() {
	/* CORB: one page holds 256 4-byte verbs */
	uint32_t sz = ring_size(HDA_CORBSIZE, &g_hda.corb_entries);
	wr8(HDA_CORBSIZE, (rd8(HDA_CORBSIZE) & ~3) | sz);
	wr32(HDA_CORBLBASE, (uint32_t)g_hda.corb_phys);
	wr32(HDA_CORBUBASE, (uint32_t)(g_hda.corb_phys >> 32));
	wr16(HDA_CORBWP, 0);
	/* read pointer reset: set, wait for it to read back, clear */
	wr16(HDA_CORBRP, HDA_CORBRP_RST);
	wait16(HDA_CORBRP, HDA_CORBRP_RST, HDA_CORBRP_RST, 1000);
	wr16(HDA_CORBRP, 0);
	wait16(HDA_CORBRP, HDA_CORBRP_RST, 0, 1000);
	wr8(HDA_CORBCTL, HDA_CORBCTL_RUN);

	/* RIRB: 256 8-byte responses */
	sz = ring_size(HDA_RIRBSIZE, &g_hda.rirb_entries);
	wr8(HDA_RIRBSIZE, (rd8(HDA_RIRBSIZE) & ~3) | sz);
	wr32(HDA_RIRBLBASE, (uint32_t)g_hda.rirb_phys);
	wr32(HDA_RIRBUBASE, (uint32_t)(g_hda.rirb_phys >> 32));
	wr16(HDA_RIRBWP, HDA_RIRBWP_RST);
	wr16(HDA_RINTCNT, 1);
	g_hda.rirb_rp = 0;
	/* responses are polled (INTCTL.CIE stays off, so no interrupt is
	 * raised), but RINTCTL must be on: the response interrupt flag it sets
	 * every RINTCNT responses is what the driver acknowledges, and some
	 * controllers (QEMU's) stop processing the CORB until it is */
	wr8(HDA_RIRBCTL, HDA_RIRBCTL_RUN | HDA_RIRBCTL_RINTCTL);
	return wait8(HDA_CORBCTL, HDA_CORBCTL_RUN, HDA_CORBCTL_RUN, 1000);
}

uint32_t HDACodecCommand(int cad, int nid, uint32_t verb) {
	uint32_t v = ((uint32_t)(cad & 0xF) << 28) | ((uint32_t)(nid & 0xFF) << 20) | (verb & 0xFFFFF);
	uint32_t wp = (rd16(HDA_CORBWP) + 1) % g_hda.corb_entries;
	g_hda.corb[wp] = v;
	dsb_ish();
	wr16(HDA_CORBWP, (uint16_t)wp);

	/* up to 100 ms for the response; unsolicited responses are skipped */
	for (int t = 0; t < 10000; t++) {
		uint32_t rwp = rd16(HDA_RIRBWP) & 0xFF;
		while (g_hda.rirb_rp != rwp) {
			g_hda.rirb_rp = (g_hda.rirb_rp + 1) % g_hda.rirb_entries;
			uint32_t resp = g_hda.rirb[g_hda.rirb_rp * 2];
			uint32_t ex = g_hda.rirb[g_hda.rirb_rp * 2 + 1];
			wr8(HDA_RIRBSTS, HDA_RIRBSTS_CLEAR);
			if (ex & HDA_RIRB_UNSOL)
				continue;
			return resp;
		}
		AA64SleepUS(10);
	}
	UARTDebugOut("[ihda]: no response to verb %x\r\n", v);
	return 0xFFFFFFFF;
}

/* ---- the output stream (spec 3.3.35+, 4.5) ---- */

static inline uint32_t hw_period() {
	return (rd32(g_hda.sd + HDA_SD_LPIB) % HDA_RING_BYTES) / HDA_PERIOD_BYTES;
}

static bool hda_setup_stream() {
	g_hda.out_sd = g_hda.iss; /* first output stream descriptor */
	g_hda.sd = HDA_SD_BASE(g_hda.out_sd);
	uint32_t sd = g_hda.sd;

	wr8(sd + HDA_SD_CTL, 0);
	wait8(sd + HDA_SD_CTL, HDA_SDCTL_RUN, 0, 10000);
	wr8(sd + HDA_SD_CTL, HDA_SDCTL_SRST);
	if (!wait8(sd + HDA_SD_CTL, HDA_SDCTL_SRST, HDA_SDCTL_SRST, 10000))
		return false;
	wr8(sd + HDA_SD_CTL, 0);
	if (!wait8(sd + HDA_SD_CTL, HDA_SDCTL_SRST, 0, 10000))
		return false;
	wr8(sd + HDA_SD_STS, HDA_SDSTS_ALL);

	for (int i = 0; i < HDA_PERIODS; i++) {
		g_hda.bdl[i].addr = g_hda.ring_phys + (uint64_t)i * HDA_PERIOD_BYTES;
		g_hda.bdl[i].length = HDA_PERIOD_BYTES;
		g_hda.bdl[i].flags = HDA_BDL_IOC;
	}
	dsb_ish();
	wr32(sd + HDA_SD_CBL, HDA_RING_BYTES);
	wr16(sd + HDA_SD_LVI, HDA_PERIODS - 1);
	wr32(sd + HDA_SD_BDPL, (uint32_t)g_hda.bdl_phys);
	wr32(sd + HDA_SD_BDPU, (uint32_t)(g_hda.bdl_phys >> 32));
	wr16(sd + HDA_SD_FMT, HDA_FMT_48K_S16_STEREO);
	wr8(sd + HDA_SD_CTL2, HDA_STREAM_TAG << 4);
	wr8(sd + HDA_SD_CTL, HDA_SDCTL_IOCE);
	return true;
}

/* the DMA position, unwrapped; sampled at least once per period (stream
 * interrupt, writes), so it never misses a whole ring */
static uint64_t hw_update() {
	uint32_t cur = hw_period();
	g_hda.hw += (cur + HDA_PERIODS - g_hda.hw_last) % HDA_PERIODS;
	g_hda.hw_last = cur;
	return g_hda.hw;
}

/* Zero the periods the DMA engine is done with, so a ring that is not
 * refilled plays silence instead of old audio. Only the periods right
 * behind the position are touched: up to HDA_MAX_AHEAD periods in front
 * of it hold queued audio, and the ring indexes repeat every HDA_PERIODS. */
#define HDA_SILENCE_BEHIND (HDA_PERIODS - HDA_MAX_AHEAD - 1)

/* ring slot of absolute period p */
static inline uint32_t ring_index(uint64_t p) {
	return (uint32_t)((g_hda.base + p) % HDA_PERIODS);
}

static void silence_played(uint64_t hw) {
	uint64_t first = hw > HDA_SILENCE_BEHIND ? hw - HDA_SILENCE_BEHIND : 0;
	if (g_hda.cleared < first)
		g_hda.cleared = first;
	for (; g_hda.cleared < hw; g_hda.cleared++)
		memset(g_hda.ring + ring_index(g_hda.cleared) * HDA_PERIOD_BYTES, 0, HDA_PERIOD_BYTES);
}

static void stream_start() {
	memset(g_hda.ring, 0, HDA_RING_BYTES);
	g_hda.hw_last = hw_period();
	g_hda.base = g_hda.hw_last;
	g_hda.hw = 0;
	g_hda.cleared = 0;
	g_hda.wr = 1;
	g_hda.underruns = 0;
	g_hda.periods = 0;
	wr8(g_hda.sd + HDA_SD_STS, HDA_SDSTS_ALL);
	wr8(g_hda.sd + HDA_SD_CTL, rd8(g_hda.sd + HDA_SD_CTL) | HDA_SDCTL_RUN);
	g_hda.running = true;
}

static void stream_stop() {
	wr8(g_hda.sd + HDA_SD_CTL, rd8(g_hda.sd + HDA_SD_CTL) & ~HDA_SDCTL_RUN);
	g_hda.running = false;
}

/* a period completed: silence what was played; once everything written
 * has played and HDA_STOP_IDLE silent periods followed, stop the stream */
#define HDA_STOP_IDLE 4

static void hda_interrupt(int spi) {
	(void)spi;
	uint32_t sts = rd32(HDA_INTSTS);
	if (!(sts & (1u << g_hda.out_sd)))
		return;
	wr8(g_hda.sd + HDA_SD_STS, HDA_SDSTS_ALL);
	if (!g_hda.running)
		return;
	uint64_t hw = hw_update();
	silence_played(hw);
	if (hw >= g_hda.wr + HDA_STOP_IDLE) {
		stream_stop();
		UARTDebugOut("[ihda]: idle, stream stopped after %d periods, %d underruns\r\n",
					 g_hda.periods,
					 g_hda.underruns);
	}
}

/* ---- the sound card ---- */

static int hda_write(uint8_t* buffer, size_t length) {
	if (!g_hda.ready || !buffer)
		return 1;
	if (length > HDA_PERIOD_BYTES)
		length = HDA_PERIOD_BYTES;
	if (!g_hda.running)
		stream_start();

	/* wait for room: at most HDA_MAX_AHEAD periods queued. A writer the
	 * DMA engine caught up with (underrun) continues right after it. */
	for (uint32_t waited = 0;; waited += 50) {
		uint64_t hw = hw_update();
		silence_played(hw);
		if (g_hda.wr <= hw) {
			if (g_hda.periods)
				g_hda.underruns++;
			g_hda.wr = hw + 1;
			break;
		}
		if (g_hda.wr - hw <= HDA_MAX_AHEAD || !g_hda.running)
			break;
		if (waited > 250000) { /* the stream stalled: never block for good */
			UARTDebugOut("[ihda]: stream stalled, restarting\r\n");
			stream_stop();
			stream_start();
			break;
		}
		AA64SleepUS(50);
	}

	uint8_t* dst = g_hda.ring + ring_index(g_hda.wr) * HDA_PERIOD_BYTES;
	memcpy(dst, buffer, length);
	if (length < HDA_PERIOD_BYTES)
		memset(dst + length, 0, HDA_PERIOD_BYTES - length);
	dsb_ish();
	g_hda.wr++;
	g_hda.periods++;
	return 0;
}

static int hda_read(uint8_t* buffer, size_t length) {
	(void)buffer;
	(void)length;
	return 0;
}

static int hda_start_output() {
	if (g_hda.ready && !g_hda.running)
		stream_start();
	return 0;
}

static int hda_stop_output() {
	if (g_hda.running)
		stream_stop();
	return 0;
}

static int hda_set_volume(uint8_t vol) {
	HDACodecSetVolume(vol);
	return 0;
}

AU_EXTERN AU_EXPORT int AuDriverUnload() {
	if (g_card) {
		AuSoundUnregisterCard(g_card);
		kfree(g_card);
		g_card = NULL;
	}
	if (g_hda.mmio) {
		stream_stop();
		wr32(HDA_INTCTL, 0);
	}
	g_hda.ready = false;
	return 0;
}

AU_EXTERN AU_EXPORT int AuDriverMain(AuDriver* drv) {
	int bus = drv->bus, dev = drv->dev, func = drv->func;
	memset(&g_hda, 0, sizeof(g_hda));
	g_card = NULL;

	uint64_t device = AuPCIEScanClass(drv->classCode, drv->subClassCode, &bus, &dev, &func);
	if (!device || device == 0xFFFFFFFFFFFFFFFFULL) {
		UARTDebugOut("[ihda]: no HD audio controller\r\n");
		return 1;
	}
	uint32_t vendor = AuPCIERead(device, PCI_VENDOR_ID, bus, dev, func);
	uint32_t devid = AuPCIERead(device, PCI_DEVICE_ID, bus, dev, func);

	/* memory space + bus master; traffic class 0 (TCSEL, spec 3.2.2) */
	uint32_t command = AuPCIERead(device, PCI_COMMAND, bus, dev, func);
	AuPCIEWrite(device, PCI_COMMAND, command | 0x6, bus, dev, func);
	uint64_t tcsel = AuPCIERead64(device, 0x44, 1, bus, dev, func);
	AuPCIEWrite64(device, 0x44, 1, tcsel & 0xF8, bus, dev, func);

	size_t barsz = 0;
	uint64_t bar = AuPCIEReadBAR(device, bus, dev, func, 0, &barsz);
	if (!bar) {
		UARTDebugOut("[ihda]: BAR0 not assigned\r\n");
		return 1;
	}
	size_t pages = barsz ? (barsz + PAGE_SIZE - 1) / PAGE_SIZE : 4;
	if (pages < 4)
		pages = 4;
	g_hda.mmio = (volatile uint8_t*)AuMapMMIO(bar, pages);

	uint16_t gcap = rd16(HDA_GCAP);
	g_hda.addr64 = gcap & HDA_GCAP_64OK;
	g_hda.iss = HDA_GCAP_ISS(gcap);
	g_hda.oss = HDA_GCAP_OSS(gcap);
	AuTextOut("[ihda]: HD audio %x:%x, version %d.%d, %d in / %d out streams\r\n",
			  vendor,
			  devid,
			  rd8(HDA_VMAJ),
			  rd8(HDA_VMIN),
			  g_hda.iss,
			  g_hda.oss);
	if (g_hda.oss == 0) {
		UARTDebugOut("[ihda]: controller has no output stream\r\n");
		return 1;
	}

	g_hda.corb = (volatile uint32_t*)dma_alloc(1, &g_hda.corb_phys);
	g_hda.rirb = (volatile uint32_t*)dma_alloc(1, &g_hda.rirb_phys);
	g_hda.bdl = (volatile HDABDLEntry*)dma_alloc(1, &g_hda.bdl_phys);
	g_hda.ring = (uint8_t*)dma_alloc(HDA_RING_BYTES / PAGE_SIZE, &g_hda.ring_phys);
	if (!g_hda.corb || !g_hda.rirb || !g_hda.bdl || !g_hda.ring) {
		UARTDebugOut("[ihda]: out of DMA memory\r\n");
		return 1;
	}

	if (!hda_reset()) {
		UARTDebugOut("[ihda]: controller reset timed out\r\n");
		return 1;
	}
	if (!hda_setup_rings()) {
		UARTDebugOut("[ihda]: command rings did not start\r\n");
		return 1;
	}

	/* the first codec that has an output path */
	uint16_t codecs = rd16(HDA_STATESTS);
	wr16(HDA_STATESTS, codecs);
	int outputs = 0;
	for (int cad = 0; cad < 15 && !outputs; cad++) {
		if (codecs & (1u << cad))
			outputs = HDACodecInitialise(cad);
	}
	if (!outputs) {
		AuTextOut("[ihda]: no codec with an output path (codec mask %x)\r\n", codecs);
		return 1;
	}

	if (!hda_setup_stream()) {
		UARTDebugOut("[ihda]: output stream reset timed out\r\n");
		return 1;
	}

	/* stream interrupts over MSI: needed to silence played periods */
	g_hda.irq = AuGICAllocateSPI();
	if (g_hda.irq >= 0 && AuPCIEAllocMSI(device, g_hda.irq, bus, dev, func)) {
		GICRegisterSPIHandler((void*)&hda_interrupt, g_hda.irq);
		GICEnableSPIIRQ(g_hda.irq);
		wr32(HDA_INTCTL, HDA_INTCTL_GIE | (1u << g_hda.out_sd));
	} else {
		UARTDebugOut("[ihda]: no MSI: played periods are not silenced\r\n");
	}

	g_hda.ready = true;

	AuSound* card = (AuSound*)kmalloc(sizeof(AuSound));
	memset(card, 0, sizeof(AuSound));
	strcpy(card->name, "intel-hda");
	card->write = &hda_write;
	card->read = &hda_read;
	card->start_output = &hda_start_output;
	card->stop_output = &hda_stop_output;
	card->set_vol = &hda_set_volume;
	card->_force_write = 1;
	if (AuSoundRegisterCard(card)) {
		kfree(card);
		g_hda.ready = false;
		return 1;
	}
	g_card = card;
	AuTextOut("[ihda]: %d output path(s), 48 kHz 16 bit stereo on stream %d\r\n",
			  outputs,
			  g_hda.out_sd);
	return 0;
}
