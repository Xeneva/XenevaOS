/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2023, Manas Kamal Choudhury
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

#include <aurora.h>
#include <Drivers/usb.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <aucon.h>
#include <Fs/vdisk.h>
#include <Hal/serial.h>
#include <stdio.h>
#include <limits.h>
#include <Sync/spinlock.h>
#include <emmintrin.h>



#define SCSI_CMD_BLK_SIGNATURE 0x43425355 //('USBC')
#define SCSI_CMD_FLAG_INPUT 0x80
#define SCSI_CMD_FLAG_OUTPUT 0x00
#define SCSI_CMD_STATUS_SIGNATURE 0x53425355
#define SCSI_STATUS_FAILED 1

#pragma pack(push,1)
typedef struct _scsi_cmd_ {
	uint32_t signature;
	uint32_t tag;
	uint32_t dataBytes;
	uint8_t flags;
	uint8_t lun;
	uint8_t cmdBytes;
	uint8_t cmd[16];
}SCSICommand;
#pragma pack(pop)

#pragma pack(push,1)
typedef struct _scsi_status_ {
	uint32_t signature;
	uint32_t tag;
	uint32_t residue;
	uint8_t status;
}SCSIStatus;
#pragma pack(pop)

#pragma pack(push,1)
typedef struct _scsi_inquiry_resp_ {
	uint8_t preipheralDeviceType;
	uint8_t removalMedia;
	uint8_t version;
	uint8_t responseDataFormat;
	uint8_t additionalLength;
	uint8_t reserved[3];
	char vendorID[8];
	char productID[16];
	char productRev[4];
}SCSIInquiryResponse;
#pragma pack(pop)

#pragma pack(push,1)
typedef struct _scsi_capacity_resp_ {
	uint32_t lbaCount;
	uint32_t blockSize;
}SCSICapacityResponse;
#pragma pack(pop)

static_assert(sizeof(SCSICommand) == 31 && sizeof(SCSIStatus) == 13, "BOT wire sizes");
static_assert(PAGE_SIZE <= UINT16_MAX, "bulk callback length is 16-bit");

/* The legacy wait API is host-wide.  The host now matches each wait against
 * this command's exact terminal TRB; never overlap commands here. */
static bool mscActive;
static bool mscRetired;
static uint32_t mscTag;
static AuVDisk* mscDisk;
static Spinlock mscCommandLock;

static void mscReleaseCommand() {
	uint64_t irq = AuAcquireSpinlockIrqSave(&mscCommandLock);
	mscActive = false;
	AuReleaseSpinlockIrqRestore(&mscCommandLock, irq);
}

static void mscStopCommands() {
	uint64_t irq = AuAcquireSpinlockIrqSave(&mscCommandLock);
	mscRetired = true;
	AuReleaseSpinlockIrqRestore(&mscCommandLock, irq);
}
/*
* AuUSBDriverUnload -- deattach the driver from
* aurora system
*/
AU_EXTERN AU_EXPORT int AuUSBDriverUnload(AuUSBDeviceStruc* dev) {
	(void)dev;
	mscStopCommands();
	/* Retire removes the mount/registry entry but deliberately leaves old
	 * vdisk handles stale.  Never revive this object on a later plug. */
	if (mscDisk) {
		AuVDiskRetire(mscDisk);
		mscDisk = NULL;
	}
	return 0;
}

extern "C" int _fltused = 1;

/* The host matches each bulk TD's completion. A timeout does not cancel
 * DMA, so use owned pages and require a tag-matched CSW before reuse. */
