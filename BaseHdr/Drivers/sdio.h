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

#ifndef __AU_SDIO_H__
#define __AU_SDIO_H__

#include <stdint.h>
#include <aurora.h>
#include <Sync/spinlock.h>
#include <_null.h>
#include <aucon.h>
#include <Drivers/uart.h>

/*
 * SD / SDIO bus, board neutral (KernelAA64/Drivers/sdio.c).
 *
 * Board code owns the controllers. It registers one AuSdioHost per slot
 * (the Pi 5: sdio1 = SD card, sdio2 = WLAN; the Pi 3: the Arasan EMMC =
 * SD card), each with a role, and leaves the slot alone after that. Card
 * drivers (rpisd.dll, cyw43455.dll) look a host up by role and talk to
 * the card through the AuSdio* calls, never through the registers:
 *
 *   SD memory card: AuSdioRequest() with the SD commands, the card driver
 *                   owns the protocol (CMD8, ACMD41, CSD ...)
 *   SDIO card:      AuSdioIoInit() enumerates it (CMD5/3/7, CCCR, CIS,
 *                   4-bit bus, high speed), then CMD52 / CMD53 helpers
 *
 * Every request runs polled on the caller's core under the host lock
 * with IRQs masked, as rpisd.dll always did.
 */

/*
 * AuSdioLog -- one message to both outputs: the HDMI console (AuTextOut)
 * and the debug UART (UARTDebugOut). AuTextOut stops reaching serial after
 * early boot, so drivers on this bus (rpisd, cyw43455) log through this.
 * Arguments must be integers, pointers or strings, as for both printers.
 */
#define AuSdioLog(...)                \
	do {                              \
		AuTextOut(__VA_ARGS__);       \
		UARTDebugOut(__VA_ARGS__);    \
	} while (0)

/* response types (AuSdioCmd.resp_type) */
#define SDIO_RSP_NONE	0
#define SDIO_RSP_R1		1	/* 48 bit, CRC and index checked (R1, R5, R6, R7) */
#define SDIO_RSP_R1B	2	/* R1 with busy on DAT0 */
#define SDIO_RSP_R2		3	/* 136 bit (CID, CSD) */
#define SDIO_RSP_R3		4	/* 48 bit, no CRC, no index (R3 OCR, R4 IO OCR) */

/* AuSdioCmd.flags */
#define SDIO_CMD_READ	(1u << 0)	/* data phase, card to host */
#define SDIO_CMD_WRITE	(1u << 1)	/* data phase, host to card */

/* error codes of AuSdio* calls, 0 is success */
#define SDIO_OK				0
#define SDIO_ERR_TIMEOUT	-1	/* no response, or a data / busy timeout */
#define SDIO_ERR_CRC		-2	/* CRC, end bit or index error */
#define SDIO_ERR_IO			-3	/* other controller error, or a bad R5 status */
#define SDIO_ERR_BUSY		-4	/* the lines never went idle */
#define SDIO_ERR_INVAL		-5	/* bad arguments, or no such host */
#define SDIO_ERR_NODEV		-6	/* no card answered */

/* host roles: what the board wired the slot to */
#define SDIO_ROLE_SD_SLOT	1	/* removable SD memory card */
#define SDIO_ROLE_WLAN		2	/* soldered down SDIO WLAN chip */

/* host capabilities */
#define SDIO_HOST_CAP_4BIT	(1u << 0)
#define SDIO_HOST_CAP_HS	(1u << 1)	/* high speed timing (50 MHz SDR) */

#define SDIO_INIT_HZ	400000u
#define SDIO_DEFAULT_HZ	25000000u
#define SDIO_HS_HZ		50000000u

typedef struct _au_sdio_cmd_ {
	uint8_t opcode;
	uint8_t resp_type;		/* SDIO_RSP_* */
	uint16_t flags;			/* SDIO_CMD_* */
	uint32_t arg;
	uint32_t resp[4];		/* resp[0] = bits 39:8; R2: all 120 bits */
	uint32_t blksz;			/* bytes per block, 1..2048 */
	uint32_t blocks;		/* blocks, 0 = no data phase */
	void* data;
	uint32_t timeout_ms;	/* data phase, 0 = default */
} AuSdioCmd;

struct _au_sdio_host_;

