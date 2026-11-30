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

#include "cyw43455.h"
#include <string.h>
#include <aucon.h>

/*
 * Function 1: the SBSDIO registers and the backplane window
 * (brcmfmac bcmsdh.c: brcmf_sdiod_set_backplane_window, brcmf_sdiod_readl,
 * brcmf_sdiod_ramrw; sdio.c: brcmf_sdio_buscoreprep)
 */

/* the generic timer, read directly: the kernel does not export its
 * get_cntpct_el0 / get_cntfrq_el0 */
static inline uint64_t cyw_ticks(void) {
	uint64_t cnt;
	__asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(cnt));
	return cnt;
}

static inline uint64_t cyw_freq(void) {
	uint64_t frq;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	return frq;
}

void cyw_delay_ms(uint32_t ms) {
	uint64_t end = cyw_ticks() + (cyw_freq() * ms) / 1000ULL;
	while (cyw_ticks() < end)
		;
}

static void cyw_delay_us(uint32_t us) {
	uint64_t end = cyw_ticks() + (cyw_freq() * us) / 1000000ULL;
	while (cyw_ticks() < end)
		;
}

uint64_t cyw_now_ms(void) {
	uint64_t t = cyw_ticks(), f = cyw_freq();
	return (t / f) * 1000ULL + ((t % f) * 1000ULL) / f;
}

int cyw_f1_readb(Cyw43455* dev, uint32_t addr, uint8_t* out) {
	return AuSdioReadByte(&dev->card, CYW_FUNC_BUS, addr, out);
}

int cyw_f1_writeb(Cyw43455* dev, uint32_t addr, uint8_t value) {
	return AuSdioWriteByte(&dev->card, CYW_FUNC_BUS, addr, value);
}

/* point the 32 KiB F1 window at the backplane address `addr` lives in */
static int cyw_set_window(Cyw43455* dev, uint32_t addr) {
	uint32_t bar0 = addr & SBSDIO_SBWINDOW_MASK;
	if (bar0 == dev->sbwad)
		return SDIO_OK;
	uint32_t v = bar0 >> 8;
	int r = SDIO_OK;
	for (int i = 0; i < 3 && !r; i++, v >>= 8)
		r = cyw_f1_writeb(dev, SBSDIO_FUNC1_SBADDRLOW + i, (uint8_t)v);
	dev->sbwad = r ? 0xFFFFFFFFu : bar0;
	return r;
}

int cyw_bp_read32(Cyw43455* dev, uint32_t addr, uint32_t* out) {
	int r = cyw_set_window(dev, addr);
	if (r)
		return r;
	uint32_t a = (addr & SBSDIO_SB_OFT_ADDR_MASK) | SBSDIO_SB_ACCESS_2_4B_FLAG;
	uint32_t v = 0;
	r = AuSdioRwExtended(&dev->card, 0, CYW_FUNC_BUS, a, 1, &v, 4);
	if (!r)
		*out = v;
	return r;
}

int cyw_bp_write32(Cyw43455* dev, uint32_t addr, uint32_t value) {
	int r = cyw_set_window(dev, addr);
	if (r)
		return r;
	uint32_t a = (addr & SBSDIO_SB_OFT_ADDR_MASK) | SBSDIO_SB_ACCESS_2_4B_FLAG;
	return AuSdioRwExtended(&dev->card, 1, CYW_FUNC_BUS, a, 1, &value, 4);
}

/* word aligned addr and len: split at window boundaries only */
static int bp_rw_aligned(Cyw43455* dev, int write, uint32_t addr, uint8_t* buf, uint32_t len) {
	while (len) {
		int r = cyw_set_window(dev, addr);
		if (r)
			return r;
		uint32_t off = addr & SBSDIO_SB_OFT_ADDR_MASK;
		uint32_t chunk = SBSDIO_SB_OFT_ADDR_LIMIT - off;
		if (chunk > len)
			chunk = len;
		r = AuSdioRwExtended(&dev->card, write, CYW_FUNC_BUS, off | SBSDIO_SB_ACCESS_2_4B_FLAG, 1, buf, chunk);
		if (r)
			return r;
		addr += chunk;
		buf += chunk;
		len -= chunk;
	}
	return SDIO_OK;
}

