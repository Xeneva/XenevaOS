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
#include "rpi_sd.h"
#include <Drivers/sdio.h>
#include <aucon.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Mm/kmalloc.h>
#include <Fs/vdisk.h>
#include <Sync/spinlock.h>
#include <Drivers/uart.h>
#include <aurora.h>
#include <string.h>
#include <_null.h>

/*
 * SD memory cards on any board that registers an SD card slot on the
 * SDIO bus. The controller (Arasan on the Pi 3, Broadcom STB sdio1 on the
 * Pi 5) is the board's; requests are polled PIO on the caller's core.
 * sd_lock keeps a whole transfer (data command, then CMD12) together,
 * SD_SEGMENT blocks at a time so it is never held for long.
 */

typedef struct _sd_part_ {
	uint64_t start;
	uint64_t blocks;
} SDPart;

static AuSdioHost* host;
static Spinlock* sd_lock;
static uint32_t sd_rca;
static bool sd_hc;
static uint64_t sd_blocks;
static char sd_serial[20];
static SDPart sd_parts[SD_MAX_PARTS];

/* the generic timer, read directly: the kernel does not export its
 * get_cntpct_el0 / get_cntfrq_el0 */
static inline uint64_t sd_ticks() {
	uint64_t cnt;
	__asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(cnt));
	return cnt;
}

static inline uint64_t sd_freq() {
	uint64_t frq;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	return frq;
}

static void sd_delay_us(uint64_t us) {
	uint64_t end = sd_ticks() + (sd_freq() * us) / 1000000ULL;
	while (sd_ticks() < end)
		;
}

/* one command without data; resp (may be NULL) gets 4 words */
static int sd_cmd(uint8_t opcode, uint32_t arg, uint8_t resp_type, uint32_t* resp = NULL) {
	AuSdioCmd c;
	memset(&c, 0, sizeof(c));
	c.opcode = opcode;
	c.arg = arg;
	c.resp_type = resp_type;
	int r = AuSdioRequest(host, &c);
	if (!r && resp) {
		for (int i = 0; i < 4; i++)
			resp[i] = c.resp[i];
	}
	return r;
}

static int sd_app_cmd(uint8_t opcode, uint32_t arg, uint8_t resp_type, uint32_t* resp = NULL) {
	if (sd_cmd(SD_APP_CMD, sd_rca << 16, SDIO_RSP_R1))
		return -1;
	return sd_cmd(opcode, arg, resp_type, resp);
}

/* one data command: count blocks of `size` bytes, CMD12 after a multi
 * block one */
static int sd_data(uint8_t opcode, uint32_t arg, uint32_t count, uint32_t size, uint8_t* buf, bool write) {
	AuSdioCmd c;
	memset(&c, 0, sizeof(c));
	c.opcode = opcode;
	c.arg = arg;
	c.resp_type = SDIO_RSP_R1;
	c.flags = write ? SDIO_CMD_WRITE : SDIO_CMD_READ;
	c.blksz = size;
	c.blocks = count;
	c.data = buf;
	bool multi = opcode == SD_READ_MULTI || opcode == SD_WRITE_MULTI;
	int r = AuSdioRequest(host, &c);
	if (!r && (c.resp[0] & R1_ERRORS))
		r = -1;
	if (!r && multi)
		r = sd_cmd(SD_STOP, 0, SDIO_RSP_R1B);
	if (r) {
		UARTDebugOut("[rpisd]: cmd %d failed (%d), controller status %x \r\n", (uint64_t)opcode,
			(int64_t)r, (uint64_t)host->last_status);
		if (multi)
			sd_cmd(SD_STOP, 0, SDIO_RSP_R1B);
		return -1;
	}
	return 0;
}

static int sd_card_init();