static bool mscCommand(AuUSBDeviceStruc* dev, const uint8_t* cmd, uint8_t cmdBytes,
					   void* buffer, uint16_t bytes, bool write) {
	if (!cmd || !cmdBytes || cmdBytes > sizeof(SCSICommand::cmd))
		return false;
	if (!dev || !dev->AuGetBulkEndpoint || !dev->AuBulkTranfer || !dev->AuUSBWait ||
		!buffer || !bytes || bytes > PAGE_SIZE)
		return false;
	uint64_t irq = AuAcquireSpinlockIrqSave(&mscCommandLock);
	bool unavailable = mscActive || mscRetired;
	if (!unavailable)
		mscActive = true;
	AuReleaseSpinlockIrqRestore(&mscCommandLock, irq);
	if (unavailable)
		return false;
	void* bulkIn = dev->AuGetBulkEndpoint(dev, 1);
	void* bulkOut = dev->AuGetBulkEndpoint(dev, 0);
	if (!bulkIn || !bulkOut) {
		mscReleaseCommand();
		return false;
	}

	/* A single data page avoids both the callback's uint16_t truncation
	 * and reliance on contiguous allocations from the legacy PMM. */
	uint64_t ctrlPhys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	uint64_t dataPhys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (!ctrlPhys || ctrlPhys == UINT64_MAX || !dataPhys || dataPhys == UINT64_MAX) {
		if (ctrlPhys && ctrlPhys != UINT64_MAX)
			AuPmmngrReleasePage(ctrlPhys);
		if (dataPhys && dataPhys != UINT64_MAX)
			AuPmmngrReleasePage(dataPhys);
		mscReleaseCommand();
		return false;
	}
	const uint64_t cswPhys = ctrlPhys + 64;
	auto* cbw = (SCSICommand*)P2V(ctrlPhys);
	auto* csw = (volatile SCSIStatus*)P2V(cswPhys);
	void* data = (void*)P2V(dataPhys);
	const uint32_t tag = ++mscTag;
	memset(cbw, 0, sizeof(*cbw));
	cbw->signature = SCSI_CMD_BLK_SIGNATURE;
	cbw->tag = tag;
	cbw->dataBytes = bytes;
	cbw->flags = write ? SCSI_CMD_FLAG_OUTPUT : SCSI_CMD_FLAG_INPUT;
	cbw->cmdBytes = cmdBytes;
	memcpy(cbw->cmd, cmd, cmdBytes);
	csw->signature = UINT32_MAX;
	csw->tag = ~tag;
	csw->residue = UINT32_MAX;
	csw->status = 0xFF;
	if (write)
		memcpy(data, buffer, bytes);
	else
		memset(data, 0, bytes);

	_mm_mfence();
	dev->AuBulkTranfer(dev, ctrlPhys, sizeof(*cbw), bulkOut);
	bool gotEvent = dev->AuUSBWait(dev, USB_WAIT_EVENT_TRANSFER) >= 0;
	if (gotEvent) {
		dev->AuBulkTranfer(dev, dataPhys, bytes, write ? bulkOut : bulkIn);
		gotEvent = dev->AuUSBWait(dev, USB_WAIT_EVENT_TRANSFER) >= 0;
	}
	if (gotEvent) {
		dev->AuBulkTranfer(dev, cswPhys, sizeof(*csw), bulkIn);
		gotEvent = dev->AuUSBWait(dev, USB_WAIT_EVENT_TRANSFER) >= 0;
	}
	_mm_mfence();
	const uint8_t status = csw->status;
	const uint32_t residue = csw->residue;
	const bool valid = gotEvent && csw->signature == SCSI_CMD_STATUS_SIGNATURE &&
		csw->tag == tag && residue <= bytes && status <= SCSI_STATUS_FAILED;
	const bool ok = valid && status == 0 && residue == 0;
	if (gotEvent) {
		/* The host matched the terminal CSW event to this exact TRB, so
		 * all three TDs are quiescent even when the CSW contents are
		 * malformed or report command failure. */
		if (ok && !write)
			memcpy(buffer, data, bytes);
		AuPmmngrReleasePage(dataPhys);
		AuPmmngrReleasePage(ctrlPhys);
		if (!valid)
			mscStopCommands();
	} else {
		/* No exact terminal completion: DMA ownership is unknown.  Transfer
		 * both pages to the host's quarantine; it may reclaim them only
		 * after exact Disable Slot quiescence. */
		if (dev->AuUSBQuarantineDMA) {
			dev->AuUSBQuarantineDMA(dev, dataPhys);
			dev->AuUSBQuarantineDMA(dev, ctrlPhys);
		}
		mscStopCommands();
		SeTextOut("USB MSC -- completion unconfirmed; DMA memory quarantined\r\n");
	}
	mscReleaseCommand();
	return ok;
}

static uint32_t cpuBe32(uint32_t value) {
	return ((value >> 24) & 0x000000FF) |
		((value >> 8) & 0x0000FF00) |
		((value << 8) & 0x00FF0000) |
		((value << 24) & 0xFF000000);
}