/* a piece that does not start or end on a word: whole words through a
 * bounce buffer, read-modify-write for a write */
static int bp_rw_partial(Cyw43455* dev, int write, uint32_t addr, uint8_t* buf, uint32_t len) {
	uint8_t tmp[8] __attribute__((aligned(4)));
	uint32_t base = addr & ~3u;
	uint32_t off = addr - base;
	uint32_t span = (off + len + 3) & ~3u;	/* len <= 4 here: span <= 8 */
	int r = bp_rw_aligned(dev, 0, base, tmp, span);
	if (r)
		return r;
	if (!write) {
		memcpy(buf, tmp + off, len);
		return SDIO_OK;
	}
	memcpy(tmp + off, buf, len);
	return bp_rw_aligned(dev, 1, base, tmp, span);
}

/*
 * cyw_bp_rw -- a block of backplane memory (firmware download, NVRAM,
 * the shared area and console). Function 1 runs in 4-byte access mode:
 * like brcmf_sdiod_ramrw only whole, aligned words go to the chip, an
 * unaligned head or tail is bounced
 */
int cyw_bp_rw(Cyw43455* dev, int write, uint32_t addr, uint8_t* buf, uint32_t len) {
	if (addr & 3) {
		uint32_t head = 4 - (addr & 3);
		if (head > len)
			head = len;
		int r = bp_rw_partial(dev, write, addr, buf, head);
		if (r)
			return r;
		addr += head;
		buf += head;
		len -= head;
	}
	uint32_t body = len & ~3u;
	if (body) {
		int r = bp_rw_aligned(dev, write, addr, buf, body);
		if (r)
			return r;
		addr += body;
		buf += body;
		len -= body;
	}
	if (len)
		return bp_rw_partial(dev, write, addr, buf, len);
	return SDIO_OK;
}

/*
 * cyw_bus_init -- brcmf_sdiod_probe: F1 64 byte blocks, F2 512 byte
 * blocks, function 1 on. F2 stays off until the firmware runs
 */
int cyw_bus_init(Cyw43455* dev) {
	dev->sbwad = 0xFFFFFFFFu;
	int r = AuSdioSetBlockSize(&dev->card, CYW_FUNC_BUS, SDIO_FUNC1_BLOCKSIZE);
	if (r) {
		AuSdioLog("[cyw43455]: F1 block size not set (%d) \r\n", (int64_t)r);
		return r;
	}
	r = AuSdioSetBlockSize(&dev->card, CYW_FUNC_WLAN, SDIO_FUNC2_BLOCKSIZE);
	if (r) {
		AuSdioLog("[cyw43455]: F2 block size not set (%d) \r\n", (int64_t)r);
		return r;
	}
	r = AuSdioEnableFunction(&dev->card, CYW_FUNC_BUS, 1000);
	if (r)
		AuSdioLog("[cyw43455]: function 1 did not come ready (%d) \r\n", (int64_t)r);
	return r;
}

/*
 * cyw_clock_alp -- brcmf_sdio_buscoreprep: ask for the ALP clock with
 * the hardware clock request off, wait for it, then force ALP so the
 * backplane can be read before the PLL is set up. Also drops the extra
 * SDIO pull-ups
 */
int cyw_clock_alp(Cyw43455* dev) {
	uint8_t set = SBSDIO_FORCE_HW_CLKREQ_OFF | SBSDIO_ALP_AVAIL_REQ;
	uint8_t val = 0;
	int r = cyw_f1_writeb(dev, SBSDIO_FUNC1_CHIPCLKCSR, set);
	if (!r)
		r = cyw_f1_readb(dev, SBSDIO_FUNC1_CHIPCLKCSR, &val);
	if (r || (val & ~SBSDIO_AVBITS) != set) {
		AuSdioLog("[cyw43455]: ChipClkCSR access failed: err %d wrote %x read %x \r\n", (int64_t)r, (uint64_t)set,
			(uint64_t)val);
		return r ? r : SDIO_ERR_IO;
	}
	for (uint32_t t = 0; !(val & SBSDIO_ALP_AVAIL); t++) {
		if (t >= CYW_PMU_TRANSITION_MS) {
			AuSdioLog("[cyw43455]: no ALP clock, ChipClkCSR %x \r\n", (uint64_t)val);
			return SDIO_ERR_TIMEOUT;
		}
		cyw_delay_ms(1);
		r = cyw_f1_readb(dev, SBSDIO_FUNC1_CHIPCLKCSR, &val);
		if (r)
			return r;
	}
	r = cyw_f1_writeb(dev, SBSDIO_FUNC1_CHIPCLKCSR, SBSDIO_FORCE_HW_CLKREQ_OFF | SBSDIO_FORCE_ALP);
	if (r)
		return r;
	cyw_delay_ms(1);
	cyw_f1_writeb(dev, SBSDIO_FUNC1_SDIOPULLUP, 0);
	return SDIO_OK;
}