/* n blocks at lba in one command, up to `tries` attempts */
static int sd_piece(uint64_t lba, uint32_t n, uint8_t* buf, bool write, int tries) {
	uint8_t opcode;
	if (write)
		opcode = n > 1 ? SD_WRITE_MULTI : SD_WRITE_SINGLE;
	else
		opcode = n > 1 ? SD_READ_MULTI : SD_READ_SINGLE;
	uint32_t arg = (uint32_t)(sd_hc ? lba : lba * SD_BLOCK);
	int r = -1;
	for (int t = 0; t < tries && r; t++) {
		uint64_t flags = AuAcquireSpinlockIrqSave(sd_lock);
		r = sd_data(opcode, arg, n, SD_BLOCK, buf, write);
		AuReleaseSpinlockIrqRestore(sd_lock, flags);
	}
	return r;
}

/* a controller or card left in a bad state by a failed transfer: both
 * again from the start (the card's data, partitions and RCA come back) */
static void sd_recover() {
	AuSdioLog("[rpisd]: transfer failed: resetting the controller and the card \r\n");
	AuSdioDump(host);
	if (AuSdioHostReset(host)) {
		AuSdioLog("[rpisd]: controller did not reset \r\n");
		return;
	}
	int r = sd_card_init();
	if (r)
		AuSdioLog("[rpisd]: card did not come back (step %d) \r\n", (uint64_t)-r);
}

/*
 * Big pieces first (SD_SEGMENT blocks, one attempt). One that fails is read
 * again in 8-block pieces, then block by block, with the controller and the
 * card reset once before: a multi-block transfer can fail under load (the
 * Pi 3's SDHOST is emptied by the CPU) where small ones get through. Each
 * attempt is short, so no failure holds interrupts masked for long.
 */
static int sd_transfer(uint64_t lba, uint32_t count, uint8_t* buf, bool write) {
	static const uint32_t smaller[] = { 8, 1 };
	static int noted;
	bool recovered = false;
	while (count) {
		uint32_t n = count > SD_SEGMENT ? SD_SEGMENT : count;
		if (sd_piece(lba, n, buf, write, n > 8 ? 1 : SD_RETRIES)) {
			bool ok = false;
			for (int s = 0; s < 2 && !ok; s++) {
				if (!recovered) {
					sd_recover();
					recovered = true;
				}
				ok = true;
				for (uint32_t done = 0; done < n && ok;) {
					uint32_t k = n - done < smaller[s] ? n - done : smaller[s];
					if (sd_piece(lba + done, k, buf + (uint64_t)done * SD_BLOCK, write, SD_RETRIES))
						ok = false;
					else
						done += k;
				}
			}
			if (!ok)
				return -1;
			if (noted < 8) {
				noted++;
				AuSdioLog("[rpisd]: %d blocks at %d done in small pieces after a failed transfer \r\n", (uint64_t)n, lba);
			}
		}
		lba += n;
		buf += (uint64_t)n * SD_BLOCK;
		count -= n;
	}
	return 0;
}

static bool sd_in_part(AuVDisk* disk, uint64_t lba, uint32_t count) {
	SDPart* p = (SDPart*)disk->data;
	return count && lba >= p->start && lba + count <= p->start + p->blocks;
}

static int sd_read(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	if (!sd_in_part(disk, lba, count))
		return -1;
	if (sd_transfer(lba, count, (uint8_t*)buffer, false))
		return -1;
	return (int)(count * SD_BLOCK);
}

#ifdef RPISD_WRITE
static int sd_write(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	if (!sd_in_part(disk, lba, count))
		return -1;
	if (sd_transfer(lba, count, (uint8_t*)buffer, true))
		return -1;
	return (int)(count * SD_BLOCK);
}
#endif

/*
 * sd_capacity -- card size in blocks from the CSD. The host strips the
 * CRC, so CSD bit n is response bit n - 8
 */
