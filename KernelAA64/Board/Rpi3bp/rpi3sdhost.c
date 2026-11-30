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

#include <Board/RPI3bp/rpi3bp.h>
#include <Board/RPI3bp/rpi3bp_gpio.h>
#include <Drivers/sdio.h>
#include <Mm/vmmngr.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <string.h>
#include <bordoisila_io.h>

#ifdef __TARGET_BOARD_RPI3__

/*
 * BCM2835 SDHOST (Raspberry Pi 3), the SD card slot when the Arasan EMMC
 * controller is given to the CYW43455 WLAN (KernelAA64/Board/Rpi3bp/
 * rpi3sdhci.c, RPI3_WIFI=1). This is how Linux and Circle split the two
 * controllers on boards with on-board Wi-Fi.
 *
 * SDHOST is not an SDHCI controller: one command register, a 16-word data
 * FIFO and a state machine visible in SDEDM. Registers, the reset
 * sequence, the clock divisor and the end-of-transfer handshake follow
 * Linux drivers/mmc/host/bcm2835-sdhost.c (raspberrypi/linux). Polled PIO,
 * no interrupts, no DMA.
 */

#define RPI3_SDHOST_PHYS 0x3F202000ULL

#define SDCMD	0x00
#define SDARG	0x04
#define SDTOUT	0x08
#define SDCDIV	0x0C
#define SDRSP0	0x10
#define SDRSP1	0x14
#define SDRSP2	0x18
#define SDRSP3	0x1C
#define SDHSTS	0x20
#define SDVDD	0x30
#define SDEDM	0x34
#define SDHCFG	0x38
#define SDHBCT	0x3C
#define SDDATA	0x40
#define SDHBLC	0x50

#define SDCMD_NEW_FLAG		0x8000
#define SDCMD_FAIL_FLAG		0x4000
#define SDCMD_BUSYWAIT		0x0800
#define SDCMD_NO_RESPONSE	0x0400
#define SDCMD_LONG_RESPONSE 0x0200
#define SDCMD_WRITE_CMD		0x0080
#define SDCMD_READ_CMD		0x0040
#define SDCMD_CMD_MASK		0x003F

#define SDCDIV_MAX_CDIV 0x7FF

#define SDHSTS_BUSY_IRPT	0x400
#define SDHSTS_BLOCK_IRPT	0x200
#define SDHSTS_SDIO_IRPT	0x100
#define SDHSTS_REW_TIME_OUT 0x080
#define SDHSTS_CMD_TIME_OUT 0x040
#define SDHSTS_CRC16_ERROR	0x020
#define SDHSTS_CRC7_ERROR	0x010
#define SDHSTS_FIFO_ERROR	0x008
#define SDHSTS_DATA_FLAG	0x001
#define SDHSTS_CLEAR_MASK	0x7F8
#define SDHSTS_DATA_ERRORS	(SDHSTS_CRC16_ERROR | SDHSTS_FIFO_ERROR | SDHSTS_REW_TIME_OUT)

#define SDHCFG_BUSY_IRPT_EN (1u << 10)
#define SDHCFG_SLOW_CARD	(1u << 3)
#define SDHCFG_WIDE_EXT_BUS (1u << 2)
#define SDHCFG_WIDE_INT_BUS (1u << 1)

#define SDEDM_FSM_MASK			0xF
#define SDEDM_FSM_IDENTMODE		0x0
#define SDEDM_FSM_DATAMODE		0x1
#define SDEDM_FSM_READWAIT		0x4
#define SDEDM_FSM_WRITESTART1	0xA
#define SDEDM_FIFO_FILL(e)		(((e) >> 4) & 0x1F)
#define SDEDM_WRITE_SHIFT		9
#define SDEDM_READ_SHIFT		14
#define SDEDM_THRESHOLD_MASK	0x1F
#define SDEDM_FORCE_DATA_MODE	(1u << 19)
#define FIFO_THRESHOLD			4
#define FIFO_WORDS				16

/* short: a failed attempt runs with interrupts masked (the card driver's
 * lock); the card driver retries in smaller pieces instead */
