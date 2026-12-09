/**
* @file vdisk.c
*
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

#include <Fs/vdisk.h>
#include <Fs/_gpt.h>
#include <Mm/kmalloc.h>
#include <_null.h>
#include <aucon.h>
#include <Mm/pmmngr.h>
#include <string.h>
#include <stdio.h>
#include <Fs/Dev/devfs.h>
#include <Drivers/uart.h>
#include <Fs/fsprobe.h>
#include <Fs/Fat/Fat.h>
#include <Hal/sched.h>
#include <Hal/lowlevel.h>
#include <Sync/spinlock.h>
#include <Fs/Ext2/ext2.h>
#ifdef ARCH_ARM64
#include <Fs/XFS/xfs.h>
#endif

AuVDisk* VdiskArray[MAX_VDISK_DEVICES];
int _vdisk_num_;
static Spinlock vdisk_io_lock;
static int AuVDiskRegisterPartition(AuVDisk* vdisk);

int AuVDiskCanIO(AuVDisk* disk) {
	uint64_t daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	int ok = disk && disk->online;
	AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
	return ok;
}

int AuVDiskPin(AuVDisk* disk, uint64_t generation) {
	uint64_t daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	int ok = disk && disk->online &&
			 (!generation || generation == disk->media_generation);
	if (ok)
		disk->io_users++;
	AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
	return ok;
}

void AuVDiskUnpin(AuVDisk* disk) {
	uint64_t daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	disk->io_users--;
	AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
}

uint64_t AuVDiskVolumeBlocks(const AuVDisk* disk) {
	if (!disk || disk->startingLBA >= disk->max_blocks)
		return 0;
	if (!disk->num_partition)
		return disk->max_blocks - disk->startingLBA;
	if (disk->last_lba < disk->startingLBA || disk->last_lba >= disk->max_blocks)
		return 0;
	return disk->last_lba - disk->startingLBA + 1;
}

/**
 * @brief AuVDiskInitialise -- initialise the vdisk
 */
void AuVDiskInitialise() {
	for (int i = 0; i < MAX_VDISK_DEVICES; i++)
		VdiskArray[i] = NULL;

	_vdisk_num_ = 0;
	AuTextOut("[aurora]: virtual disk system initialized \r\n");
}

/**
 * @brief AuVDiskCreateStorageFile -- creates a storage
 * directory in device file system
 * @param output -- Pointer to memory where to store
 * composite string value
 */
AU_EXTERN AU_EXPORT int AuVDiskCreateStorageFile(char* output) {
	int value = _vdisk_num_;
	char dirname[10];
	memset(dirname, 0, 10);
	strcpy(dirname, "disk");
	dirname[strlen(dirname) + 1] = '\0';
	int offset = strlen(dirname);
	char value_[5];
	sztoa(value, value_, 10);
	strcpy(dirname + offset, value_);
	value_[strlen(value_) + 1] = '\0';
	char path[32];
	memset(path, 0, 32);
	strcpy(path, "/dev/");
	path[strlen(path) + 1] = '\0';
	int path_offset = strlen(path);
	strcpy(path + path_offset, dirname);

	/* Now copy the entire path to output */
	strcpy(output, path);

	/* Create a directory for this disk */
	AuVFSNode* fs = AuVFSFind("/dev");
	AuDevFSCreateFile(fs, path, FS_FLAG_DIRECTORY);
	_vdisk_num_++;
	return value;
}

/**
 * @brief AuVDiskGetIndex -- returns a vdisk index
 */
uint8_t AuVDiskGetIndex() {
	for (uint8_t i = 0; i < MAX_VDISK_DEVICES; i++) {
		if (!VdiskArray[i])
			return i;
	}
	return UINT8_MAX;
}

/**
 * @brief AuCreateVDisk -- creates a vdisk and
 * return to the caller
 * @return return the newly created empty vdisk
 * structure
 */
AuVDisk* AuCreateVDisk() {
	AuVDisk* vdisk = (AuVDisk*)kmalloc(sizeof(AuVDisk));
	if (!vdisk)
		return NULL;
	memset(vdisk, 0, sizeof(AuVDisk));
	return vdisk;
}

