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

#include <Drivers/sdhci.h>
#include <Drivers/sdio.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <aucon.h>
#include <string.h>
#include <bordoisila_io.h>

/*
 * Generic SDHCI engine. Polled PIO only: the caller of every op holds the
 * host lock (AuSdio* in Drivers/sdio.c) with IRQs masked, every wait is
 * bounded. Started as the register code of Drivers/SD/RPI/rpi_sd.cpp,
 * which now sits on top of this through the SDIO bus.
 */

#define SDHCI_CMD_TIMEOUT_MS   100
#define SDHCI_BUSY_TIMEOUT_MS  1000
#define SDHCI_READ_TIMEOUT_MS  500
#define SDHCI_WRITE_TIMEOUT_MS 1000

static inline AuSdhciHost* to_sdhci(AuSdioHost* bus) {
	return (AuSdhciHost*)bus;
}

static inline uint64_t sdhci_ticks() {
	return get_cntpct_el0();
}

static void sdhci_delay_us(uint64_t us) {
	uint64_t end = sdhci_ticks() + (get_cntfrq_el0() * us) / 1000000ULL;
	while (sdhci_ticks() < end)
		;
}

static inline uint32_t rd(AuSdhciHost* h, uint32_t off) {
	return bordoisila_rd32(h->regs, off);
}

static inline void wr(AuSdhciHost* h, uint32_t off, uint32_t v) {
	bordoisila_wr32_sync(h->regs, off, v);
	if ((h->quirks & SDHCI_QUIRK_SLOW_WRITE) && h->bus.clock_hz <= SDIO_INIT_HZ) {
		uint32_t hz = h->bus.clock_hz;
		sdhci_delay_us(hz ? (4000000u + hz - 1) / hz : 10);
	}
}

/* wait until (reg & mask) == want, 0 on success */
static int sdhci_wait_reg(AuSdhciHost* h, uint32_t off, uint32_t mask, uint32_t want, uint32_t ms) {
	uint64_t end = sdhci_ticks() + (get_cntfrq_el0() * ms) / 1000ULL;
	while ((rd(h, off) & mask) != want) {
		if (sdhci_ticks() > end)
			return -1;
	}
	return 0;
}

static int sdhci_error_code(uint32_t irq) {
	if (irq & (SDHCI_INT_CTO_ERR | SDHCI_INT_DTO_ERR))
		return SDIO_ERR_TIMEOUT;
	if (irq & (SDHCI_INT_CCRC_ERR | SDHCI_INT_CEND_ERR | SDHCI_INT_CBAD_ERR | SDHCI_INT_DCRC_ERR |
			   SDHCI_INT_DEND_ERR))
		return SDIO_ERR_CRC;
	return SDIO_ERR_IO;
}

/* wait for any of `bits` or an error in INTERRUPT, 0 on success */
static int sdhci_wait_int(AuSdhciHost* h, uint32_t bits, uint32_t ms) {
	uint64_t end = sdhci_ticks() + (get_cntfrq_el0() * ms) / 1000ULL;
	while (1) {
		uint32_t irq = rd(h, SDHCI_INTERRUPT);
		if (irq & SDHCI_INT_ERR_MASK) {
			h->bus.last_status = irq;
			return sdhci_error_code(irq);
		}
		if (irq & bits) {
			wr(h, SDHCI_INTERRUPT, irq & bits);
			return 0;
		}
		if (sdhci_ticks() > end) {
			h->bus.last_status = irq;
			return SDIO_ERR_TIMEOUT;
		}
	}
}

static void sdhci_reset_lines(AuSdhciHost* h, uint32_t lines) {
	wr(h, SDHCI_CONTROL1, rd(h, SDHCI_CONTROL1) | lines);
	sdhci_wait_reg(h, SDHCI_CONTROL1, lines, 0, 100);
	wr(h, SDHCI_INTERRUPT, 0xFFFFFFFF);
}

