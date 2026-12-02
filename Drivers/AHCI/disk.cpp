/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2024, Manas Kamal Choudhury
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
#include "disk.h"
#include "ahci.h"
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <stdio.h>
#include <aucon.h>
#include <string.h>
#include <Fs/vdisk.h>
#include <Mm/kmalloc.h>
#include <Fs/Dev/devfs.h>
#include <Hal/serial.h>
#include <Hal/hal.h>
#include <Hal/x86_64_sched.h>
#include <Hal/x86_64_lowlevel.h>
#include <Sync/spinlock.h>
#include <emmintrin.h>

static constexpr uint32_t AHCI_TIMEOUT_US = 10000000U;
static constexpr uint32_t AHCI_STOP_TIMEOUT_US = 1000000U;

struct AHCIPortState {
	HBA_PORT* port;
	Spinlock lock;
	AuVDisk* disk;
	uint64_t dma[4];
	bool offline;
};

static AHCIPortState ahciPorts[32];

static AHCIPortState* ahciPortState(HBA_PORT* port, bool create) {
	if (!port)
		return nullptr;
	for (size_t i = 0; i < 32; ++i) {
		if (ahciPorts[i].port == port)
			return &ahciPorts[i];
	}
	if (!create)
		return nullptr;
	for (size_t i = 0; i < 32; ++i) {
		if (!ahciPorts[i].port) {
			ahciPorts[i].port = port;
			return &ahciPorts[i];
		}
	}
	return nullptr;
}

static uint64_t ahciClockUs() {
	timeval tv = {};
	if (AuGetTimeOfTheDay(&tv) != 0)
		return 0;
	return (uint64_t)tv.tv_sec * 1000000ULL + tv.tv_usec;
}

static bool ahciTimedOut(uint64_t start, uint64_t timeout_us) {
	const uint64_t now = ahciClockUs();
	return now >= start && now - start >= timeout_us;
}

void AHCISleep(uint32_t ms) {
	const uint64_t start = ahciClockUs();
	while (!ahciTimedOut(start, (uint64_t)ms * 1000))
		_mm_pause();
}
/*
 * AuAHCIStopCmd -- stops ahci dma engine
 * @param port - sata drive port
 */
static bool AuAHCIStopCmd(HBA_PORT* port) {
	if (!port)
		return false;
	volatile HBA_PORT* regs = port;
	regs->cmd &= ~PX_CMD_START;
	const uint64_t start = ahciClockUs();
	while (regs->cmd & PX_CMD_CR) {
		if (ahciTimedOut(start, AHCI_STOP_TIMEOUT_US))
			return false;
		_mm_pause();
	}
	regs->cmd &= ~PX_CMD_FRE;
	const uint64_t fr_start = ahciClockUs();
	while (regs->cmd & PX_CMD_FR) {
		if (ahciTimedOut(fr_start, AHCI_STOP_TIMEOUT_US))
			return false;
		_mm_pause();
	}
	return true;
}

/*
 * AuAHCIStartCmd -- starts command dma engine
 * @param port -- sata drive port
 */
static bool AuAHCIStartCmd(HBA_PORT* port) {
	if (!port)
		return false;
	volatile HBA_PORT* regs = port;
	const uint64_t start = ahciClockUs();
	while (regs->cmd & PX_CMD_CR) {
		if (ahciTimedOut(start, AHCI_STOP_TIMEOUT_US))
			return false;
		x64_pause();
	}
	regs->cmd |= PX_CMD_FRE;
	regs->cmd |= PX_CMD_START;
	return true;
}

static void ahciMarkOffline(AHCIPortState* state) {
	if (!state)
		return;
	state->offline = true;
	if (state->disk)
		state->disk->online = 0;
}

static bool ahciRecover(AHCIPortState* state) {
	if (!state || !state->port)
		return false;
	if (!AuAHCIStopCmd(state->port)) {
		ahciMarkOffline(state);
		return false;
	}
	volatile HBA_PORT* regs = state->port;
	if (regs->ci || regs->sact) {
		ahciMarkOffline(state);
		return false;
	}
	regs->ci = 0;
	regs->sact = 0;
	regs->serr = UINT32_MAX;
	regs->is = UINT32_MAX;
	if (!AuAHCIStartCmd(state->port)) {
		ahciMarkOffline(state);
		return false;
	}
	return true;
}

