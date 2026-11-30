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

#include <Drivers/sdio.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <aucon.h>
#include <string.h>

/*
 * SD / SDIO bus core, board neutral. Hosts come from board code
 * (Board/Rpi5/rpi5sdhci.c, Board/Rpi3bp/rpi3sdhci.c); card drivers find
 * them by role and use the exported AuSdio* calls.
 *
 * The SDIO card side follows Linux drivers/mmc/core/sdio.c, sdio_ops.c and
 * sdio_cis.c (CMD5 handshake, CCCR, CIS, 4-bit and high speed switch)
 * and the SDIO Simplified Specification 3.0.
 */

static AuSdioHost* sdio_hosts;

static void sdio_delay_us(uint64_t us) {
	uint64_t end = get_cntpct_el0() + (get_cntfrq_el0() * us) / 1000000ULL;
	while (get_cntpct_el0() < end)
		;
}

static void sdio_delay_ms(uint32_t ms) {
	sdio_delay_us((uint64_t)ms * 1000ULL);
}

static const char* sdio_role_name(uint32_t role) {
	switch (role) {
	case SDIO_ROLE_SD_SLOT:
		return "SD card slot";
	case SDIO_ROLE_WLAN:
		return "WLAN";
	default:
		return "unknown";
	}
}

/* ------------------------------------------------------------------
 * Hosts
 * ------------------------------------------------------------------ */

AU_EXPORT int AuSdioRegisterHost(AuSdioHost* host) {
	if (!host || !host->ops || !host->ops->request || !host->ops->reset || !host->ops->set_clock)
		return SDIO_ERR_INVAL;
	if (!host->lock)
		host->lock = AuCreateSpinlock(false);
	host->next = NULL;
	/* registration happens on the boot core before SMP, append only */
	AuSdioHost** tail = &sdio_hosts;
	while (*tail)
		tail = &(*tail)->next;
	*tail = host;
	AuSdioLog("[sdio]: host %s registered (%s) \r\n", host->name, sdio_role_name(host->role));
	return SDIO_OK;
}

AU_EXPORT AuSdioHost* AuSdioFindHost(uint32_t role, int index) {
	for (AuSdioHost* h = sdio_hosts; h; h = h->next) {
		if (h->role != role)
			continue;
		if (index-- == 0)
			return h;
	}
	return NULL;
}

AU_EXPORT AuSdioHost* AuSdioGetHost(const char* name) {
	if (!name)
		return NULL;
	for (AuSdioHost* h = sdio_hosts; h; h = h->next)
		if (strcmp(h->name, name) == 0)
			return h;
	return NULL;
}

AU_EXPORT int AuSdioRequest(AuSdioHost* host, AuSdioCmd* cmd) {
	if (!host || !cmd)
		return SDIO_ERR_INVAL;
	uint64_t flags = AuAcquireSpinlockIrqSave(host->lock);
	int r = host->ops->request(host, cmd);
	AuReleaseSpinlockIrqRestore(host->lock, flags);
	return r;
}

/* power switching sleeps for the card's ramp time: no lock, no IRQ mask */
AU_EXPORT int AuSdioPower(AuSdioHost* host, int on) {
	if (!host)
		return SDIO_ERR_INVAL;
	if (!host->ops->power)
		return SDIO_OK;
	return host->ops->power(host, on);
}

AU_EXPORT int AuSdioHostReset(AuSdioHost* host) {
	if (!host)
		return SDIO_ERR_INVAL;
	uint64_t flags = AuAcquireSpinlockIrqSave(host->lock);
	int r = host->ops->reset(host);
	AuReleaseSpinlockIrqRestore(host->lock, flags);
	return r;
}

AU_EXPORT int AuSdioSetClock(AuSdioHost* host, uint32_t hz) {
	if (!host)
		return SDIO_ERR_INVAL;
	if (host->f_max && hz > host->f_max)
		hz = host->f_max;
	uint64_t flags = AuAcquireSpinlockIrqSave(host->lock);
	int r = host->ops->set_clock(host, hz);
	AuReleaseSpinlockIrqRestore(host->lock, flags);
	return r;
}

AU_EXPORT int AuSdioSetBusWidth(AuSdioHost* host, int width) {
	if (!host || !host->ops->set_bus_width)
		return SDIO_ERR_INVAL;
	if (width == 4 && !(host->caps & SDIO_HOST_CAP_4BIT))
		return SDIO_ERR_INVAL;
	uint64_t flags = AuAcquireSpinlockIrqSave(host->lock);
	int r = host->ops->set_bus_width(host, width);
	AuReleaseSpinlockIrqRestore(host->lock, flags);
	return r;
}