typedef struct _au_sdio_host_ops_ {
	/* card power (SD VCC, WL_REG_ON ...), on != 0 switches it on and waits
	 * until the card is usable. NULL when the slot has no power control */
	int (*power)(struct _au_sdio_host_* host, int on);
	/* controller reset: power the bus, identification clock, 1-bit, no
	 * high speed */
	int (*reset)(struct _au_sdio_host_* host);
	int (*set_clock)(struct _au_sdio_host_* host, uint32_t hz);
	int (*set_bus_width)(struct _au_sdio_host_* host, int width);
	int (*set_high_speed)(struct _au_sdio_host_* host, int enable);
	/* one command, its data phase and busy wait; called with the host
	 * lock held */
	int (*request)(struct _au_sdio_host_* host, AuSdioCmd* cmd);
	/* print the controller (and board) state for a failure report, may be
	 * NULL */
	void (*dump)(struct _au_sdio_host_* host);
} AuSdioHostOps;

typedef struct _au_sdio_host_ {
	char name[16];
	uint32_t role;			/* SDIO_ROLE_* */
	uint32_t caps;			/* SDIO_HOST_CAP_* */
	uint32_t f_max;			/* fastest clock the board allows */
	uint32_t base_hz;		/* controller base clock */
	uint32_t clock_hz;		/* current card clock */
	uint32_t last_status;	/* controller status of the last failure */
	const AuSdioHostOps* ops;
	void* priv;				/* the board driver's */
	Spinlock* lock;
	struct _au_sdio_host_* next;
} AuSdioHost;

#define SDIO_MAX_FUNCS 8

/* an enumerated SDIO card (AuSdioIoInit) */
typedef struct _au_sdio_card_ {
	AuSdioHost* host;
	uint32_t rca;
	uint32_t ocr;
	uint8_t num_funcs;		/* I/O functions besides function 0 */
	uint8_t cccr_rev;
	uint8_t sdio_rev;
	uint8_t caps;			/* CCCR card capability */
	uint8_t bus_width;
	uint8_t high_speed;
	uint16_t vendor;		/* common CIS MANFID */
	uint16_t device;
	uint16_t func_vendor[SDIO_MAX_FUNCS];
	uint16_t func_device[SDIO_MAX_FUNCS];
	uint16_t blksz[SDIO_MAX_FUNCS];	/* current block size per function */
	uint16_t max_blksz[SDIO_MAX_FUNCS];
} AuSdioCard;

/* SD / SDIO command numbers the bus itself uses */
#define SD_CMD_GO_IDLE			0
#define SD_CMD_SEND_RCA			3
#define SDIO_CMD_SEND_OP_COND	5
#define SD_CMD_SELECT			7
#define SDIO_CMD_RW_DIRECT		52
#define SDIO_CMD_RW_EXTENDED	53

/* R4 (CMD5) */
#define SDIO_R4_READY		(1u << 31)
#define SDIO_R4_NUM_FUNCS(r) (((r) >> 28) & 0x7)
#define SDIO_R4_MEM_PRESENT	(1u << 27)
#define SDIO_R4_OCR_MASK	0x00FFFFFFu

/* R5 (CMD52/53) flags, bits 15:8 of resp[0] */
#define SDIO_R5_COM_CRC_ERROR	(1u << 15)
#define SDIO_R5_ILLEGAL_COMMAND (1u << 14)
#define SDIO_R5_ERROR			(1u << 11)
#define SDIO_R5_FUNCTION_NUMBER (1u << 9)
#define SDIO_R5_OUT_OF_RANGE	(1u << 8)
#define SDIO_R5_ERRORS			0xCB00u

/* CCCR (function 0) registers */
#define SDIO_CCCR_CCCR		0x00
#define SDIO_CCCR_SD		0x01
#define SDIO_CCCR_IOEx		0x02
#define SDIO_CCCR_IORx		0x03
#define SDIO_CCCR_IENx		0x04
#define SDIO_CCCR_INTx		0x05
#define SDIO_CCCR_ABORT		0x06
#define SDIO_CCCR_IF		0x07
#define  SDIO_BUS_WIDTH_MASK 0x03
#define  SDIO_BUS_WIDTH_4BIT 0x02
#define SDIO_CCCR_CAPS		0x08
#define  SDIO_CCCR_CAP_SMB	0x02
#define  SDIO_CCCR_CAP_LSC	0x40
#define  SDIO_CCCR_CAP_4BLS 0x80
#define SDIO_CCCR_CIS		0x09	/* common CIS pointer, 3 bytes */
#define SDIO_CCCR_BLKSIZE	0x10
#define SDIO_CCCR_SPEED		0x13
#define  SDIO_SPEED_SHS		0x01
#define  SDIO_SPEED_EHS		0x02