/**
 * @brief AuVDiskRead -- reads a disk block from registered disk
 * @param disk -- Pointer to vdsik structure
 * @param lba -- Linear block address to read
 * @param count -- number of blocks to read
 * @param buffer -- Buffer, where to store the data
 * @return return the amount of data being read in bytes
 */
static int vdisk_access_ok(AuVDisk* disk, uint64_t lba, uint32_t count) {
	uint64_t blocks = AuVDiskVolumeBlocks(disk);
	return count && lba < blocks && count <= blocks - lba;
}

size_t AuVDiskRead(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	if (!buffer || !AuVDiskPin(disk, 0))
		return 0;
	int result = 0;
	if (disk->Read && vdisk_access_ok(disk, lba, count))
		result = disk->Read(disk, disk->startingLBA + lba, count, buffer);
	AuVDiskUnpin(disk);
	return result > 0 ? (size_t)result : 0;
}

/**
* @brief AuVDiskWrite -- reads a disk block from registered disk
* @param disk -- Pointer to vdsik structure
* @param lba -- Linear block address to read
* @param count -- number of blocks to read
* @param buffer -- Buffer, where to store the data
* @return the amount of data being written in bytes
*/
size_t AuVDiskWrite(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	if (!buffer || !AuVDiskPin(disk, 0))
		return 0;
	int result = 0;
	if (disk->Write && vdisk_access_ok(disk, lba, count))
		result = disk->Write(disk, disk->startingLBA + lba, count, buffer);
	AuVDiskUnpin(disk);
	return result > 0 ? (size_t)result : 0;
}

/**
 * @brief AuVDiskFlush -- flushes a single registered disk's write
 * cache, if its driver provides one (no-op otherwise)
 * @param disk -- Pointer to vdisk structure
 */
int AuVDiskFlush(AuVDisk* disk) {
	if (!AuVDiskPin(disk, 0))
		return 0;
	int rc = disk->Flush ? disk->Flush(disk) : 0;
	AuVDiskUnpin(disk);
	return rc;
}

/**
 * @brief AuVDiskFlushAll -- flushes every registered disk's write
 * cache; called before power-down/reset so no dirty device-side
 * cache is lost
 */
void AuVDiskFlushAll() {
	for (int i = 0; i < MAX_VDISK_DEVICES; i++) {
		if (VdiskArray[i])
			AuVDiskFlush(VdiskArray[i]);
	}
}

/* Find a disk by the mount point it reserved at registration. */
static AuVDisk* vdisk_by_mount_name(const char* name) {
	if (!name)
		return NULL;
	if (name[0] == '/')
		name++;
	if (!name[0] || name[1])
		return NULL;
	for (int i = 0; i < MAX_VDISK_DEVICES; i++) {
		AuVDisk* vdisk = VdiskArray[i];
		if (vdisk && vdisk->fsys &&
			strcmp(vdisk->fsys->filename, name) == 0)
			return vdisk;
	}
	return NULL;
}

/* Attach a volume's file system unless it is already attached. */
static int vdisk_attach(AuVDisk* vdisk) {
	if (!vdisk)
		return -1;
	/* A volume with no recognised filesystem is healthy; there is simply
	 * nothing to attach.  Do not turn that into a transport failure. */
	if (!vdisk->fsys)
		return 0;
	if (vdisk->mounted)
		return 0;
	/* Explicit remount: discard cached metadata before revalidation. */
	if (vdisk->fsys->close)
		vdisk->fsys->close(vdisk->fsys, vdisk->fsys);
	if ((vdisk->fsys->flags & FS_FLAG_REVALIDATABLE) &&
		(!vdisk->fsys->revalidate || vdisk->fsys->revalidate(vdisk->fsys) != 0)) {
		UARTDebugOut("[vdisk]: %s media changed; refusing reattach\r\n",
					 vdisk->diskname);
		return -1;
	}
	if (AuVFSAddFileSystem(vdisk->fsys) != 0)
		return -1;
	vdisk->mounted = 1;
	return 0;
}