static int sdhci_set_clock(AuSdioHost* bus, uint32_t hz) {
	AuSdhciHost* h = to_sdhci(bus);
	if (sdhci_wait_reg(h, SDHCI_STATUS, SDHCI_SR_CMD_INHIBIT | SDHCI_SR_DAT_INHIBIT, 0, 100))
		return SDIO_ERR_BUSY;
	wr(h, SDHCI_CONTROL1, rd(h, SDHCI_CONTROL1) & ~SDHCI_C1_CLK_EN);
	sdhci_delay_us(10);
	if (!hz) {
		bus->clock_hz = 0;
		return SDIO_OK;
	}

	/* 10-bit divided clock mode: card clock = base / (2 * div) */
	uint32_t div = 0;
	if (bus->base_hz > hz) {
		div = (bus->base_hz + 2 * hz - 1) / (2 * hz);
		if (div > 0x3FF)
			div = 0x3FF;
	}
	uint32_t c1 = rd(h, SDHCI_CONTROL1) & ~0xFFE0u;
	c1 |= ((div & 0xFF) << 8) | (((div >> 8) & 0x3) << 6) | SDHCI_C1_CLK_INTLEN;
	bus->clock_hz = 0;
	wr(h, SDHCI_CONTROL1, c1);
	if (sdhci_wait_reg(h, SDHCI_CONTROL1, SDHCI_C1_CLK_STABLE, SDHCI_C1_CLK_STABLE, 100))
		return SDIO_ERR_IO;
	wr(h, SDHCI_CONTROL1, c1 | SDHCI_C1_CLK_EN);
	sdhci_delay_us(10);
	/* the controller holds SD clock enable at 0 while it sees no card
	 * (card detect still debouncing): check that it stuck */
	if (!(rd(h, SDHCI_CONTROL1) & SDHCI_C1_CLK_EN)) {
		sdhci_delay_us(10000);
		wr(h, SDHCI_CONTROL1, rd(h, SDHCI_CONTROL1) | SDHCI_C1_CLK_EN);
		sdhci_delay_us(10);
		if (!(rd(h, SDHCI_CONTROL1) & SDHCI_C1_CLK_EN)) {
			AuSdioLog("[sdhci]: %s SD clock enable does not stick (ctl1 %x, present state %x) \r\n",
					  bus->name,
					  (uint64_t)rd(h, SDHCI_CONTROL1),
					  (uint64_t)rd(h, SDHCI_STATUS));
			return SDIO_ERR_IO;
		}
	}
	bus->clock_hz = div ? bus->base_hz / (2 * div) : bus->base_hz;
	return SDIO_OK;
}

static int sdhci_set_bus_width(AuSdioHost* bus, int width) {
	AuSdhciHost* h = to_sdhci(bus);
	uint32_t c0 = rd(h, SDHCI_CONTROL0) & ~SDHCI_C0_DWIDTH4;
	if (width == 4)
		c0 |= SDHCI_C0_DWIDTH4;
	else if (width != 1)
		return SDIO_ERR_INVAL;
	wr(h, SDHCI_CONTROL0, c0);
	return SDIO_OK;
}

static int sdhci_set_high_speed(AuSdioHost* bus, int enable) {
	AuSdhciHost* h = to_sdhci(bus);
	if (h->quirks & SDHCI_QUIRK_NO_HISPD)
		return SDIO_OK;
	uint32_t c0 = rd(h, SDHCI_CONTROL0) & ~SDHCI_C0_HISPD;
	if (enable)
		c0 |= SDHCI_C0_HISPD;
	wr(h, SDHCI_CONTROL0, c0);
	return SDIO_OK;
}