#define CMD_TIMEOUT_US		100000u
#define BUSY_TIMEOUT_US		3000000u
#define READ_TIMEOUT_MS		250u
#define WRITE_TIMEOUT_MS	3000u

typedef struct {
	AuSdioHost bus;
	volatile uint8_t* regs;
	uint32_t hcfg;
	uint32_t core_hz;
	uint32_t busy_missing;	/* R1B with no busy indication: counted, not fatal */
} Rpi3Sdhost;

static Rpi3Sdhost sdh;

static inline uint32_t rd(uint32_t off) {
	return bordoisila_rd32(sdh.regs, off);
}

static inline void wr(uint32_t off, uint32_t v) {
	bordoisila_wr32_sync(sdh.regs, off, v);
}

static uint64_t now_us() {
	return bordoisila_now_us();
}

static void delay_us(uint64_t us) {
	bordoisila_delay_us(us);
}

/* the card pins: GPIO48-53 function 0 is SD0 (SDHOST); clk without pull */
static int sdhost_power(AuSdioHost* bus, int on) {
	(void)bus;
	if (!on) {
		wr(SDVDD, 0);
		delay_us(10000);
		return SDIO_OK;
	}
	AuRPISetPowerState(RPI_POWERUP_SDCARD);
	AuRPI3BPGpioMap();
	for (uint8_t pin = 48; pin <= 53; pin++) {
		AuRPIGPIOSetFunction(pin, RPI_GPIO_FUNC_ALT0);
		AuRPIGPIOSetPull(pin, pin == 48 ? RPI_GPIO_PULL_NONE : RPI_GPIO_PULL_UP);
	}
	return SDIO_OK;
}

static int sdhost_set_clock(AuSdioHost* bus, uint32_t hz) {
	if (!hz)
		return SDIO_ERR_INVAL;
	/* card clock = core clock / (div + 2), never faster than asked */
	uint32_t div = sdh.core_hz / hz;
	if (div < 2)
		div = 2;
	if (sdh.core_hz / div > hz)
		div++;
	div -= 2;
	if (div > SDCDIV_MAX_CDIV)
		div = SDCDIV_MAX_CDIV;
	wr(SDCDIV, div);
	bus->clock_hz = sdh.core_hz / (div + 2);
	/* data timeout in card clocks: half a second */
	wr(SDTOUT, bus->clock_hz / 2);
	return SDIO_OK;
}

static int sdhost_set_bus_width(AuSdioHost* bus, int width) {
	(void)bus;
	if (width != 1 && width != 4)
		return SDIO_ERR_INVAL;
	sdh.hcfg &= ~SDHCFG_WIDE_EXT_BUS;
	if (width == 4)
		sdh.hcfg |= SDHCFG_WIDE_EXT_BUS;
	wr(SDHCFG, sdh.hcfg);
	return SDIO_OK;
}

/* no timing bit: SDHOST runs high speed cards by clock alone */
static int sdhost_set_high_speed(AuSdioHost* bus, int enable) {
	(void)bus;
	(void)enable;
	return SDIO_OK;
}

static int sdhost_reset(AuSdioHost* bus) {
	wr(SDVDD, 0);
	wr(SDCMD, 0);
	wr(SDARG, 0);
	wr(SDTOUT, 0xF00000);
	wr(SDCDIV, 0);
	wr(SDHSTS, SDHSTS_CLEAR_MASK);
	wr(SDHCFG, 0);
	wr(SDHBCT, 0);
	wr(SDHBLC, 0);
	uint32_t edm = rd(SDEDM);
	edm &= ~((SDEDM_THRESHOLD_MASK << SDEDM_READ_SHIFT) | (SDEDM_THRESHOLD_MASK << SDEDM_WRITE_SHIFT));
	edm |= (FIFO_THRESHOLD << SDEDM_READ_SHIFT) | (FIFO_THRESHOLD << SDEDM_WRITE_SHIFT);
	wr(SDEDM, edm);
	delay_us(10000);
	wr(SDVDD, 1);
	delay_us(10000);
	/* 1-bit bus, internal bus wide, "slow card" off the clever clock
	 * switching that fast core clocks break (Linux does the same) */
	sdh.hcfg = SDHCFG_WIDE_INT_BUS | SDHCFG_SLOW_CARD;
	wr(SDHCFG, sdh.hcfg);
	return sdhost_set_clock(bus, SDIO_INIT_HZ);
}