/* Detach a volume's file system unless it is already detached. */
static void vdisk_detach(AuVDisk* vdisk) {
	if (!vdisk->fsys || !vdisk->mounted)
		return;
	AuVFSRemoveFileSystem(vdisk->fsys);
	if (vdisk->fsys->close)
		vdisk->fsys->close(vdisk->fsys, vdisk->fsys);
	vdisk->mounted = 0;
}

/**
 * @brief AuVDiskMount -- reattach a volume's file system at the letter
 * reserved when it was first registered
 * @param name -- one-letter mount point, with or without a leading '/'
 * @return 0 on success, -1 for an unknown or offline volume
 */
int AuVDiskMount(const char* name) {
	AuVDisk* vdisk = vdisk_by_mount_name(name);
	if (!vdisk || !vdisk->fsys || !AuVDiskPin(vdisk, 0))
		return -1;
	int rc = vdisk_attach(vdisk);
	AuVDiskUnpin(vdisk);
	if (rc != 0)
		return rc;
	if (vdisk->mounted)
		UARTDebugOut("[vdisk]: %s mounted at %s\r\n", vdisk->diskname,
					 vdisk->fsys->filename);
	return 0;
}

/**
 * @brief AuVDiskUnmount -- flush and detach a volume's file system.  The
 * node, its FatFS and the reserved letter stay allocated for a remount.
 * @param name -- one-letter mount point, with or without a leading '/'
 * @return 0 on success, -1 for an unknown/unmounted volume or the root
 */
int AuVDiskUnmount(const char* name) {
	AuVDisk* vdisk = vdisk_by_mount_name(name);
	if (!vdisk || !vdisk->mounted)
		return -1;
	/* The root file system is not a removable volume; the 26 mount
	 * letters only describe the disks registered below it. */
	if (strcmp(vdisk->fsys->filename, "/") == 0 || !AuVDiskPin(vdisk, 0))
		return -1;
	AuVDiskFlush(vdisk);
	vdisk_detach(vdisk);
	AuVDiskUnpin(vdisk);
	UARTDebugOut("[vdisk]: %s unmounted from %s\r\n", vdisk->diskname,
				 vdisk->fsys->filename);
	return 0;
}

/* The removed device cannot serve new requests. Drain in-flight I/O before
 * the host recycles its transport state. Keep the offline objects for old
 * handles, but never reserve a mount letter or disk slot for them. */
AU_EXTERN AU_EXPORT void AuVDiskRetire(AuVDisk* vdisk) {
	if (!vdisk)
		return;

	uint64_t daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	if (!vdisk->online || vdisk->draining) {
		AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
		return;
	}
	vdisk->draining = 1;
	vdisk->online = 0;
	while (vdisk->io_users) {
		/* Keep IRQs masked between putting the worker to sleep and
		 * scheduling it away; the spinlock itself must not be held. */
		uint64_t masked = read_daif();
		AuReleaseSpinlockIrqRestore(&vdisk_io_lock, masked);
		AuSchedYieldMs(1);
		/* The cooperative resume path returns with IRQs masked. */
		restore_daif(daif);
		daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	}
	vdisk->media_generation++;
	AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
	vdisk_detach(vdisk);

	char letter = vdisk->fsys ? vdisk->fsys->filename[0] : '\0';
	daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	if (VdiskArray[vdisk->__VDiskID] == vdisk)
		VdiskArray[vdisk->__VDiskID] = NULL;
	vdisk->draining = 0;
	AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
	if (letter != '/' && letter != '\0')
		AuVFSReleaseMountPointLetter(letter);
}

/**
 * @brief AuVDiskRegisterPartition - Gether all informations about the partition
 * for now, only GUID Partition is supported
 * @param vdisk -- VDisk structure pointer
 */