static uint64_t sd_capacity(const uint32_t* r) {
	uint32_t structure = (r[3] >> 22) & 0x3;
	if (structure == 1) {
		uint64_t c_size = (r[1] >> 8) & 0x3FFFFF;
		return (c_size + 1) * 1024;
	}
	uint64_t c_size = ((r[2] & 0x3) << 10) | (r[1] >> 22);
	uint32_t mult = (r[1] >> 7) & 0x7;
	uint32_t bl_len = (r[2] >> 8) & 0xF;
	return ((c_size + 1) << (mult + 2 + bl_len)) / SD_BLOCK;
}

static void sd_parse_cid(const uint32_t* r) {
	static const char hex[] = "0123456789ABCDEF";
	char pnm[5] = { (char)(r[2] >> 24), (char)(r[2] >> 16), (char)(r[2] >> 8), (char)r[2], (char)(r[1] >> 24) };
	uint32_t psn = ((r[1] & 0xFFFF) << 16) | (r[0] >> 16);
	int n = 0;
	for (int i = 0; i < 5; i++)
		if (pnm[i] > ' ' && pnm[i] < 0x7F)
			sd_serial[n++] = pnm[i];
	sd_serial[n++] = '-';
	for (int i = 7; i >= 0; i--)
		sd_serial[n++] = hex[(psn >> (i * 4)) & 0xF];
	sd_serial[n] = '\0';
}

/* CMD6: switch to high speed (50 MHz) when the card and host support it */
static void sd_high_speed() {
	if (!(host->caps & SDIO_HOST_CAP_HS))
		return;
	uint32_t status[16];
	uint8_t* s = (uint8_t*)status;
	if (sd_data(SD_SWITCH_FUNC, 0x00FFFFF1, 1, 64, s, false) || !(s[13] & 0x2))
		return;
	if (sd_data(SD_SWITCH_FUNC, 0x80FFFFF1, 1, 64, s, false) || (s[16] & 0xF) != 1)
		return;
	sd_delay_us(10);
	AuSdioSetHighSpeed(host, 1);
	AuSdioSetClock(host, SDIO_HS_HZ);
}

static int sd_card_init() {
	uint32_t r[4];
	sd_rca = 0;
	sd_cmd(SD_GO_IDLE, 0, SDIO_RSP_NONE);
	sd_delay_us(1000);

	bool v2 = false;
	if (sd_cmd(SD_SEND_IF_COND, 0x1AA, SDIO_RSP_R1, r) == 0) {
		if ((r[0] & 0xFFF) != 0x1AA)
			return -1;
		v2 = true;
	}

	uint32_t ocr = 0;
	for (int i = 0; i < 100; i++) {
		if (sd_app_cmd(SD_SEND_OP_COND, OCR_VDD | (v2 ? OCR_HCS : 0), SDIO_RSP_R3, r))
			return -2;
		ocr = r[0];
		if (ocr & OCR_BUSY)
			break;
		sd_delay_us(10000);
	}
	if (!(ocr & OCR_BUSY))
		return -3;
	sd_hc = (ocr & OCR_HCS) != 0;

	if (sd_cmd(SD_ALL_SEND_CID, 0, SDIO_RSP_R2, r))
		return -4;
	sd_parse_cid(r);

	if (sd_cmd(SD_SEND_RCA, 0, SDIO_RSP_R1, r))
		return -5;
	sd_rca = r[0] >> 16;

	if (sd_cmd(SD_SEND_CSD, sd_rca << 16, SDIO_RSP_R2, r))
		return -6;
	sd_blocks = sd_capacity(r);
	if (!sd_blocks)
		return -6;

	if (AuSdioSetClock(host, SDIO_DEFAULT_HZ))
		return -7;
	if (sd_cmd(SD_SELECT, sd_rca << 16, SDIO_RSP_R1B))
		return -8;
	if (!sd_hc && sd_cmd(SD_SET_BLOCKLEN, SD_BLOCK, SDIO_RSP_R1))
		return -9;
	if (host->caps & SDIO_HOST_CAP_4BIT) {
		if (sd_app_cmd(SD_SET_BUS_WIDTH, 2, SDIO_RSP_R1))
			return -10;
		AuSdioSetBusWidth(host, 4);
	}
	sd_high_speed();
	return 0;
}

