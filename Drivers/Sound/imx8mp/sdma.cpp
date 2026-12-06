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
 * SDMA2, the AUDIOMIX smart DMA engine: a small RISC core running channel
 * scripts. Only the scripts in its ROM are used, so no firmware file is
 * needed: mcu_2_shp copies memory to a peripheral on the shared
 * peripheral bus (SPBA, where the AUDIOMIX SAIs sit), one watermark worth
 * of data per request from the peripheral.
 *
 * How the host drives it:
 *   - a channel control block (CCB) per channel in memory, pointed at by
 *     C0PTR: the channel's first and current buffer descriptor
 *   - buffer descriptors (BD): a count, status bits and a 32 bit buffer
 *     address. DONE means "the SDMA owns it"; the script clears DONE when
 *     the buffer is moved and goes on to the next BD (CONT), back to the
 *     first after WRAP, and stops at a BD it does not own
 *   - channel 0 runs the boot script: given a BD with command SETDM it
 *     copies a block of memory into the engine's data RAM, which is how a
 *     channel's context (script start, registers) is loaded
 *   - CHNENBL[event] picks the channels a peripheral request wakes,
 *     HSTART / STATSTOP start and stop channels, CHNPRI their priority
 *
 * The SDMA reaches memory below 4 GiB only (32 bit BD addresses). All the
 * memory it shares with the CPU here is mapped uncached.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <bordoisila_io.h>
#include "imx8snd.h"

#define SDMA_C0PTR      0x000
#define SDMA_INTR       0x004
#define SDMA_STATSTOP   0x008
#define SDMA_HSTART     0x00C
#define SDMA_EVTOVR     0x010
#define SDMA_DSPOVR     0x014
#define SDMA_HOSTOVR    0x018
#define SDMA_EVTPEND    0x01C
#define SDMA_EVTERR     0x028
#define SDMA_PSW        0x030
#define SDMA_CONFIG     0x038
#define SDMA_CHN0ADDR   0x05C
#define SDMA_CHNPRI(ch) (0x100 + 4 * (ch))
#define SDMA_CHNENBL(ev) (0x200 + 4 * (ev))

#define SDMA_CHANNELS   32
#define SDMA_EVENTS     48

#define CONFIG_ACR      (1u << 4)	/* core clock = AHB clock (both 400 MHz) */
#define CONFIG_CSM_DYN  3u			/* dynamic context switching */

/* channel 0 BD commands */
#define C0_SETDM        0x01		/* host memory -> SDMA data memory */

/* SDMA ROM script entry points (the i.MX7D / i.MX8M ROM) */
#define SDMA_ROM_MCU_2_SHP 962

/* channel context, as the boot script loads it: 32 words per channel (2
 * state words, r0..r7, 14 address / data registers, 8 scratch; CHN0ADDR's
 * SMSZ bit selects this size) at data memory word 2048 + 32 * channel */
#define CTX_WORDS       32
#define CTX_DATA_BASE   2048
#define CTX_PC          0			/* word 0, bits 13..0: script start */
#define CTX_GREG(n)     (2 + (n))	/* general registers r0..r7 */

/* layout of the shared page */
#define PAGE_CCB        0x000		/* 32 channels * 16 bytes */
#define PAGE_CTX        0x200		/* one context image, 128 bytes */
#define PAGE_BD0        0x300		/* channel 0's BD */
#define PAGE_BDS        0x400		/* the data channel's BDs */

static volatile uint8_t* sdma;
static volatile uint8_t* shared;
static uint32_t shared_phys;

static inline uint32_t rd(uint32_t off) {
	return bordoisila_rd32(sdma, off);
}

static inline void wr(uint32_t off, uint32_t v) {
	bordoisila_wr32_sync(sdma, off, v);
}

static inline volatile uint32_t* shared_word(uint32_t off) {
	return (volatile uint32_t*)(shared + off);
}

static void ccb_set(uint32_t channel, uint32_t bd_phys) {
	volatile uint32_t* ccb = shared_word(PAGE_CCB + 16 * channel);
	ccb[0] = bd_phys; /* current BD */
	ccb[1] = bd_phys; /* first BD */
	ccb[2] = 0;
	ccb[3] = 0;
}

/* who may start a channel: events (EVTOVR clear: the channel waits for
 * its peripheral), the host (HOSTOVR clear: HSTART needed); DSP unused */
static void ownership(uint32_t channel, bool event_driven) {
	uint32_t bit = 1u << channel;
	uint32_t evt = rd(SDMA_EVTOVR);
	wr(SDMA_EVTOVR, event_driven ? (evt & ~bit) : (evt | bit));
	wr(SDMA_HOSTOVR, rd(SDMA_HOSTOVR) & ~bit);
	wr(SDMA_DSPOVR, rd(SDMA_DSPOVR) | bit);
}

/* run channel 0 on its BD and wait for it to finish */
static bool run_channel0() {
	wr(SDMA_HSTART, 1u);
	uint64_t start = bordoisila_now_us();
	while (rd(SDMA_STATSTOP) & 1u) {
		if (bordoisila_now_us() - start > 10000)
			return false;
	}
	/* from the first channel 0 run on, contexts switch dynamically */
	if ((rd(SDMA_CONFIG) & CONFIG_CSM_DYN) == 0)
		wr(SDMA_CONFIG, rd(SDMA_CONFIG) | CONFIG_CSM_DYN);
	return true;
}