static constexpr uint32_t AHCI_SECTOR_BYTES = 512;
static constexpr uint32_t AHCI_PRD_MAX_BYTES = 1U << 22;
static constexpr uint64_t AHCI_LBA_LIMIT = 1ULL << 48;
static constexpr uint32_t AHCI_PORT_ERRORS =
	(1U << 31) | HBA_PX_IS_TFES | (1U << 29) | (1U << 28) |
	(1U << 27) | (1U << 26) | (1U << 24);

/* Non-NCQ polled commands share task-file and port status. Serialize each
 * port independently; a busy port queues callers instead of dropping them. */
static int ahciTransferLocked(HBA_PORT* port, uint64_t lba, uint32_t count,
						uint64_t phys, uint8_t opcode) {
	if (!port || !phys || (phys & 1) || !count ||
		count > AHCI_PRD_MAX_BYTES / AHCI_SECTOR_BYTES ||
		lba >= AHCI_LBA_LIMIT || count > AHCI_LBA_LIMIT - lba)
		return 0;
	const uint32_t bytes = count * AHCI_SECTOR_BYTES;
	if (phys > UINT32_MAX - (bytes - 1))
		return 0;
	AHCIPortState* state = ahciPortState(port, true);
	if (!state || state->offline)
		return 0;
	volatile HBA_PORT* regs = port;
	if (!(regs->cmd & PX_CMD_START) || regs->ci || regs->sact)
		return 0;
	const uint32_t busy = ATA_SR_BSY | ATA_SR_DRQ;
	const uint64_t waitStart = ahciClockUs();
	while (regs->tfd & busy) {
		if (ahciTimedOut(waitStart, AHCI_TIMEOUT_US)) {
			ahciRecover(state);
			return 0;
		}
		_mm_pause();
	}
	const uint64_t listPhys = ((uint64_t)regs->clbu << 32) | regs->clb;
	HBA_CMD_HEADER* cmd = (HBA_CMD_HEADER*)P2V(listPhys);
	const uint64_t tblPhys = ((uint64_t)cmd->ctbau << 32) | cmd->ctba;
	HBA_CMD_TABLE* tbl = (HBA_CMD_TABLE*)P2V(tblPhys);
	cmd->cfl = sizeof(FIS_REG_H2D) / sizeof(uint32_t);
	cmd->w = opcode == ATA_CMD_WRITE_DMA_EXT;
	cmd->prdtl = 1;
	cmd->prdbc = 0;
	memset(tbl, 0, sizeof(*tbl));
	tbl->prdt[0].data_base_address = (uint32_t)phys;
	tbl->prdt[0].data_byte_count = bytes - 1;
	FIS_REG_H2D* fis = (FIS_REG_H2D*)tbl->cmd_fis;
	fis->fis_type = FIS_TYPE_REG_H2D;
	fis->c = 1;
	fis->command = opcode;
	if (opcode != ATA_CMD_IDENTIFY) {
		fis->lba0 = lba & 0xff;
		fis->lba1 = (lba >> 8) & 0xff;
		fis->lba2 = (lba >> 16) & 0xff;
		fis->lba3 = (lba >> 24) & 0xff;
		fis->lba4 = (lba >> 32) & 0xff;
		fis->lba5 = (lba >> 40) & 0xff;
		fis->device = 1 << 6;
		fis->countl = count & 0xff;
		fis->counth = (count >> 8) & 0xff;
	}
	regs->is = UINT32_MAX;
	_mm_mfence();
	const uint32_t slot = 1U;
	const uint64_t issueStart = ahciClockUs();
	regs->ci = slot;
	while (regs->ci & slot) {
		if ((regs->is & AHCI_PORT_ERRORS) ||
			ahciTimedOut(issueStart, AHCI_TIMEOUT_US)) {
			/* Never release a caller buffer while the controller may DMA. */
			ahciRecover(state);
			return 0;
		}
		_mm_pause();
	}
	_mm_mfence();
	const uint32_t tfd = regs->tfd;
	const bool ok = !(regs->is & AHCI_PORT_ERRORS) &&
		!(tfd & (busy | ATA_SR_ERR | ATA_SR_DF)) &&
		((volatile HBA_CMD_HEADER*)cmd)->prdbc == bytes;
	return ok ? (int)bytes : 0;
}

static int ahciTransfer(HBA_PORT* port, uint64_t lba, uint32_t count,
						uint64_t phys, uint8_t opcode) {
	AHCIPortState* state = ahciPortState(port, true);
	if (!state)
		return 0;
	uint64_t irq_state = AuAcquireSpinlockIrqSave(&state->lock);
	const int result = ahciTransferLocked(port, lba, count, phys, opcode);
	AuReleaseSpinlockIrqRestore(&state->lock, irq_state);
	return result;
}