AU_EXPORT int AuSdioSetHighSpeed(AuSdioHost* host, int enable) {
	if (!host)
		return SDIO_ERR_INVAL;
	if (!host->ops->set_high_speed)
		return SDIO_OK;
	uint64_t flags = AuAcquireSpinlockIrqSave(host->lock);
	int r = host->ops->set_high_speed(host, enable);
	AuReleaseSpinlockIrqRestore(host->lock, flags);
	return r;
}

AU_EXPORT void AuSdioDump(AuSdioHost* host) {
	if (!host || !host->ops->dump)
		return;
	uint64_t flags = AuAcquireSpinlockIrqSave(host->lock);
	host->ops->dump(host);
	AuReleaseSpinlockIrqRestore(host->lock, flags);
}

/* ------------------------------------------------------------------
 * SDIO card I/O
 * ------------------------------------------------------------------ */

static int sdio_cmd(AuSdioHost* host, uint8_t opcode, uint32_t arg, uint8_t resp_type, uint32_t* resp) {
	AuSdioCmd c;
	memset(&c, 0, sizeof(c));
	c.opcode = opcode;
	c.arg = arg;
	c.resp_type = resp_type;
	int r = AuSdioRequest(host, &c);
	if (!r && resp)
		*resp = c.resp[0];
	return r;
}

AU_EXPORT int AuSdioRwDirect(AuSdioCard* card, int write, uint8_t fn, uint32_t addr, uint8_t in, uint8_t* out) {
	if (!card || !card->host || fn >= SDIO_MAX_FUNCS || addr > 0x1FFFF)
		return SDIO_ERR_INVAL;
	uint32_t arg = (write ? (1u << 31) : 0) | ((uint32_t)fn << 28) | ((write && out) ? (1u << 27) : 0) |
				   (addr << 9) | (write ? in : 0);
	uint32_t resp = 0;
	int r = sdio_cmd(card->host, SDIO_CMD_RW_DIRECT, arg, SDIO_RSP_R1, &resp);
	if (r)
		return r;
	if (resp & SDIO_R5_ERRORS) {
		card->host->last_status = resp;
		return SDIO_ERR_IO;
	}
	if (out)
		*out = (uint8_t)resp;
	return SDIO_OK;
}

AU_EXPORT int AuSdioReadByte(AuSdioCard* card, uint8_t fn, uint32_t addr, uint8_t* out) {
	return AuSdioRwDirect(card, 0, fn, addr, 0, out);
}

AU_EXPORT int AuSdioWriteByte(AuSdioCard* card, uint8_t fn, uint32_t addr, uint8_t value) {
	return AuSdioRwDirect(card, 1, fn, addr, value, NULL);
}

AU_EXPORT int AuSdioRwExtended(AuSdioCard* card, int write, uint8_t fn, uint32_t addr, int incr, void* buf,
	uint32_t len) {
	if (!card || !card->host || fn >= SDIO_MAX_FUNCS || !buf || !len)
		return SDIO_ERR_INVAL;
	uint8_t* p = (uint8_t*)buf;
	uint32_t blksz = card->blksz[fn];
	/* byte mode moves up to 512 bytes, and never more than a block */
	uint32_t byte_max = (blksz && blksz < 512) ? blksz : 512;
	int multi = (card->caps & SDIO_CCCR_CAP_SMB) && blksz;

	while (len) {
		AuSdioCmd c;
		memset(&c, 0, sizeof(c));
		uint32_t xfer, count;
		int block_mode = multi && len >= blksz && len > byte_max;
		if (block_mode) {
			uint32_t blocks = len / blksz;
			if (blocks > 511)
				blocks = 511;
			xfer = blocks * blksz;
			count = blocks;
			c.blksz = blksz;
			c.blocks = blocks;
		} else {
			xfer = len < byte_max ? len : byte_max;
			count = xfer == 512 ? 0 : xfer;
			c.blksz = xfer;
			c.blocks = 1;
		}
		if (addr > 0x1FFFF)
			return SDIO_ERR_INVAL;
		c.opcode = SDIO_CMD_RW_EXTENDED;
		c.resp_type = SDIO_RSP_R1;
		c.flags = write ? SDIO_CMD_WRITE : SDIO_CMD_READ;
		c.data = p;
		c.arg = (write ? (1u << 31) : 0) | ((uint32_t)fn << 28) | (block_mode ? (1u << 27) : 0) |
				(incr ? (1u << 26) : 0) | (addr << 9) | (count & 0x1FF);
		int r = AuSdioRequest(card->host, &c);
		if (r)
			return r;
		if (c.resp[0] & SDIO_R5_ERRORS) {
			card->host->last_status = c.resp[0];
			return SDIO_ERR_IO;
		}
		p += xfer;
		len -= xfer;
		if (incr)
			addr += xfer;
	}
	return SDIO_OK;
}