static int AuVDiskRegisterPartition(AuVDisk* vdisk) {
	if (!vdisk->Read || !vdisk->max_blocks)
		return -1;
	if (vdisk->max_blocks == 1 || (vdisk->blockSize && vdisk->blockSize != 512))
		return 0;
	/* The allocator returns a physical address.  The kernel runs from the
	 * higher half, so only the direct map alias is dereferenceable here. */
	uint64_t buffer_phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	uint64_t* buffer;
	GPTHeader* header;
	uint32_t entry_size, entries, per_sector, sector, scanned;
	uint64_t table_lba;

	if (buffer_phys == PMM_INVALID_PHYS)
		return -1;
	buffer = (uint64_t*)P2V(buffer_phys);

	memset(buffer, 0, 4096);
	if (vdisk->Read(vdisk, 1, 1, buffer) != 512) {
		AuPmmngrReleasePage(buffer_phys);
		return -1;
	}
	if (memcmp(buffer, "EFI PART", 8) != 0) {
		AuPmmngrReleasePage(buffer_phys);
		return 0;
	}

	header = (GPTHeader*)buffer;
	entry_size = header->size_of_part;
	entries = header->num_part_entries;
	table_lba = header->part_table_lba;
	/* The kernel stores one partition per vdisk, so stop at the first used
	 * entry.  An entry is 128 bytes by default but the header is allowed to
	 * grow it; reject anything that cannot fit in a sector buffer. */
	if (entry_size < sizeof(GPTPartition) || entry_size > 512 ||
		512 % entry_size || !entries || !table_lba) {
		UARTDebugOut("[vdisk]: %s bad gpt entry size %d\r\n", vdisk->diskname,
					 (int)entry_size);
		AuPmmngrReleasePage(buffer_phys);
		return -1;
	}
	if (entries > MAX_PARTITION_PER_DISK)
		entries = MAX_PARTITION_PER_DISK;
	per_sector = 512 / entry_size;
	scanned = 0;
	for (sector = 0; scanned < entries; sector++) {
		uint32_t in_sector = entries - scanned;
		uint32_t i;

		if (in_sector > per_sector)
			in_sector = per_sector;
		memset(buffer, 0, 4096);
		if (table_lba >= vdisk->max_blocks ||
			sector >= vdisk->max_blocks - table_lba ||
			vdisk->Read(vdisk, table_lba + sector, 1, buffer) != 512)
			break;
		for (i = 0; i < in_sector; i++) {
			GPTPartition* part =
				(GPTPartition*)((uint8_t*)buffer + i * entry_size);
			char name[37];
			int n = 0;

			if (!part->first_lba || part->last_lba < part->first_lba ||
				part->last_lba >= vdisk->max_blocks)
				continue;
			/* Partition names are UTF-16LE.  The log is ASCII, so copy
			 * the low byte of each code unit and stop at the terminator
			 * or the end of the field. */
			while (n < 36 && part->part_name[n * 2]) {
				name[n] = (char)part->part_name[n * 2];
				n++;
			}
			name[n] = '\0';

			vdisk->startingLBA = part->first_lba;
			vdisk->last_lba = part->last_lba;
			vdisk->currentLBA = vdisk->startingLBA;
			vdisk->num_partition = 1;
			vdisk->part_guid = part->part_guid;
			vdisk->part_unique_guid = part->part_unique_guid;
			UARTDebugOut("[vdisk]: %s gpt partition %d lba %d name %s\r\n",
						 vdisk->diskname, (int)(scanned + i),
						 (int)part->first_lba, name);
			AuPmmngrReleasePage(buffer_phys);
			return 0;
		}
		scanned += in_sector;
	}

	UARTDebugOut("[vdisk]: %s has no gpt partition\r\n", vdisk->diskname);
	AuPmmngrReleasePage(buffer_phys);
	return -1;
}