static int sdhci_reset(AuSdioHost* bus) {
	AuSdhciHost* h = to_sdhci(bus);
	bus->clock_hz = 0;
	wr(h, SDHCI_CONTROL0, 0);
	wr(h, SDHCI_CONTROL1, SDHCI_C1_SRST_HC);
	if (sdhci_wait_reg(h, SDHCI_CONTROL1, SDHCI_C1_SRST_HC, 0, 100))
		return SDIO_ERR_IO;
	if (h->board_reset)
		h->board_reset(h);
	/* a forced card detect still debounces: start the clock only once the
	 * controller sees the card, or it keeps the SD clock off */
	if (sdhci_wait_reg(h,
					   SDHCI_STATUS,
					   SDHCI_SR_CARD_INSERTED | SDHCI_SR_CARD_STABLE,
					   SDHCI_SR_CARD_INSERTED | SDHCI_SR_CARD_STABLE,
					   200))
		AuSdioLog("[sdhci]: %s sees no card after reset (present state %x) \r\n",
				  bus->name,
				  (uint64_t)rd(h, SDHCI_STATUS));
	wr(h, SDHCI_CONTROL2, 0);
	/* bus power at the highest voltage the controller reports; a voltage
	 * it does not support makes it drop the power bit and send nothing */
	uint32_t caps = rd(h, SDHCI_CAPS);
	uint32_t power = SDHCI_C0_POWER_33V;
	if (!(caps & SDHCI_CAN_VDD_330)) {
		if (caps & SDHCI_CAN_VDD_300)
			power = SDHCI_C0_POWER_30V;
		else if (caps & SDHCI_CAN_VDD_180)
			power = SDHCI_C0_POWER_18V;
	}
	wr(h, SDHCI_CONTROL0, power & ~SDHCI_C0_POWER_ON);
	wr(h, SDHCI_CONTROL0, power);
	if (!(rd(h, SDHCI_CONTROL0) & SDHCI_C0_POWER_ON))
		AuSdioLog(
			"[sdhci]: %s bus power did not switch on (caps %x) \r\n", bus->name, (uint64_t)caps);
	wr(h, SDHCI_CONTROL1, SDHCI_C1_TOUNIT_MAX | SDHCI_C1_CLK_INTLEN);
	int r = sdhci_set_clock(bus, SDIO_INIT_HZ);
	if (r)
		return r;
	/* polled: no interrupt reaches the GIC, every status but the (level)
	 * card interrupt is latched for the waits */
	wr(h, SDHCI_IRPT_EN, 0);
	wr(h, SDHCI_IRPT_MASK, ~SDHCI_INT_CARD);
	wr(h, SDHCI_INTERRUPT, 0xFFFFFFFF);
	uint32_t ver = rd(h, SDHCI_SLOTISR_VER);
	AuSdioLog("[sdhci]: %s reset, spec v%d (vendor %x), base clock %d MHz, bus %s V, present state "
			  "%x \r\n",
			  bus->name,
			  (uint64_t)(((ver >> 16) & 0xFF) + 1),
			  (uint64_t)((ver >> 24) & 0xFF),
			  (uint64_t)(bus->base_hz / 1000000),
			  power == SDHCI_C0_POWER_33V ? "3.3" : (power == SDHCI_C0_POWER_30V ? "3.0" : "1.8"),
			  (uint64_t)rd(h, SDHCI_STATUS));
	return SDIO_OK;
}

static int sdhci_power(AuSdioHost* bus, int on) {
	AuSdhciHost* h = to_sdhci(bus);
	if (!h->board_power)
		return SDIO_OK;
	return h->board_power(h, on);
}

/* move `bytes` between the data port and buf, 32 bits at a time */
static void sdhci_pio(AuSdhciHost* h, uint8_t* buf, uint32_t bytes, int write) {
	volatile uint32_t* port = (volatile uint32_t*)(h->regs + SDHCI_DATA);
	uint32_t words = bytes / 4;
	uint32_t tail = bytes & 3;
	if (((uint64_t)buf & 3) == 0) {
		uint32_t* p = (uint32_t*)buf;
		if (write) {
			for (uint32_t i = 0; i < words; i++)
				*port = p[i];
		} else {
			for (uint32_t i = 0; i < words; i++)
				p[i] = *port;
		}
		buf += words * 4;
	} else {
		for (uint32_t i = 0; i < words; i++, buf += 4) {
			if (write) {
				*port = buf[0] | (buf[1] << 8) | (buf[2] << 16) | ((uint32_t)buf[3] << 24);
			} else {
				uint32_t w = *port;
				buf[0] = (uint8_t)w;
				buf[1] = (uint8_t)(w >> 8);
				buf[2] = (uint8_t)(w >> 16);
				buf[3] = (uint8_t)(w >> 24);
			}
		}
	}
	if (!tail)
		return;
	/* a block that is not a multiple of 4 bytes ends in a partial word */
	if (write) {
		uint32_t w = 0;
		for (uint32_t i = 0; i < tail; i++)
			w |= (uint32_t)buf[i] << (8 * i);
		*port = w;
	} else {
		uint32_t w = *port;
		for (uint32_t i = 0; i < tail; i++)
			buf[i] = (uint8_t)(w >> (8 * i));
	}
}