/* wait for the command register to be free (the previous command done) */
static int wait_cmd_free(uint32_t timeout_us) {
	uint64_t end = now_us() + timeout_us;
	while (rd(SDCMD) & SDCMD_NEW_FLAG) {
		if (now_us() > end)
			return SDIO_ERR_BUSY;
	}
	return SDIO_OK;
}

/* after a data transfer: the state machine back at rest. READWAIT (a multi
 * block read waiting for CMD12) and WRITESTART1 count as rest once the
 * FIFO is done; data mode is forced there, as Linux does */
static int wait_transfer_done(int write) {
	uint32_t alternate = write ? SDEDM_FSM_WRITESTART1 : SDEDM_FSM_READWAIT;
	uint64_t end = now_us() + (write ? WRITE_TIMEOUT_MS : READ_TIMEOUT_MS) * 1000ULL;
	for (;;) {
		uint32_t edm = rd(SDEDM);
		uint32_t fsm = edm & SDEDM_FSM_MASK;
		if (fsm == SDEDM_FSM_IDENTMODE || fsm == SDEDM_FSM_DATAMODE)
			return SDIO_OK;
		if (fsm == alternate) {
			wr(SDEDM, edm | SDEDM_FORCE_DATA_MODE);
			return SDIO_OK;
		}
		if (now_us() > end)
			return SDIO_ERR_TIMEOUT;
	}
}

/* PIO through the 16-word FIFO; bytes are packed little-endian in words */
static int transfer_pio(uint8_t* p, uint32_t bytes, int write, uint32_t timeout_ms) {
	uint64_t end = now_us() + timeout_ms * 1000ULL;
	while (bytes) {
		uint32_t edm = rd(SDEDM);
		uint32_t fill = SDEDM_FIFO_FILL(edm);
		uint32_t words = write ? (fill < FIFO_WORDS ? FIFO_WORDS - fill : 0) : fill;
		if (!words && !write && (rd(SDHSTS) & SDHSTS_DATA_FLAG))
			words = 1;
		if (!words) {
			uint32_t sts = rd(SDHSTS);
			if (sts & SDHSTS_DATA_ERRORS) {
				sdh.bus.last_status = sts;
				wr(SDHSTS, SDHSTS_CLEAR_MASK);
				return (sts & SDHSTS_REW_TIME_OUT) ? SDIO_ERR_TIMEOUT : SDIO_ERR_CRC;
			}
			if (now_us() > end) {
				sdh.bus.last_status = sts | (edm << 16);
				return SDIO_ERR_TIMEOUT;
			}
			continue;
		}
		while (words-- && bytes) {
			uint32_t n = bytes < 4 ? bytes : 4;
			if (write) {
				uint32_t w = 0;
				for (uint32_t i = 0; i < n; i++)
					w |= (uint32_t)p[i] << (8 * i);
				wr(SDDATA, w);
			} else {
				uint32_t w = rd(SDDATA);
				for (uint32_t i = 0; i < n; i++)
					p[i] = (uint8_t)(w >> (8 * i));
			}
			p += n;
			bytes -= n;
		}
	}
	return SDIO_OK;
}