int cyw_core_read32(Cyw43455* dev, const CywCore* core, uint32_t off, uint32_t* out) {
	return cyw_bp_read32(dev, core->base + off, out);
}

int cyw_core_write32(Cyw43455* dev, const CywCore* core, uint32_t off, uint32_t value) {
	return cyw_bp_write32(dev, core->base + off, value);
}

/*
 * F2 frames go through the chipcommon window (bcmsdh.c
 * brcmf_sdiod_recv_pkt / send_buf): reads from the fixed FIFO address,
 * writes incrementing, both in whole words
 */
static int cyw_f2_window(Cyw43455* dev, uint32_t* addr) {
	int r = cyw_set_window(dev, SI_ENUM_BASE);
	*addr = (SI_ENUM_BASE & SBSDIO_SB_OFT_ADDR_MASK) | SBSDIO_SB_ACCESS_2_4B_FLAG;
	return r;
}

int cyw_f2_read(Cyw43455* dev, uint8_t* buf, uint32_t len) {
	uint32_t addr;
	int r = cyw_f2_window(dev, &addr);
	if (r)
		return r;
	return AuSdioRwExtended(&dev->card, 0, CYW_FUNC_WLAN, addr, 0, buf, (len + 3) & ~3u);
}

int cyw_f2_write(Cyw43455* dev, uint8_t* buf, uint32_t len) {
	uint32_t addr;
	int r = cyw_f2_window(dev, &addr);
	if (r)
		return r;
	return AuSdioRwExtended(&dev->card, 1, CYW_FUNC_WLAN, addr, 1, buf, (len + 3) & ~3u);
}

/*
 * cyw_clk_request -- brcmf_sdio_htclk(on): ask for the HT clock (or ALP
 * only, during the download) and poll until the chip grants it. With
 * save-restore the hardware manages the clock itself
 */
int cyw_clk_request(Cyw43455* dev, int alp_only) {
	if (dev->sr_enabled)
		return SDIO_OK;
	uint8_t req = alp_only ? SBSDIO_ALP_AVAIL_REQ : SBSDIO_HT_AVAIL_REQ;
	uint8_t want = alp_only ? SBSDIO_ALP_AVAIL : SBSDIO_HT_AVAIL;
	uint8_t val = 0;
	int r = cyw_f1_writeb(dev, SBSDIO_FUNC1_CHIPCLKCSR, req);
	if (r)
		return r;
	uint64_t end = cyw_now_ms() + CYW_PMU_TRANSITION_MS;
	for (;;) {
		r = cyw_f1_readb(dev, SBSDIO_FUNC1_CHIPCLKCSR, &val);
		if (r)
			return r;
		if (val & want)
			return SDIO_OK;
		if (cyw_now_ms() > end) {
			CYW_LOG("[cyw43455]: %s clock not granted, ChipClkCSR %x \r\n", alp_only ? "ALP" : "HT",
				(uint64_t)val);
			return SDIO_ERR_TIMEOUT;
		}
		cyw_delay_us(500);
	}
}

/* brcmf_sdio_htclk(off): drop the clock request */
int cyw_clk_release(Cyw43455* dev) {
	if (dev->sr_enabled)
		return SDIO_OK;
	return cyw_f1_writeb(dev, SBSDIO_FUNC1_CHIPCLKCSR, 0);
}