static int sdhci_request(AuSdioHost* bus, AuSdioCmd* c) {
	AuSdhciHost* h = to_sdhci(bus);
	uint32_t cmdtm = SDHCI_CMD_INDEX(c->opcode);
	switch (c->resp_type) {
	case SDIO_RSP_NONE:
		break;
	case SDIO_RSP_R1:
		cmdtm |= SDHCI_CMD_RSP_48 | SDHCI_CMD_CRCCHK_EN | SDHCI_CMD_IXCHK_EN;
		break;
	case SDIO_RSP_R1B:
		cmdtm |= SDHCI_CMD_RSP_48B | SDHCI_CMD_CRCCHK_EN | SDHCI_CMD_IXCHK_EN;
		break;
	case SDIO_RSP_R2:
		cmdtm |= SDHCI_CMD_RSP_136 | SDHCI_CMD_CRCCHK_EN;
		break;
	case SDIO_RSP_R3:
		cmdtm |= SDHCI_CMD_RSP_48;
		break;
	default:
		return SDIO_ERR_INVAL;
	}

	if (bus->clock_hz && !(rd(h, SDHCI_CONTROL1) & SDHCI_C1_CLK_EN)) {
		wr(h, SDHCI_CONTROL1, rd(h, SDHCI_CONTROL1) | SDHCI_C1_CLK_EN);
		sdhci_delay_us(10);
		h->clk_restored++;
	}

	int data = c->blocks && c->data && (c->flags & (SDIO_CMD_READ | SDIO_CMD_WRITE));
	int write = (c->flags & SDIO_CMD_WRITE) != 0;
	uint32_t inhibit = SDHCI_SR_CMD_INHIBIT;
	if (data || c->resp_type == SDIO_RSP_R1B)
		inhibit |= SDHCI_SR_DAT_INHIBIT;
	if (sdhci_wait_reg(h, SDHCI_STATUS, inhibit, 0, SDHCI_CMD_TIMEOUT_MS)) {
		bus->last_status = rd(h, SDHCI_STATUS);
		sdhci_reset_lines(h, SDHCI_C1_SRST_CMD | SDHCI_C1_SRST_DATA);
		return SDIO_ERR_BUSY;
	}

	if (data) {
		if (!c->blksz || c->blksz > 2048 || c->blocks > 0xFFFF)
			return SDIO_ERR_INVAL;
		wr(h, SDHCI_BLKSIZECNT, (c->blocks << 16) | (c->blksz & 0xFFF));
		cmdtm |= SDHCI_CMD_ISDATA;
		if (!write)
			cmdtm |= SDHCI_TM_DAT_READ;
		if (c->blocks > 1)
			cmdtm |= SDHCI_TM_BLKCNT_EN | SDHCI_TM_MULTI_BLOCK;
	}

	wr(h, SDHCI_INTERRUPT, 0xFFFFFFFF);
	wr(h, SDHCI_ARG1, c->arg);
	wr(h, SDHCI_CMDTM, cmdtm);
	int r = sdhci_wait_int(h, SDHCI_INT_CMD_DONE, SDHCI_CMD_TIMEOUT_MS);
	if (r) {
		sdhci_reset_lines(h, data ? (SDHCI_C1_SRST_CMD | SDHCI_C1_SRST_DATA) : SDHCI_C1_SRST_CMD);
		return r;
	}

	if (c->resp_type == SDIO_RSP_R2) {
		for (int i = 0; i < 4; i++)
			c->resp[i] = rd(h, SDHCI_RESP0 + i * 4);
	} else {
		c->resp[0] = rd(h, SDHCI_RESP0);
	}

	if (!data) {
		if (c->resp_type == SDIO_RSP_R1B) {
			r = sdhci_wait_int(h, SDHCI_INT_DATA_DONE, SDHCI_BUSY_TIMEOUT_MS);
			if (r)
				sdhci_reset_lines(h, SDHCI_C1_SRST_CMD | SDHCI_C1_SRST_DATA);
		}
		return r;
	}

	uint32_t tmo =
		c->timeout_ms ? c->timeout_ms : (write ? SDHCI_WRITE_TIMEOUT_MS : SDHCI_READ_TIMEOUT_MS);
	uint8_t* p = (uint8_t*)c->data;
	for (uint32_t b = 0; b < c->blocks; b++) {
		r = sdhci_wait_int(h, write ? SDHCI_INT_WRITE_RDY : SDHCI_INT_READ_RDY, tmo);
		if (r)
			goto fail;
		sdhci_pio(h, p, c->blksz, write);
		p += c->blksz;
	}
	r = sdhci_wait_int(h, SDHCI_INT_DATA_DONE, tmo);
	if (r)
		goto fail;
	return SDIO_OK;
fail:
	sdhci_reset_lines(h, SDHCI_C1_SRST_CMD | SDHCI_C1_SRST_DATA);
	return r;
}