AU_EXPORT int AuSdioEnableFunction(AuSdioCard* card, uint8_t fn, uint32_t timeout_ms) {
	if (!card || fn == 0 || fn > card->num_funcs)
		return SDIO_ERR_INVAL;
	uint8_t v = 0;
	int r = AuSdioReadByte(card, 0, SDIO_CCCR_IOEx, &v);
	if (r)
		return r;
	r = AuSdioWriteByte(card, 0, SDIO_CCCR_IOEx, v | (1u << fn));
	if (r)
		return r;
	if (!timeout_ms)
		timeout_ms = 100;
	for (uint32_t t = 0; t <= timeout_ms; t++) {
		r = AuSdioReadByte(card, 0, SDIO_CCCR_IORx, &v);
		if (r)
			return r;
		if (v & (1u << fn))
			return SDIO_OK;
		sdio_delay_ms(1);
	}
	return SDIO_ERR_TIMEOUT;
}

AU_EXPORT int AuSdioDisableFunction(AuSdioCard* card, uint8_t fn) {
	if (!card || fn == 0 || fn > card->num_funcs)
		return SDIO_ERR_INVAL;
	uint8_t v = 0;
	int r = AuSdioReadByte(card, 0, SDIO_CCCR_IOEx, &v);
	if (r)
		return r;
	return AuSdioWriteByte(card, 0, SDIO_CCCR_IOEx, v & ~(1u << fn));
}

AU_EXPORT int AuSdioSetBlockSize(AuSdioCard* card, uint8_t fn, uint16_t size) {
	if (!card || fn > card->num_funcs || !size || size > 2048)
		return SDIO_ERR_INVAL;
	if (card->max_blksz[fn] && size > card->max_blksz[fn])
		return SDIO_ERR_INVAL;
	uint32_t base = SDIO_FBR_BASE(fn) + SDIO_FBR_BLKSIZE;
	int r = AuSdioWriteByte(card, 0, base, (uint8_t)size);
	if (!r)
		r = AuSdioWriteByte(card, 0, base + 1, (uint8_t)(size >> 8));
	if (!r)
		card->blksz[fn] = size;
	return r;
}

/* ------------------------------------------------------------------
 * Enumeration
 * ------------------------------------------------------------------ */

static int sdio_read_ptr(AuSdioCard* card, uint32_t addr, uint32_t* ptr) {
	uint32_t v = 0;
	for (int i = 0; i < 3; i++) {
		uint8_t b = 0;
		int r = AuSdioReadByte(card, 0, addr + i, &b);
		if (r)
			return r;
		v |= (uint32_t)b << (8 * i);
	}
	*ptr = v;
	return SDIO_OK;
}

/*
 * sdio_parse_cis -- walk one CIS chain for the manufacturer ids
 * (CISTPL_MANFID) and the largest block size (CISTPL_FUNCE)
 */
static int sdio_parse_cis(AuSdioCard* card, uint8_t fn, uint32_t ptr) {
	if (ptr < 0x1000 || ptr > 0x17FFF)
		return SDIO_ERR_IO;
	for (int n = 0; n < 256; n++) {
		uint8_t code = 0, link = 0;
		int r = AuSdioReadByte(card, 0, ptr, &code);
		if (r)
			return r;
		if (code == CISTPL_END)
			return SDIO_OK;
		if (code == CISTPL_NULL) {
			ptr++;
			continue;
		}
		r = AuSdioReadByte(card, 0, ptr + 1, &link);
		if (r)
			return r;
		if (link == 0xFF)
			return SDIO_OK;
		uint8_t body[16];
		uint32_t take = link < sizeof(body) ? link : sizeof(body);
		for (uint32_t i = 0; i < take; i++) {
			r = AuSdioReadByte(card, 0, ptr + 2 + i, &body[i]);
			if (r)
				return r;
		}
		if (code == CISTPL_MANFID && take >= 4) {
			uint16_t vendor = body[0] | (body[1] << 8);
			uint16_t device = body[2] | (body[3] << 8);
			card->func_vendor[fn] = vendor;
			card->func_device[fn] = device;
			if (fn == 0) {
				card->vendor = vendor;
				card->device = device;
			}
		} else if (code == CISTPL_FUNCE && take >= 3) {
			/* function 0: TPLFE_FN0_BLK_SIZE at 1; function N (type 1):
			 * TPLFE_MAX_BLK_SIZE at 12 */
			if (fn == 0 && body[0] == 0)
				card->max_blksz[0] = body[1] | (body[2] << 8);
			else if (fn != 0 && body[0] == 1 && take >= 14)
				card->max_blksz[fn] = body[12] | (body[13] << 8);
		}
		ptr += 2 + link;
	}
	return SDIO_OK;
}