static void sd_register(int index, uint64_t start, uint64_t blocks) {
	SDPart* p = &sd_parts[index];
	p->start = start;
	p->blocks = blocks;

	AuVDisk* d = AuCreateVDisk();
	strcpy(d->diskname, "sd0p");
	d->diskname[4] = (char)('1' + index);
	d->diskname[5] = '\0';
	strcpy(d->serialNumber, sd_serial);
	d->data = p;
	d->max_blocks = blocks;
	d->blockSize = SD_BLOCK;
	d->startingLBA = start;
	d->currentLBA = start;
	d->num_partition = 1;
	d->Read = sd_read;
#ifdef RPISD_WRITE
	d->Write = sd_write;
#endif
	AuVDiskCreateStorageFile(d->diskPath);
	AuSdioLog("[rpisd]: %s lba %d, %d MiB at %s \r\n", d->diskname, start, blocks >> 11, d->diskPath);
	AuVDiskRegister(d);
}

/* one vdisk per MBR partition; a card without an MBR is one vdisk */
static int sd_scan_partitions() {
	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return 0;
	uint8_t* mbr = (uint8_t*)P2V(phys);
	int found = 0;
	if (sd_transfer(0, 1, mbr, false) == 0 && mbr[510] == 0x55 && mbr[511] == 0xAA) {
		for (int i = 0; i < 4; i++) {
			uint8_t* e = mbr + 446 + i * 16;
			uint8_t type = e[4];
			uint64_t start = e[8] | (e[9] << 8) | (e[10] << 16) | ((uint64_t)e[11] << 24);
			uint64_t count = e[12] | (e[13] << 8) | (e[14] << 16) | ((uint64_t)e[15] << 24);
			if (!type || type == 0x05 || type == 0x0F || type == 0x85 || !count)
				continue;
			if (start + count > sd_blocks) {
				UARTDebugOut("[rpisd]: partition %d runs past the card, skipped \r\n", (uint64_t)(i + 1));
				continue;
			}
			sd_register(i, start, count);
			found++;
		}
	}
	AuPmmngrReleasePage(phys);
	if (!found) {
		sd_register(0, 0, sd_blocks);
		found = 1;
	}
	return found;
}

static int rpi_sd_initialize() {
	host = AuSdioFindHost(SDIO_ROLE_SD_SLOT, 0);
	if (!host) {
		AuSdioLog("[rpisd]: the board registered no SD card slot \r\n");
		return -1;
	}
	sd_lock = AuCreateSpinlock(false);

	/* a clean power cycle (the Pi 5 can switch the card off), then the
	 * controller at the identification clock */
	AuSdioPower(host, 0);
	AuSdioPower(host, 1);
	if (AuSdioHostReset(host)) {
		AuSdioLog("[rpisd]: SD host %s did not reset \r\n", host->name);
		return -1;
	}
	int r = sd_card_init();
	if (r) {
		AuSdioLog("[rpisd]: no usable SD card (step %d) \r\n", (uint64_t)-r);
		return -1;
	}
	/* on the kernel console too: no serial console on most setups */
	AuSdioLog("[rpisd]: %s card %s on %s, %d MiB, bus %d kHz (base %d kHz) \r\n", sd_hc ? "SDHC/XC" : "SDSC",
		sd_serial, host->name, sd_blocks >> 11, (uint64_t)(host->clock_hz / 1000),
		(uint64_t)(host->base_hz / 1000));
	sd_scan_partitions();
	return 0;
}

/*
 * AuDriverMain -- driver entry, called by the driver manager from
 * /board.cnf
 */
AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	return rpi_sd_initialize() ? 1 : 0;
}

/*
 * AuDriverUnload -- registered vdisks keep pointing at the driver, so it
 * stays resident
 */
AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 0;
}