static int sdhost_request(AuSdioHost* bus, AuSdioCmd* c) {
	int data = c->blocks && c->data && (c->flags & (SDIO_CMD_READ | SDIO_CMD_WRITE));
	int write = (c->flags & SDIO_CMD_WRITE) != 0;
	if (data && (!c->blksz || c->blksz > 1024 || c->blocks > 0xFFFF))
		return SDIO_ERR_INVAL;
	if (wait_cmd_free(CMD_TIMEOUT_US)) {
		bus->last_status = rd(SDHSTS);
		return SDIO_ERR_BUSY;
	}
	if (rd(SDHSTS) & SDHSTS_CLEAR_MASK)
		wr(SDHSTS, SDHSTS_CLEAR_MASK);

	uint32_t cmd = c->opcode & SDCMD_CMD_MASK;
	switch (c->resp_type) {
	case SDIO_RSP_NONE:
		cmd |= SDCMD_NO_RESPONSE;
		break;
	case SDIO_RSP_R1:
	case SDIO_RSP_R3:
		break;
	case SDIO_RSP_R1B:
		cmd |= SDCMD_BUSYWAIT;
		break;
	case SDIO_RSP_R2:
		cmd |= SDCMD_LONG_RESPONSE;
		break;
	default:
		return SDIO_ERR_INVAL;
	}
	if (data) {
		wr(SDHBCT, c->blksz);
		wr(SDHBLC, c->blocks);
		cmd |= write ? SDCMD_WRITE_CMD : SDCMD_READ_CMD;
	}
	/* the controller latches SDHSTS_BUSY_IRPT (end of R1B busy) only while
	 * its enable bit is set (Linux bcm2835-sdhost does the same); the
	 * SDHOST interrupt line itself is never unmasked, so no IRQ fires */
	int r1b = (c->resp_type == SDIO_RSP_R1B);
	if (r1b)
		wr(SDHCFG, sdh.hcfg | SDHCFG_BUSY_IRPT_EN);
	wr(SDARG, c->arg);
	wr(SDCMD, cmd | SDCMD_NEW_FLAG);

	if (wait_cmd_free(CMD_TIMEOUT_US)) {
		bus->last_status = rd(SDHSTS);
		if (r1b)
			wr(SDHCFG, sdh.hcfg);
		return SDIO_ERR_TIMEOUT;
	}
	if (rd(SDCMD) & SDCMD_FAIL_FLAG) {
		uint32_t sts = rd(SDHSTS);
		if (r1b)
			wr(SDHCFG, sdh.hcfg);
		wr(SDHSTS, SDHSTS_CLEAR_MASK);
		/* R3 / R4 carry no CRC: the controller flags CRC7 on them */
		if (!(c->resp_type == SDIO_RSP_R3 && !(sts & SDHSTS_CMD_TIME_OUT))) {
			bus->last_status = sts;
			return (sts & SDHSTS_CMD_TIME_OUT) ? SDIO_ERR_TIMEOUT
				 : (sts & SDHSTS_CRC7_ERROR)  ? SDIO_ERR_CRC
											  : SDIO_ERR_IO;
		}
	}

	if (c->resp_type == SDIO_RSP_R2) {
		/* SDRSP0..3 hold bits 31:0..127:96 with the CRC byte; the bus
		 * wants it stripped (SDHCI layout): resp[0] = bits 39:8 */
		uint32_t w[4] = { rd(SDRSP0), rd(SDRSP1), rd(SDRSP2), rd(SDRSP3) };
		for (int i = 0; i < 3; i++)
			c->resp[i] = (w[i] >> 8) | (w[i + 1] << 24);
		c->resp[3] = w[3] >> 8;
	} else if (c->resp_type != SDIO_RSP_NONE) {
		c->resp[0] = rd(SDRSP0);
	}

	if (!data) {
		if (r1b) {
			uint64_t start = now_us();
			uint64_t end = start + BUSY_TIMEOUT_US;
			uint64_t rested = 0;
			int ok = 1;
			while (!(rd(SDHSTS) & SDHSTS_BUSY_IRPT)) {
				uint32_t fsm = rd(SDEDM) & SDEDM_FSM_MASK;
				uint64_t t = now_us();
				/* fallback if the flag still never latches: a state
				 * machine at rest for 2 ms means the card is free (this
				 * loop runs with IRQs masked, never wait out 3 s here) */
				if (fsm == SDEDM_FSM_IDENTMODE || fsm == SDEDM_FSM_DATAMODE) {
					if (!rested)
						rested = t;
					else if (t - rested > 2000) {
						sdh.busy_missing++;
						break;
					}
				} else {
					rested = 0;
				}
				if (t > end) {
					bus->last_status = rd(SDHSTS);
					ok = 0;
					break;
				}
			}
			wr(SDHSTS, SDHSTS_BUSY_IRPT);
			wr(SDHCFG, sdh.hcfg);
			if (!ok)
				return SDIO_ERR_TIMEOUT;
		}
		return SDIO_OK;
	}

	uint32_t tmo = c->timeout_ms ? c->timeout_ms : (write ? WRITE_TIMEOUT_MS : READ_TIMEOUT_MS);
	int r = transfer_pio((uint8_t*)c->data, c->blksz * c->blocks, write, tmo);
	if (!r)
		r = wait_transfer_done(write);
	uint32_t sts = rd(SDHSTS);
	if (!r && (sts & SDHSTS_DATA_ERRORS)) {
		bus->last_status = sts;
		r = (sts & SDHSTS_REW_TIME_OUT) ? SDIO_ERR_TIMEOUT : SDIO_ERR_CRC;
	}
	if (sts & SDHSTS_CLEAR_MASK)
		wr(SDHSTS, SDHSTS_CLEAR_MASK);
	if (r1b)
		wr(SDHCFG, sdh.hcfg);
	return r;
}

