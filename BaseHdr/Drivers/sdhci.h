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

#ifndef __AU_SDHCI_H__
#define __AU_SDHCI_H__

#include <stdint.h>
#include <Drivers/sdio.h>

/*
 * Generic SDHCI (SD Host Controller Specification 3.0) engine, kernel
 * internal (KernelAA64/Drivers/sdhci.c). Board code fills an AuSdhciHost
 * (registers, base clock, quirks, power hook) and calls AuSdhciAttach,
 * which plugs the engine into the SDIO bus as an AuSdioHost.
 *
 * Registers are only ever touched as 32-bit words: the BCM2835 Arasan
 * drops 8 and 16 bit writes. Register names follow the BCM2835 manual,
 * the offsets are the standard SDHCI ones.
 */

#define SDHCI_ARG2			0x00
#define SDHCI_BLKSIZECNT	0x04
#define SDHCI_ARG1			0x08
#define SDHCI_CMDTM			0x0C
#define SDHCI_RESP0			0x10
#define SDHCI_RESP1			0x14
#define SDHCI_RESP2			0x18
#define SDHCI_RESP3			0x1C
#define SDHCI_DATA			0x20
#define SDHCI_STATUS		0x24
#define SDHCI_CONTROL0		0x28
#define SDHCI_CONTROL1		0x2C
#define SDHCI_INTERRUPT		0x30
#define SDHCI_IRPT_MASK		0x34
#define SDHCI_IRPT_EN		0x38
#define SDHCI_CONTROL2		0x3C
#define SDHCI_CAPS			0x40
#define SDHCI_CAPS1			0x44
#define SDHCI_SLOTISR_VER	0xFC

#define SDHCI_SR_CMD_INHIBIT (1u << 0)
#define SDHCI_SR_DAT_INHIBIT (1u << 1)

/* CONTROL0: host control (7:0), power control (15:8) */
#define SDHCI_C0_DWIDTH4	(1u << 1)
#define SDHCI_C0_HISPD		(1u << 2)
#define SDHCI_C0_POWER_ON	(1u << 8)
#define SDHCI_C0_POWER_33V	(0xFu << 8)	/* 3.3 V + on */
#define SDHCI_C0_POWER_30V	(0xDu << 8)	/* 3.0 V + on */
#define SDHCI_C0_POWER_18V	(0xBu << 8)	/* 1.8 V + on */

/* CAPS: supported bus voltages */
#define SDHCI_CAN_VDD_330	(1u << 24)
#define SDHCI_CAN_VDD_300	(1u << 25)
#define SDHCI_CAN_VDD_180	(1u << 26)

/* STATUS (present state) */
#define SDHCI_SR_CARD_INSERTED	(1u << 16)
#define SDHCI_SR_CARD_STABLE	(1u << 17)
#define SDHCI_SR_CMD_LEVEL		(1u << 24)
#define SDHCI_SR_DAT_LEVEL_MASK	(0xFu << 20)

/* CONTROL1: clock control (15:0), timeout (19:16), software reset */
#define SDHCI_C1_CLK_INTLEN (1u << 0)
#define SDHCI_C1_CLK_STABLE (1u << 1)
#define SDHCI_C1_CLK_EN		(1u << 2)
#define SDHCI_C1_TOUNIT_MAX (0xEu << 16)
#define SDHCI_C1_SRST_HC	(1u << 24)
#define SDHCI_C1_SRST_CMD	(1u << 25)
#define SDHCI_C1_SRST_DATA	(1u << 26)

#define SDHCI_INT_CMD_DONE	(1u << 0)
#define SDHCI_INT_DATA_DONE (1u << 1)
#define SDHCI_INT_WRITE_RDY (1u << 4)
#define SDHCI_INT_READ_RDY	(1u << 5)
#define SDHCI_INT_CARD		(1u << 8)
#define SDHCI_INT_ERR		(1u << 15)
#define SDHCI_INT_CTO_ERR	(1u << 16)	/* command timeout */
#define SDHCI_INT_CCRC_ERR	(1u << 17)
#define SDHCI_INT_CEND_ERR	(1u << 18)
#define SDHCI_INT_CBAD_ERR	(1u << 19)	/* command index */
#define SDHCI_INT_DTO_ERR	(1u << 20)	/* data timeout */
#define SDHCI_INT_DCRC_ERR	(1u << 21)
#define SDHCI_INT_DEND_ERR	(1u << 22)
#define SDHCI_INT_ERR_MASK	0xFFFF8000u

/* CMDTM: transfer mode (15:0), command (31:16) */
#define SDHCI_TM_BLKCNT_EN	 (1u << 1)
#define SDHCI_TM_DAT_READ	 (1u << 4)
#define SDHCI_TM_MULTI_BLOCK (1u << 5)
#define SDHCI_CMD_RSP_136	 (1u << 16)
#define SDHCI_CMD_RSP_48	 (2u << 16)
#define SDHCI_CMD_RSP_48B	 (3u << 16)
#define SDHCI_CMD_CRCCHK_EN	 (1u << 19)
#define SDHCI_CMD_IXCHK_EN	 (1u << 20)
#define SDHCI_CMD_ISDATA	 (1u << 21)
#define SDHCI_CMD_INDEX(n)	 ((uint32_t)(n) << 24)

/* quirks */
/* a register write that follows another within two SD clocks is lost
 * (BCM2835 Arasan, clock domain crossing): delay after writes at the
 * 400 kHz identification clock */
#define SDHCI_QUIRK_SLOW_WRITE	(1u << 0)
/* never set the HISPD bit, high speed is the clock alone */
#define SDHCI_QUIRK_NO_HISPD	(1u << 1)

typedef struct _au_sdhci_host_ {
	AuSdioHost bus;				/* first: the engine casts back */
	volatile uint8_t* regs;
	uint32_t quirks;			/* SDHCI_QUIRK_* */
	/* board hooks, may be NULL */
	int (*board_power)(struct _au_sdhci_host_* host, int on);
	void (*board_reset)(struct _au_sdhci_host_* host);	/* after a full reset */
	void (*board_dump)(struct _au_sdhci_host_* host);	/* failure report */
	void* board;
	uint32_t clk_restored;		/* times a request found the SD clock off */
} AuSdhciHost;

/**
 * @brief AuSdhciAttach -- reset the controller and register it on the SDIO
 * bus. The caller sets regs, bus.name, bus.role, bus.caps, bus.base_hz,
 * bus.f_max, quirks and the hooks first
 */
extern int AuSdhciAttach(AuSdhciHost* host);

#endif