/* function basic registers */
#define SDIO_FBR_BASE(f)	((uint32_t)(f) * 0x100)
#define SDIO_FBR_CIS		0x09
#define SDIO_FBR_BLKSIZE	0x10

/* CIS tuples */
#define CISTPL_NULL		0x00
#define CISTPL_MANFID	0x20
#define CISTPL_FUNCE	0x22
#define CISTPL_END		0xFF

/* ------------------------------------------------------------------
 * Board side
 * ------------------------------------------------------------------ */

/**
 * @brief AuSdioRegisterHost -- add a controller to the bus. The host
 * structure stays the board's and must live forever
 */
AU_EXTERN AU_EXPORT int AuSdioRegisterHost(AuSdioHost* host);

/* ------------------------------------------------------------------
 * Card driver side
 * ------------------------------------------------------------------ */

/**
 * @brief AuSdioFindHost -- the index-th registered host with this role,
 * NULL when the board has none
 */
AU_EXTERN AU_EXPORT AuSdioHost* AuSdioFindHost(uint32_t role, int index);

/**
 * @brief AuSdioGetHost -- a host by its board name ("sdio1", "sdio2" ...)
 */
AU_EXTERN AU_EXPORT AuSdioHost* AuSdioGetHost(const char* name);

/** @brief AuSdioRequest -- run one command under the host lock */
AU_EXTERN AU_EXPORT int AuSdioRequest(AuSdioHost* host, AuSdioCmd* cmd);

AU_EXTERN AU_EXPORT int AuSdioPower(AuSdioHost* host, int on);
AU_EXTERN AU_EXPORT int AuSdioHostReset(AuSdioHost* host);
AU_EXTERN AU_EXPORT int AuSdioSetClock(AuSdioHost* host, uint32_t hz);
AU_EXTERN AU_EXPORT int AuSdioSetBusWidth(AuSdioHost* host, int width);
AU_EXTERN AU_EXPORT int AuSdioSetHighSpeed(AuSdioHost* host, int enable);

/** @brief AuSdioDump -- log the host's registers and board state */
AU_EXTERN AU_EXPORT void AuSdioDump(AuSdioHost* host);

/**
 * @brief AuSdioIoInit -- power cycle the slot and enumerate the SDIO card
 * in it: CMD5 voltage handshake, RCA, select, CCCR, CIS ids, 4-bit bus
 * and high speed when both ends allow. Functions stay disabled
 */
AU_EXTERN AU_EXPORT int AuSdioIoInit(AuSdioHost* host, AuSdioCard* card);

/**
 * @brief AuSdioRwDirect -- CMD52, one byte. write != 0 writes `in`; `out`
 * (may be NULL) gets the byte the card returns
 */
AU_EXTERN AU_EXPORT int AuSdioRwDirect(AuSdioCard* card, int write, uint8_t fn, uint32_t addr,
	uint8_t in, uint8_t* out);

AU_EXTERN AU_EXPORT int AuSdioReadByte(AuSdioCard* card, uint8_t fn, uint32_t addr, uint8_t* out);
AU_EXTERN AU_EXPORT int AuSdioWriteByte(AuSdioCard* card, uint8_t fn, uint32_t addr, uint8_t value);

/**
 * @brief AuSdioRwExtended -- CMD53. Byte mode for len up to the function's
 * block size, block mode (whole blocks, then a byte mode tail) above it.
 * incr != 0 increments the card address, 0 keeps it fixed (a FIFO)
 */
AU_EXTERN AU_EXPORT int AuSdioRwExtended(AuSdioCard* card, int write, uint8_t fn, uint32_t addr,
	int incr, void* buf, uint32_t len);

/** @brief AuSdioEnableFunction -- set IOEx and wait for IORx */
AU_EXTERN AU_EXPORT int AuSdioEnableFunction(AuSdioCard* card, uint8_t fn, uint32_t timeout_ms);
AU_EXTERN AU_EXPORT int AuSdioDisableFunction(AuSdioCard* card, uint8_t fn);

/** @brief AuSdioSetBlockSize -- FBR block size of a function (0 = CCCR) */
AU_EXTERN AU_EXPORT int AuSdioSetBlockSize(AuSdioCard* card, uint8_t fn, uint16_t size);

#endif
