/**
* @file vdisk.h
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

/*
 * Here, Aurora kernel, the virtual disk service registers
 * each disk drives present in the system , for example
 * a system might have two AHCI/SATA drives in two port connected
 * and one NVMe drive, so there will be total three Virtaul Disk
 * registered to each connected physical disk, and each 
 * physical disk will have number of partitions, and the maximum
 * available partition should be 128 because GPT only supports
 * 16 partitions
 */

#ifndef __VDISK_H__
#define __VDISK_H__

#include <stdint.h>
#include <aurora.h>
#include <Fs/vfs.h>
#include <Fs/_FsGUIDs.h>


#define MAX_VDISK_DEVICES 26
#define MAX_PARTITION_PER_DISK 128

struct _VDISK_;

typedef int(*vdisk_read) (struct _VDISK_ *disk, uint64_t lba, uint32_t count ,uint64_t* buffer);
typedef int(*vdisk_write) (struct _VDISK_ *disk, uint64_t lba, uint32_t count, uint64_t *buffer);
/* driver-level write-cache flush (VIRTIO_BLK_T_FLUSH / ATA_CMD_CACHE_FLUSH
 * type thing), left NULL by drivers that dont implement one yet. added at
 * the end of AuVDisk so existing field offsets dont move, but every
 * AuVDiskRegister() caller still has to get its struct from
 * AuCreateVDisk() (kernel-side alloc+memset, so this field comes back
 * NULL) instead of kmalloc'ing or declaring its own AuVDisk. otherwise a
 * driver built against an older copy of this header leaves Flush
 * uninitialized and AuVDiskFlushAll() jumps to garbage on shutdown --axiss */
typedef int(*vdisk_flush) (struct _VDISK_ *disk);
/* Optional asynchronous reads, for drivers with a polled queue (NVMe), used
 * by the LLM weight loader to overlap device reads with decompression.
 * Added at the end of AuVDisk for the same reason as Flush; NULL means the
 * driver only does synchronous Read.
 *
 * SubmitRead queues a read of `count` blocks at `lba` into `buffer` (a
 * direct-mapped kernel buffer, as for Read) and returns 0 with *tag set,
 * VDISK_IO_BUSY when no queue slot is free (poll something and retry), or
 * another negative value on error. PollIO reaps completions and returns
 * 1 once the request finished OK, 0 while it is in flight, negative if it
 * failed; after a non-zero result the tag is free again. */
#define VDISK_IO_BUSY  (-2)
typedef int(*vdisk_submit_read) (struct _VDISK_ *disk, uint64_t lba, uint32_t count,
	uint64_t* buffer, uint32_t* tag);
typedef int(*vdisk_poll_io) (struct _VDISK_ *disk, uint32_t tag);

/* will needed in future */
typedef struct _au_partition_data_ {
	uint64_t startingLBA;
	uint64_t lastLBA;
	uint64_t maxBlocks;
	GUID part_guid;
	GUID part_unique_guid;
}AuPartitionData;


//#pragma pack(push,1)
/*  vdisk structures */
typedef struct _VDISK_ {
	char diskname[40];
	char serialNumber[20];
	char diskPath[32];
	void* data;
	uint64_t max_blocks;
	uint64_t blockSize;
	uint8_t __VDiskID;

	//----------------------//
	// partition specific   //
	//----------------------//
	// Actually it should   //
	// look like :         //
	// AuPartition part[MAX_PARTITION_PER_DISK] //
	uint8_t num_partition;
	uint64_t startingLBA;
	uint64_t currentLBA;

	/* for now only 1 partition 
	 * is supported 
	 */
	GUID part_guid;
	GUID part_unique_guid;
	/* mounted file system of
	 * the part 
	 */
	AuVFSNode* fsys;
	
	//----------------------//
	//   disk specific      //
	//=======================//
	vdisk_read Read;
	vdisk_write Write;
	vdisk_flush Flush;
	/* more device specific functions
	 * needs to be added like eject
	 */
	/* A retired disk stays offline while references to old handles exist. */
	uint8_t online;
	/* Set while the file system node is attached to the VFS.  An explicit
	 * unmount clears it but keeps the reserved mount letter. */
	uint8_t mounted;
	/* optional asynchronous reads, see vdisk_submit_read above */
	vdisk_submit_read SubmitRead;
	vdisk_poll_io PollIO;
	uint64_t last_lba; /* inclusive endpoint of the selected GPT partition */
	uint64_t media_generation;
	uint32_t io_users;
	uint8_t draining;
}AuVDisk;
//#pragma pack(pop)

typedef struct _vdisk_info_ {
	char diskname[40];
	char serialNumber[20];
	uint8_t vDiskID;
	int num_partition;
	uint64_t maxBlocks;
	uint64_t blocksSize;
}AuVDiskInfo;

typedef struct _vdisk_partition_info_ {
	char mountedName[32];
	GUID partitionGUID;
	GUID uniqueGUID;
	uint64_t startingLBA;
}AuVDiskPartitionInfo;