static int ahciTransferBuffer(HBA_PORT* port, uint64_t lba, uint32_t count,
							uint64_t buffer, uint8_t opcode) {
	if (!buffer || !count || (buffer & 1))
		return 0;
	AHCIPortState* state = ahciPortState(port, false);
	if (!state || !state->dma[3])
		return 0;
	const uint32_t sectors_per_page = PAGE_SIZE / AHCI_SECTOR_BYTES;
	uint32_t done = 0;
	uint64_t irq_state = AuAcquireSpinlockIrqSave(&state->lock);
	if (state->offline) {
		AuReleaseSpinlockIrqRestore(&state->lock, irq_state);
		return 0;
	}
	while (done < count) {
		const uint32_t chunk = (count - done > sectors_per_page) ?
			sectors_per_page : count - done;
		const uint32_t bytes = chunk * AHCI_SECTOR_BYTES;
		const uint64_t caller_phys = buffer +
			(uint64_t)done * AHCI_SECTOR_BYTES;
		if (opcode == ATA_CMD_WRITE_DMA_EXT)
			memcpy((void*)P2V(state->dma[3]), (void*)P2V(caller_phys), bytes);
		const int result = ahciTransferLocked(port, lba + done, chunk,
			state->dma[3], opcode);
		if (result != (int)bytes)
			break;
		if (opcode == ATA_CMD_READ_DMA_EXT)
			memcpy((void*)P2V(caller_phys), (void*)P2V(state->dma[3]), bytes);
		done += chunk;
	}
	AuReleaseSpinlockIrqRestore(&state->lock, irq_state);
	return (int)(done * AHCI_SECTOR_BYTES);
}

int AuAHCIDiskWrite(HBA_PORT* port, uint64_t lba, uint32_t count, uint64_t* buffer) {
	return ahciTransferBuffer(port, lba, count, (uint64_t)buffer,
		ATA_CMD_WRITE_DMA_EXT);
}

int AuAHCIVDiskRead(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	if (!disk || !disk->online)
		return 0;
	const int bytes = ahciTransferBuffer((HBA_PORT*)disk->data, lba, count,
		(uint64_t)buffer, ATA_CMD_READ_DMA_EXT);
	return bytes / AHCI_SECTOR_BYTES;
}

int AuAHCIVDiskWrite(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	if (!disk || !disk->online)
		return 0;
	return AuAHCIDiskWrite((HBA_PORT*)disk->data, lba, count, buffer);
}

size_t AHCIDiskWrite(AuVFSNode* _node_, AuVFSNode* file, uint64_t* buffer, uint32_t len) {
	if (!file || !buffer || !len || len > PAGE_SIZE ||
		len % AHCI_SECTOR_BYTES || file->pos % AHCI_SECTOR_BYTES)
		return 0;
	const uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (!phys)
		return 0;
	memcpy((void*)P2V(phys), buffer, len);
	const int written = AuAHCIVDiskWrite((AuVDisk*)file->device,
		file->pos / AHCI_SECTOR_BYTES, len / AHCI_SECTOR_BYTES, (uint64_t*)phys);
	AuPmmngrReleasePage(phys);
	return written;
}

size_t AHCIDiskRead(AuVFSNode* _node_, AuVFSNode* file, uint64_t* buffer, uint32_t len) {
	if (!file || !buffer || !len || len > PAGE_SIZE ||
		len % AHCI_SECTOR_BYTES || file->pos % AHCI_SECTOR_BYTES)
		return 0;
	const uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (!phys)
		return 0;
	const int read = AuAHCIVDiskRead((AuVDisk*)file->device,
		file->pos / AHCI_SECTOR_BYTES, len / AHCI_SECTOR_BYTES, (uint64_t*)phys);
	const size_t bytes = read * AHCI_SECTOR_BYTES;
	if (bytes)
		memcpy(buffer, (void*)P2V(phys), bytes);
	AuPmmngrReleasePage(phys);
	return bytes;
}