/**
* @brief AuVDiskRegister -- adds a vdisk service to the list
* @param disk -- disk to add
*/
int AuVDiskRegister(AuVDisk* disk) {
	if (!disk)
		return -1;
	/* The raw transport must admit the scan before the disk is published. */
	uint64_t daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	disk->online = 1;
	AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
	int scan = AuVDiskRegisterPartition(disk);

	daif = AuAcquireSpinlockIrqSave(&vdisk_io_lock);
	uint8_t _index = AuVDiskGetIndex();
	if (scan != 0 || _index >= MAX_VDISK_DEVICES) {
		disk->online = 0;
		AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
		UARTDebugOut("[vdisk]: %s registration failed: %s\r\n", disk->diskname,
					 scan != 0 ? "partition scan failed" : "disk table full");
		return -1;
	}
	VdiskArray[_index] = disk;
	disk->__VDiskID = _index;
	disk->media_generation = 1;
	AuReleaseSpinlockIrqRestore(&vdisk_io_lock, daif);
	AuTextOut("[aurora]: vdisk registered name : %s, serial : %s \r\n",
			  disk->diskname,
			  disk->serialNumber);

	/* Existing filesystem probes address 512-byte sectors. */
	if (disk->blockSize && disk->blockSize != 512)
		return 0;
	aurora_fs_type type = AuProbeFileSystem(disk);
	AuTextOut("type : %d \r\n", type);

	switch (type) {
	case AURORA_FS_NTFS:
		AuTextOut("[aurora]: vdisk : %s, has NTFS file system \r\n", disk->diskname);
		break;
	case AURORA_FS_FAT32:
		AuTextOut("[aurora]: vdisk : %s, has FAT32 file system \r\n", disk->diskname);
		UARTDebugOut("[vdisk]: %s has FAT32 file system\r\n", disk->diskname);
		char mpt[2];
		if (!AuVFSReserveMountPointLetter(mpt)) {
			UARTDebugOut("[vdisk]: no free mount letter for %s\r\n",
						 disk->diskname);
			break;
		}

		/** make letter /a reserved for root '/' **/
		AuVFSNode* fatnode = (strcmp(mpt, "a") == 0)
								 ? FatInitialise(disk, "/")
								 : FatInitialise(disk, mpt);
		if (!fatnode)
			AuVFSReleaseMountPointLetter(mpt[0]);
		else
			AuVFSCommitMountPointLetter(mpt[0]);
		break;
	case AURORA_FS_FAT16:
		AuTextOut("[aurora]: vdisk : %s has FAT16 file system \r\n", disk->diskname);
		break;
	case AURORA_FS_EXT2:
		AuTextOut("[aurora]: vdisk : %s, has Ext2 file system \r\n", disk->diskname);
		if (!AuVFSReserveMountPointLetter(mpt)) {
			UARTDebugOut("[vdisk]: no free mount letter for %s\r\n",
						 disk->diskname);
			break;
		}
		if (!Ext2Initialise(disk, mpt))
			AuVFSReleaseMountPointLetter(mpt[0]);
		else
			AuVFSCommitMountPointLetter(mpt[0]);
		break;
#ifdef ARCH_ARM64
	case AURORA_FS_XFS: {
		AuTextOut("[aurora]: vdisk : %s, has XFS file system \r\n", disk->diskname);
		if (!AuVFSReserveMountPointLetter(mpt)) {
			UARTDebugOut("[vdisk]: no free mount letter for %s\r\n",
						 disk->diskname);
			break;
		}
		/* XfsInitialise already logs the specific mount-failed reason.
		 * Do not add a second line that looks like another failure. */
		/* The first volume (letter "a") is the RAM-resident initrd and
		 * becomes the root; later XFS volumes stay at their letters. */
		const char* xfs_mount = (mpt[0] == 'a') ? "/" : mpt;
		if (!XfsInitialise(disk, (char*)xfs_mount))
			AuVFSReleaseMountPointLetter(mpt[0]);
		else
			AuVFSCommitMountPointLetter(mpt[0]);
		break;
	}
#endif
	}
	disk->mounted = disk->fsys ? 1 : 0;
	return 0;
}

/**
 * @brief AuVDiskDestroy -- destroy's a vdisk
 * @param vdisk -- pointer to vdisk
 */