static void sdhost_dump(AuSdioHost* bus) {
	AuSdioLog("[sdhost]: %s dump: cmd %x hsts %x edm %x hcfg %x \r\n", bus->name, (uint64_t)rd(SDCMD),
		(uint64_t)rd(SDHSTS), (uint64_t)rd(SDEDM), (uint64_t)rd(SDHCFG));
	AuSdioLog("[sdhost]: %s dump: cdiv %x vdd %x clock %d Hz core %d Hz \r\n", bus->name, (uint64_t)rd(SDCDIV),
		(uint64_t)rd(SDVDD), (uint64_t)bus->clock_hz, (uint64_t)sdh.core_hz);
	AuSdioLog("[sdhost]: %s dump: busy never seen on %d R1B command(s) \r\n", bus->name, (uint64_t)sdh.busy_missing);
}

static const AuSdioHostOps sdhost_ops = {
	.power = sdhost_power,
	.reset = sdhost_reset,
	.set_clock = sdhost_set_clock,
	.set_bus_width = sdhost_set_bus_width,
	.set_high_speed = sdhost_set_high_speed,
	.request = sdhost_request,
	.dump = sdhost_dump,
};

/**
 * @brief AuRPI3SdhostInitialize -- register SDHOST on the SDIO bus as the
 * SD card slot. Nothing is touched until the card driver starts
 */
void AuRPI3SdhostInitialize() {
	memset(&sdh, 0, sizeof(sdh));
	sdh.regs = (volatile uint8_t*)AuMapMMIO(RPI3_SDHOST_PHYS, 1);
	if (!sdh.regs)
		return;
	sdh.core_hz = AuRPIGetClockRate(RPI_FW_CLOCK_CORE);
	if (!sdh.core_hz)
		sdh.core_hz = 250000000u;
	strncpy(sdh.bus.name, "sdhost", sizeof(sdh.bus.name) - 1);
	sdh.bus.role = SDIO_ROLE_SD_SLOT;
	/* no high speed: the CPU empties the 16-word FIFO word by word, and with
	 * the WLAN driver busy on EMMC from another core it falls behind a 50 MHz
	 * card (multi-block reads failed under load, 2026-11-22); 25 MHz halves
	 * the rate the FIFO fills at */
	sdh.bus.caps = SDIO_HOST_CAP_4BIT;
	sdh.bus.base_hz = sdh.core_hz;
	sdh.bus.f_max = SDIO_HS_HZ;
	sdh.bus.ops = &sdhost_ops;
	sdh.bus.priv = &sdh;
	if (AuSdioRegisterHost(&sdh.bus))
		AuSdioLog("[rpi3]: SDHOST (SD card) host not registered \r\n");
	else
		AuSdioLog("[rpi3]: SD card on SDHOST, core clock %d Hz \r\n", (uint64_t)sdh.core_hz);
}

#endif