static int mscIO(AuVDisk* disk, uint64_t lba, uint32_t count,
				 uint64_t* buffer, bool write) {
	if (!disk || !disk->online || !disk->data || !buffer || !count || lba > UINT32_MAX ||
		count - 1ULL > UINT32_MAX - lba ||
		lba >= disk->max_blocks || count > disk->max_blocks - lba)
		return 0;
	const uint64_t blockSize = disk->blockSize;
	if (!blockSize || blockSize > PAGE_SIZE || count > INT_MAX / blockSize)
		return 0;
	const uint32_t maxBlocks = PAGE_SIZE / blockSize;
	auto* dev = (AuUSBDeviceStruc*)disk->data;
	/* Legacy vdisk callbacks take a physical buffer; only the driver's
	 * staging pages, never the caller's buffer, are submitted to xHCI. */
	if ((uint64_t)buffer > UINT64_MAX - (count * blockSize - 1))
		return 0;
	auto* data = (uint8_t*)P2V((uint64_t)buffer);
	uint32_t done = 0;
	while (done < count) {
		uint32_t chunk = count - done;
		if (chunk > maxBlocks)
			chunk = maxBlocks;
		uint32_t sector = (uint32_t)(lba + done);
		uint8_t cmd[10] = {
			(uint8_t)(write ? 0x2A : 0x28), 0,
			(uint8_t)(sector >> 24), (uint8_t)(sector >> 16),
			(uint8_t)(sector >> 8), (uint8_t)sector, 0,
			(uint8_t)(chunk >> 8), (uint8_t)chunk, 0
		};
		if (!mscCommand(dev, cmd, sizeof(cmd), data + done * blockSize,
						(uint16_t)(chunk * blockSize), write))
			break;
		done += chunk;
	}
	return write ? (int)(done * blockSize) : (int)done;
}

int AuUSBVDiskRead(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	return mscIO(disk, lba, count, buffer, false);
}

int AuUSBVDiskWrite(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	return mscIO(disk, lba, count, buffer, true);
}
/*
* AuUSBDriverMain -- Main entry for USB driver 
*/
AU_EXTERN AU_EXPORT int AuUSBDriverMain(AuUSBDeviceStruc* dev) {
	if (!dev)
		return -1;

	/* Probe with the same DMA ownership and CSW checks used for disk I/O. */
	const uint8_t inquiry[6] = {0x12, 0, 0, 0, sizeof(SCSIInquiryResponse), 0};
	SCSIInquiryResponse resp;
	if (!mscCommand(dev, inquiry, sizeof(inquiry), &resp, sizeof(resp), false))
		return -1;
	const uint8_t capacity[10] = {0x25};
	SCSICapacityResponse capresp;
	if (!mscCommand(dev, capacity, sizeof(capacity), &capresp, sizeof(capresp), false))
		return -1;
	const uint32_t lastLba = cpuBe32(capresp.lbaCount);
	const uint32_t blockSz = cpuBe32(capresp.blockSize);
	if (lastLba == UINT32_MAX || !blockSz || blockSz > PAGE_SIZE)
		return -1;
	const uint64_t blocks = (uint64_t)lastLba + 1;
	AuTextOut("USB MSC Capacity %f GB \n", (double)(blocks * blockSz) / (1024 * 1024 * 1024));

	AuVDisk* disk = AuCreateVDisk();
	if (!disk)
		return -1;
	strcpy(disk->diskname, "USB ");
	memcpy(disk->diskname + 4, resp.productID, sizeof(resp.productID));
	disk->diskname[4 + sizeof(resp.productID)] = '\0';

	
	disk->data = dev;
	disk->max_blocks = blocks;
	disk->currentLBA = 0;
	disk->blockSize = blockSz;
	disk->Read = AuUSBVDiskRead;
	disk->Write = AuUSBVDiskWrite;


	int diskID = dev->deviceID;
	char filename[32];
	strcpy(filename, "usbmsc");
	int offset = strlen(filename);
	sztoa(diskID, filename + offset, 10);

	char fspath[32] = {};
	AuVDiskCreateStorageFile(fspath);

	strcpy(disk->diskPath, fspath);
	offset = strlen(disk->diskPath);
	strcpy(disk->diskPath + offset, "/");
	offset = strlen(disk->diskPath);
	strcpy(disk->diskPath + offset, filename);

	AuTextOut("USB MSC Diskpath -> %s \n", disk->diskPath);

	if (AuVDiskRegister(disk) != 0) {
		kfree(disk);
		return -1;
	}
	mscDisk = disk;


	AuTextOut("USB MSC driver initialised \n");

	return 0;
}