/**
 * @brief AuVDiskInitialise -- initialise the vdisk
 */
extern void AuVDiskInitialise();

/**
 * @brief AuVDiskGetIndex -- returns a vdisk index
 */
AU_EXTERN AU_EXPORT uint8_t AuVDiskGetIndex();


/**
* @brief AuVDiskRegister -- adds a vdisk service to the list
* @param disk -- disk to add
*/
AU_EXTERN AU_EXPORT int AuVDiskRegister(AuVDisk* disk);

/**
 * @brief AuCreateVDisk -- creates a vdisk and
 * return to the caller
 * @return return the newly created empty vdisk
 * structure
 */
AU_EXTERN AU_EXPORT AuVDisk *AuCreateVDisk();


/**
 * @brief AuVDiskRead -- reads a disk block from registered disk
 * @param disk -- Pointer to vdsik structure
 * @param lba -- Linear block address to read
 * @param count -- number of blocks to read
 * @param buffer -- Buffer, where to store the data
 * @return return the amount of data being read in bytes
 */
AU_EXTERN AU_EXPORT size_t AuVDiskRead(AuVDisk *disk, uint64_t lba, uint32_t count, uint64_t* buffer);

/* Admission for transport callbacks and compound filesystem operations. */
int AuVDiskCanIO(AuVDisk* disk);
int AuVDiskPin(AuVDisk* disk, uint64_t generation);
void AuVDiskUnpin(AuVDisk* disk);
uint64_t AuVDiskVolumeBlocks(const AuVDisk* disk);
/* Permanently detach removed media and recycle its registry/mount slots.
 * Existing filesystem handles retain their offline disk, never a new one. */
AU_EXTERN AU_EXPORT void AuVDiskRetire(AuVDisk* disk);

/**
* @brief AuVDiskWrite -- reads a disk block from registered disk
* @param disk -- Pointer to vdsik structure
* @param lba -- Linear block address to read
* @param count -- number of blocks to read
* @param buffer -- Buffer, where to store the data
* @return the amount of data being written in bytes
*/
AU_EXTERN AU_EXPORT size_t AuVDiskWrite(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer);

/**
* @brief AuVDiskFlush -- flushes a single registered disk's write
* cache, if its driver provides one (no-op otherwise)
* @param disk -- Pointer to vdisk structure
* @return 0 on success/no-op, driver-defined non-zero on failure
*/
AU_EXTERN AU_EXPORT int AuVDiskFlush(AuVDisk* disk);

/**
* @brief AuVDiskFlushAll -- flushes every registered disk's write
* cache; meant to be called before power-down/reset so no dirty
* device-side cache is lost
*/
AU_EXTERN AU_EXPORT void AuVDiskFlushAll();

/**
* @brief AuVDiskMount -- attach a registered disk's file system at the
* mount point reserved when the volume was first discovered
* @param name -- one-letter mount point, with or without a leading '/'
* @return 0 on success, -1 if no registered volume uses that letter or the
* disk is offline
*/
AU_EXTERN AU_EXPORT int AuVDiskMount(const char* name);

/**
* @brief AuVDiskUnmount -- flush a mounted disk and detach its file system
* from the VFS.  The reserved letter and the file-system node stay alive so
* AuVDiskMount() can attach the same volume again.
* @param name -- one-letter mount point, with or without a leading '/'
* @return 0 on success, -1 if the volume is not mounted or is the root
*/
AU_EXTERN AU_EXPORT int AuVDiskUnmount(const char* name);


/**
 * @brief AuVDiskDestroy -- destroy's a vdisk
 * @param vdisk -- pointer to vdisk
 */
AU_EXTERN AU_EXPORT void AuVDiskDestroy(AuVDisk *vdisk);

/**
 * @brief AuGetVDiskInfo -- returns virtual disk information
 * to application
 * @param vdiskID -- id of vdisk
 * @param buffer -- Pointer to memory where to store
 * the information
 * @return 0 on success,-1 on failure
 */
extern int AuGetVDiskInfo(uint8_t vdiskID, void* buffer);

/**
 * @brief AuGetVDiskPartitionInfo -- get partition information from
 * desired virtual disk
 * @param vdiskID -- virtual disk identifier
 * @param partitionID -- partition number
 * @param buffer -- memory pointer where to store the information
 * @return 0 on success, -1 on failure
 */
extern int AuGetVDiskPartitionInfo(uint8_t vdiskID, uint8_t partition_ID, void* buffer);

/**
 * @brief AuVDiskCreateStorageFile -- creates a storage
 * directory in device file system
 * @param output -- Pointer to memory where to store
 * composite string value
 */
AU_EXTERN AU_EXPORT int AuVDiskCreateStorageFile(char* output);

/**
 * @brief AuGetVDisk -- get a vdisk from the
 * vdisk array
 * @param vdisk_idx -- virtual disk index
 * @return the vidisk structure respected to
 * the index
 */
AU_EXTERN AU_EXPORT AuVDisk* AuGetVDisk(int vdisk_idx);
#endif