/**
 * @brief sdma_init -- the engine with channel 0 ready to load contexts
 */
bool sdma_init() {
	sdma = (volatile uint8_t*)AuMapMMIO(SDMA2_PHYS, 2);
	uint64_t p = AuPmmngrAllocPages(1, 1, 0xFFFFFFFFULL, AURORA_PAGE_KERNEL);
	if (!sdma || p == PMM_INVALID_PHYS || p > 0xFFFFF000ULL) {
		UARTDebugOut("[imx8snd]: no memory below 4 GiB for the SDMA \r\n");
		return false;
	}
	shared_phys = (uint32_t)p;
	shared = (volatile uint8_t*)AuMapMMIO(p, 1);
	for (uint32_t i = 0; i < 4096; i += 4)
		*shared_word(i) = 0;

	/* stopped while it is set up */
	wr(SDMA_C0PTR, 0);
	wr(SDMA_STATSTOP, 0xFFFFFFFFu);
	for (uint32_t ev = 0; ev < SDMA_EVENTS; ev++)
		wr(SDMA_CHNENBL(ev), 0);
	for (uint32_t ch = 0; ch < SDMA_CHANNELS; ch++)
		wr(SDMA_CHNPRI(ch), 0);
	wr(SDMA_INTR, 0xFFFFFFFFu);

	ccb_set(0, shared_phys + PAGE_BD0);
	ownership(0, false);
	wr(SDMA_CHN0ADDR, 0x4050);
	/* static context switching until channel 0 has run once */
	wr(SDMA_CONFIG, CONFIG_ACR);
	wr(SDMA_C0PTR, shared_phys + PAGE_CCB);
	wr(SDMA_CHNPRI(0), 7);
	return true;
}

/**
 * @brief sdma_bds -- where the data channel's BDs live (shared page)
 */
sdma_bd_t* sdma_bds(uint32_t* phys) {
	*phys = shared_phys + PAGE_BDS;
	return (sdma_bd_t*)(shared + PAGE_BDS);
}

/* load a channel's context through channel 0 */
static bool load_context(uint32_t channel, uint32_t pc, uint32_t event_mask_lo,
						 uint32_t event_mask_hi, uint32_t shp_addr, uint32_t watermark) {
	volatile uint32_t* ctx = shared_word(PAGE_CTX);
	for (uint32_t i = 0; i < CTX_WORDS; i++)
		ctx[i] = 0;
	ctx[CTX_PC] = pc & 0x3FFF;
	ctx[CTX_GREG(0)] = event_mask_hi;
	ctx[CTX_GREG(1)] = event_mask_lo;
	ctx[CTX_GREG(6)] = shp_addr;
	ctx[CTX_GREG(7)] = watermark;

	volatile sdma_bd_t* bd0 = (volatile sdma_bd_t*)(shared + PAGE_BD0);
	bd0->buffer_addr = shared_phys + PAGE_CTX;
	bd0->ext_buffer_addr = CTX_DATA_BASE + CTX_WORDS * channel;
	bd0->mode = sdma_bd_mode(CTX_WORDS, SDMA_BD_DONE | SDMA_BD_WRAP | SDMA_BD_EXTD, C0_SETDM);
	bordoisila_dsb();
	return run_channel0();
}

/**
 * @brief sdma_setup_tx -- a memory -> peripheral FIFO channel paced by a
 * peripheral request, BDs already filled in at bd_phys
 * @param burst_bytes -- bytes moved per request (the FIFO watermark gap)
 */
bool sdma_setup_tx(uint32_t channel, uint32_t event, uint32_t fifo_phys, uint32_t burst_bytes,
				   uint32_t bd_phys) {
	wr(SDMA_STATSTOP, 1u << channel);
	ownership(channel, true);
	uint32_t lo = event < 32 ? (1u << event) : 0;
	uint32_t hi = event >= 32 ? (1u << (event - 32)) : 0;
	if (!load_context(channel, SDMA_ROM_MCU_2_SHP, lo, hi, fifo_phys, burst_bytes)) {
		UARTDebugOut("[imx8snd]: SDMA channel 0 did not finish loading a context \r\n");
		return false;
	}
	wr(SDMA_CHNPRI(channel), 3);
	wr(SDMA_CHNENBL(event), rd(SDMA_CHNENBL(event)) | (1u << channel));
	ccb_set(channel, bd_phys);
	return true;
}

void sdma_start(uint32_t channel) {
	bordoisila_dsb();
	wr(SDMA_HSTART, 1u << channel);
}

/* the channel is enabled (it stops by itself on a BD it does not own or
 * an error) */
bool sdma_running(uint32_t channel) {
	return (rd(SDMA_STATSTOP) & (1u << channel)) != 0;
}

void sdma_dump(uint32_t channel) {
	volatile uint32_t* ccb = shared_word(PAGE_CCB + 16 * channel);
	UARTDebugOut("[imx8snd]: SDMA stat %x pend %x err %x psw %x config %x intr %x, ch%d bd %x / %x \r\n",
				 rd(SDMA_STATSTOP), rd(SDMA_EVTPEND), rd(SDMA_EVTERR), rd(SDMA_PSW), rd(SDMA_CONFIG),
				 rd(SDMA_INTR), channel, ccb[0], ccb[1]);
}