void AuVDiskDestroy(AuVDisk* vdisk) {
	uint8_t _index = 0;
	for (uint8_t i = 0; i < MAX_VDISK_DEVICES; i++) {
		AuVDisk* disk = VdiskArray[i];
		if (disk == vdisk) {
			_index = i;
			break;
		}
	}

	VdiskArray[_index] = NULL;
	kfree(vdisk);
}

/**
 * @brief AuGetVDiskInfo -- returns virtual disk information
 * to application
 * @param vdiskID -- id of vdisk
 * @param buffer -- Pointer to memory where to store
 * the information
 * @return 0 on success,-1 on failure
 */
int AuGetVDiskInfo(uint8_t vdiskID, void* buffer) {
	if (!buffer)
		return -1;
	AuVDisk* vdisk = VdiskArray[vdiskID];
	if (!vdisk)
		return -1;
	if (!vdisk->online)
		return -1;
	AuVDiskInfo* info = (AuVDiskInfo*)buffer;
	strcpy(info->diskname, vdisk->diskname);
	strcpy(info->serialNumber, vdisk->serialNumber);
	info->vDiskID = vdiskID;
	info->maxBlocks = vdisk->max_blocks;
	info->blocksSize = vdisk->blockSize;
	info->num_partition = vdisk->num_partition;
	return 0;
}

/**
 * @brief AuGetVDiskPartitionInfo -- get partition information from
 * desired virtual disk
 * @param vdiskID -- virtual disk identifier
 * @param partitionID -- partition number
 * @param buffer -- memory pointer where to store the information
 * @return 0 on success, -1 on failure
 */
int AuGetVDiskPartitionInfo(uint8_t vdiskID, uint8_t partition_ID, void* buffer) {
	/*
	 *FUTURE WORK:
	 * VDisk *disk = VdiskArray[vdiskID];
	 * AuVDiskPartitionInfo* pinfo = (AuVDiskPartitionInfo*)buffer;
	 * strcpy(pinfo->mountedName, disk->partitions[partition_ID].mountedName);
	 * pinfo->startingLBA = disk->partition[partition_ID].startingLBA;
	 */
	if (!buffer)
		return -1;
	AuVDisk* vdisk = VdiskArray[vdiskID];
	if (!vdisk)
		return -1;
	if (!vdisk->online)
		return -1;
	AuVDiskPartitionInfo* pinfo = (AuVDiskPartitionInfo*)buffer;
	pinfo->mountedName[0] = '\0';
	/* An explicit unmount keeps fsys alive but must not advertise the
	 * letter, otherwise the file manager would offer a dead path. */
	if (vdisk->mounted && vdisk->fsys)
		strcpy(pinfo->mountedName, vdisk->fsys->filename);
	//SeTextOut("FILE SYSTEM NAME -> %s \r\n", vdisk->fsys->filename);
	pinfo->partitionGUID.Data1 = vdisk->part_guid.Data1;
	pinfo->partitionGUID.Data2 = vdisk->part_guid.Data2;
	pinfo->partitionGUID.Data3 = vdisk->part_guid.Data3;
	for (int i = 0; i < 8; i++)
		pinfo->partitionGUID.Data4[i] = vdisk->part_guid.Data4[i];

	pinfo->uniqueGUID.Data1 = vdisk->part_unique_guid.Data1;
	pinfo->uniqueGUID.Data2 = vdisk->part_unique_guid.Data2;
	pinfo->uniqueGUID.Data3 = vdisk->part_unique_guid.Data3;
	for (int i = 0; i < 8; i++)
		pinfo->uniqueGUID.Data4[i] = vdisk->part_unique_guid.Data4[i];
	pinfo->startingLBA = vdisk->startingLBA;
	return 0;
}

/**
 * @brief AuGetVDisk -- get a vdisk from the
 * vdisk array
 * @param vdisk_idx -- virtual disk index
 * @return the vidisk structure respected to
 * the index
 */
AuVDisk* AuGetVDisk(int vdisk_idx) {
	return VdiskArray[vdisk_idx];
}