static void sdhci_dump(AuSdioHost* bus) {
	AuSdhciHost* h = to_sdhci(bus);
	AuSdioLog("[sdhci]: %s dump: status %x ctl0 %x ctl1 %x ctl2 %x \r\n",
			  bus->name,
			  (uint64_t)rd(h, SDHCI_STATUS),
			  (uint64_t)rd(h, SDHCI_CONTROL0),
			  (uint64_t)rd(h, SDHCI_CONTROL1),
			  (uint64_t)rd(h, SDHCI_CONTROL2));
	AuSdioLog("[sdhci]: %s dump: irq %x irq_mask %x irq_en %x caps %x caps1 %x clock %d Hz \r\n",
			  bus->name,
			  (uint64_t)rd(h, SDHCI_INTERRUPT),
			  (uint64_t)rd(h, SDHCI_IRPT_MASK),
			  (uint64_t)rd(h, SDHCI_IRPT_EN),
			  (uint64_t)rd(h, SDHCI_CAPS),
			  (uint64_t)rd(h, SDHCI_CAPS1),
			  (uint64_t)bus->clock_hz);
	AuSdioLog("[sdhci]: %s dump: SD clock %s, re-enabled %d time(s) by requests \r\n",
			  bus->name,
			  (rd(h, SDHCI_CONTROL1) & SDHCI_C1_CLK_EN) ? "on" : "OFF",
			  (uint64_t)h->clk_restored);
	if (h->board_dump)
		h->board_dump(h);
}

static const AuSdioHostOps sdhci_ops = {
	.power = sdhci_power,
	.reset = sdhci_reset,
	.set_clock = sdhci_set_clock,
	.set_bus_width = sdhci_set_bus_width,
	.set_high_speed = sdhci_set_high_speed,
	.request = sdhci_request,
	.dump = sdhci_dump,
};

/**
 * @brief AuSdhciAttach -- register a board's SDHCI controller on the SDIO
 * bus. The controller is only touched (reset) when a card driver starts
 * on it
 * @param host -- Pointer to SDHCI host data structure
 */
int AuSdhciAttach(AuSdhciHost* host) {
	if (!host || !host->regs)
		return SDIO_ERR_INVAL;
	host->bus.ops = &sdhci_ops;
	host->bus.priv = host;
	if (!host->bus.base_hz)
		host->bus.base_hz = 50000000u;
	if (!host->bus.f_max)
		host->bus.f_max = SDIO_HS_HZ;
	/* no register access here: this runs during board init, and a slot
	 * whose block is gated must not take the boot down */
	return AuSdioRegisterHost(&host->bus);
}