/*
* AuAHCIDiskInitialise -- initialize the ahci sata disk
* @param port -- SATA Drive Port memory
* @param slot -- slot number
*/
void AHCIDiskInitialise(AHCIController *controller,HBA_PORT* port) {
	AHCIPortState* state = ahciPortState(port, true);
	if (!state)
		return;
	if (!AuAHCIStopCmd(port)) {
		ahciMarkOffline(state);
		return;
	}
	volatile HBA_PORT* regs = port;
	regs->ie = 0;
	regs->is = UINT32_MAX;

	/* Allocate all DMA storage before enabling an engine. The legacy PMM
	 * cannot guarantee an address ceiling, so reject unsuitable pages. */
	uint64_t dma[4] = {};
	for (uint32_t i = 0; i < 4; ++i) {
		dma[i] = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
		if (!dma[i] || dma[i] > UINT32_MAX - (PAGE_SIZE - 1)) {
			for (uint32_t j = 0; j <= i; ++j) {
				if (dma[j] && dma[j] != UINT64_MAX)
					AuPmmngrReleasePage(dma[j]);
			}
			return;
		}
		memset((void*)P2V(dma[i]), 0, PAGE_SIZE);
	}
	state->dma[0] = dma[0];
	state->dma[1] = dma[1];
	state->dma[2] = dma[2];
	state->dma[3] = dma[3];
	state->offline = false;
	state->disk = nullptr;
	regs->clb = (uint32_t)dma[0];
	regs->clbu = 0;
	regs->fb = (uint32_t)dma[1];
	regs->fbu = 0;
	HBA_CMD_HEADER* cmd = (HBA_CMD_HEADER*)P2V(dma[0]);
	cmd->ctba = (uint32_t)dma[2];
	regs->serr = UINT32_MAX;
	regs->cmd &= ~HBA_PX_CMD_ICC;
	regs->cmd |= PX_CMD_POD | PX_CMD_SUD | HBA_PX_CMD_ICC_ACTIVE;
	_mm_mfence();
	if (!AuAHCIStartCmd(port) ||
		!ahciTransfer(port, 0, 1, dma[3], ATA_CMD_IDENTIFY)) {
		if (AuAHCIStopCmd(port)) {
			for (uint32_t i = 0; i < 4; ++i)
				AuPmmngrReleasePage(dma[i]);
			state->dma[0] = state->dma[1] = state->dma[2] =
				state->dma[3] = 0;
		} else {
			ahciMarkOffline(state);
		}
		return;
	}
	const uint8_t* ide_buf = (const uint8_t*)P2V(dma[3]);
	char ata_device_name[sizeof(((AuVDisk*)0)->diskname)] = {};
	for (size_t i = 0; i + 1 < sizeof(ata_device_name); i++)
		ata_device_name[i] = ide_buf[54 + (i ^ 1U)];

	AuVDisk* disk = AuCreateVDisk();
	if (!disk) {
		if (AuAHCIStopCmd(port)) {
			for (uint32_t i = 0; i < 4; ++i)
				AuPmmngrReleasePage(dma[i]);
			state->dma[0] = state->dma[1] = state->dma[2] =
				state->dma[3] = 0;
		} else {
			ahciMarkOffline(state);
		}
		return;
	}
	strcpy(disk->diskname, ata_device_name);
	disk->data = port;
	disk->Read = AuAHCIVDiskRead;
	disk->Write = AuAHCIVDiskWrite;
	disk->max_blocks = 0;
	disk->currentLBA = 0;
	disk->online = 1;

	int diskID = controller->CurrentPortID;
	char filename[32];
	strcpy(filename, "ahci");
	int offset = strlen(filename);
	sztoa(diskID, filename + offset, 10);

	strcpy(disk->diskPath, controller->controllerpath);
	offset = strlen(disk->diskPath);
	strcpy(disk->diskPath + offset, "/");
	offset = strlen(disk->diskPath);
	strcpy(disk->diskPath + offset, filename);

	if (AuVDiskRegister(disk) != 0) {
		kfree(disk);
		if (AuAHCIStopCmd(port)) {
			for (uint32_t i = 0; i < 4; ++i)
				AuPmmngrReleasePage(dma[i]);
			state->dma[0] = state->dma[1] = state->dma[2] =
				state->dma[3] = 0;
		} else {
			ahciMarkOffline(state);
		}
		return;
	}
	state->disk = disk;

	AuVFSNode* file = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	if (!file) {
		/* Keep the registered disk and DMA storage coherent; callers can
		 * still observe it as offline instead of using freed command data. */
		ahciMarkOffline(state);
		return;
	}
	memset(file, 0, sizeof(AuVFSNode));
	strcpy(file->filename, filename);
	file->flags = FS_FLAG_DEVICE;
	file->device = disk;
	file->write = AHCIDiskWrite;
	file->read = AHCIDiskRead;

	AuDevFSAddFile(controller->devfs, controller->controllerpath, file);
	controller->CurrentPortID++;
}