/* read back what the card's FBRs hold now */
static void sdio_read_blksz(AuSdioCard* card, uint8_t fn) {
	uint8_t lo = 0, hi = 0;
	uint32_t base = SDIO_FBR_BASE(fn) + SDIO_FBR_BLKSIZE;
	if (AuSdioReadByte(card, 0, base, &lo) || AuSdioReadByte(card, 0, base + 1, &hi))
		return;
	card->blksz[fn] = lo | (hi << 8);
}

/* a failed enumeration step: what failed, then the controller state */
static int sdio_init_fail(AuSdioHost* host, const char* step, int r, uint32_t resp) {
	AuSdioLog("[sdio]: %s: %s failed: err %d, resp %x, controller status %x \r\n", host->name, step, (int64_t)r,
		(uint64_t)resp, (uint64_t)host->last_status);
	AuSdioDump(host);
	return r ? r : SDIO_ERR_IO;
}

AU_EXPORT int AuSdioIoInit(AuSdioHost* host, AuSdioCard* card) {
	if (!host || !card)
		return SDIO_ERR_INVAL;
	memset(card, 0, sizeof(*card));
	card->host = host;

	/* a clean power cycle, the card starts in its idle state */
	AuSdioPower(host, 0);
	sdio_delay_ms(10);
	int r = AuSdioPower(host, 1);
	if (r)
		return sdio_init_fail(host, "power on", r, 0);
	r = AuSdioHostReset(host);
	if (r)
		return sdio_init_fail(host, "host reset", r, 0);
	/* 74 clocks at 400 kHz before the first command */
	sdio_delay_ms(1);

	/* as Linux mmc_rescan_try_freq: I/O reset (no answer from a card that
	 * just powered up), then CMD0. Both results are only logged: a
	 * command timeout here is normal, "status 0" means the controller
	 * sent nothing at all */
	host->last_status = 0;
	r = AuSdioWriteByte(card, 0, SDIO_CCCR_ABORT, 0x08);
	AuSdioLog("[sdio]: %s: CMD52 I/O reset: err %d, status %x \r\n", host->name, (int64_t)r,
		(uint64_t)host->last_status);
	host->last_status = 0;
	r = sdio_cmd(host, SD_CMD_GO_IDLE, 0, SDIO_RSP_NONE, NULL);
	AuSdioLog("[sdio]: %s: CMD0: err %d, status %x \r\n", host->name, (int64_t)r, (uint64_t)host->last_status);
	sdio_delay_ms(1);

	uint32_t r4 = 0;
	host->last_status = 0;
	r = sdio_cmd(host, SDIO_CMD_SEND_OP_COND, 0, SDIO_RSP_R3, &r4);
	AuSdioLog("[sdio]: %s: CMD5 (arg 0): err %d, R4 %x, status %x \r\n", host->name, (int64_t)r, (uint64_t)r4,
		(uint64_t)host->last_status);
	if (r) {
		sdio_init_fail(host, "CMD5", r, r4);
		return SDIO_ERR_NODEV;
	}
	uint32_t ocr = r4 & SDIO_R4_OCR_MASK;
	/* the host signals at 3.3 V: 3.2-3.4 V window as Linux selects it */
	uint32_t want = ocr & 0x00300000u;
	if (!want)
		want = ocr & 0x00FF8000u;
	if (!want) {
		sdio_init_fail(host, "CMD5 voltage window", SDIO_ERR_NODEV, r4);
		return SDIO_ERR_NODEV;
	}

	int ready = 0;
	for (int i = 0; i < 100; i++) {
		r = sdio_cmd(host, SDIO_CMD_SEND_OP_COND, want, SDIO_RSP_R3, &r4);
		if (!r && (r4 & SDIO_R4_READY)) {
			ready = 1;
			break;
		}
		sdio_delay_ms(10);
	}
	if (!ready)
		return sdio_init_fail(host, "CMD5 ready wait", r ? r : SDIO_ERR_TIMEOUT, r4);
	card->ocr = r4 & SDIO_R4_OCR_MASK;
	card->num_funcs = (uint8_t)SDIO_R4_NUM_FUNCS(r4);
	if (card->num_funcs >= SDIO_MAX_FUNCS)
		card->num_funcs = SDIO_MAX_FUNCS - 1;

	uint32_t resp = 0;
	r = sdio_cmd(host, SD_CMD_SEND_RCA, 0, SDIO_RSP_R1, &resp);
	if (r)
		return sdio_init_fail(host, "CMD3", r, resp);
	card->rca = resp >> 16;
	r = sdio_cmd(host, SD_CMD_SELECT, card->rca << 16, SDIO_RSP_R1, NULL);
	if (r)
		return sdio_init_fail(host, "CMD7", r, resp);

	uint8_t v = 0;
	r = AuSdioReadByte(card, 0, SDIO_CCCR_CCCR, &v);
	if (r)
		return sdio_init_fail(host, "CCCR read", r, 0);
	card->cccr_rev = v & 0x0F;
	card->sdio_rev = v >> 4;
	r = AuSdioReadByte(card, 0, SDIO_CCCR_CAPS, &card->caps);
	if (r)
		return r;

	uint32_t ptr = 0;
	if (!sdio_read_ptr(card, SDIO_CCCR_CIS, &ptr))
		sdio_parse_cis(card, 0, ptr);
	for (uint8_t fn = 1; fn <= card->num_funcs; fn++) {
		card->func_vendor[fn] = card->vendor;
		card->func_device[fn] = card->device;
		if (!sdio_read_ptr(card, SDIO_FBR_BASE(fn) + SDIO_FBR_CIS, &ptr))
			sdio_parse_cis(card, fn, ptr);
	}
	for (uint8_t fn = 0; fn <= card->num_funcs; fn++)
		sdio_read_blksz(card, fn);

	/* 4-bit bus, unless a low speed card without 4-bit support */
	card->bus_width = 1;
	int lsc_1bit = (card->caps & SDIO_CCCR_CAP_LSC) && !(card->caps & SDIO_CCCR_CAP_4BLS);
	if ((host->caps & SDIO_HOST_CAP_4BIT) && !lsc_1bit) {
		r = AuSdioReadByte(card, 0, SDIO_CCCR_IF, &v);
		if (!r)
			r = AuSdioWriteByte(card, 0, SDIO_CCCR_IF, (v & ~SDIO_BUS_WIDTH_MASK) | SDIO_BUS_WIDTH_4BIT);
		if (!r)
			r = AuSdioSetBusWidth(host, 4);
		if (r)
			return r;
		card->bus_width = 4;
	}

	/* high speed (50 MHz) when the card supports it, 25 MHz otherwise */
	uint32_t hz = SDIO_DEFAULT_HZ;
	if ((host->caps & SDIO_HOST_CAP_HS) && host->f_max >= SDIO_HS_HZ &&
		!AuSdioReadByte(card, 0, SDIO_CCCR_SPEED, &v) && (v & SDIO_SPEED_SHS)) {
		if (!AuSdioWriteByte(card, 0, SDIO_CCCR_SPEED, v | SDIO_SPEED_EHS)) {
			AuSdioSetHighSpeed(host, 1);
			card->high_speed = 1;
			hz = SDIO_HS_HZ;
		}
	}
	r = AuSdioSetClock(host, hz);
	if (r)
		return r;
	/* check the faster bus, fall back to 25 MHz without the HISPD bit */
	if (AuSdioReadByte(card, 0, SDIO_CCCR_CCCR, &v) && card->high_speed) {
		AuSdioLog("[sdio]: %s: high speed failed, falling back to 25 MHz \r\n", host->name);
		AuSdioSetHighSpeed(host, 0);
		card->high_speed = 0;
		r = AuSdioSetClock(host, SDIO_DEFAULT_HZ);
		if (!r)
			r = AuSdioReadByte(card, 0, SDIO_CCCR_CCCR, &v);
		if (r)
			return r;
	}

	/* two lines: the kernel printers garble the 9th argument and later */
	AuSdioLog("[sdio]: %s: card %x:%x, %d function(s), CCCR v%d SDIO v%d \r\n", host->name, (uint64_t)card->vendor,
		(uint64_t)card->device, (uint64_t)card->num_funcs, (uint64_t)card->cccr_rev, (uint64_t)card->sdio_rev);
	AuSdioLog("[sdio]: %s: %d-bit bus at %d kHz%s \r\n", host->name, (uint64_t)card->bus_width,
		(uint64_t)(host->clock_hz / 1000), card->high_speed ? ", high speed" : "");
	return SDIO_OK;
}
