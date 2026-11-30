/**
* @file weight_store.h
*
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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

#ifndef __WEIGHT_STORE_H__
#define __WEIGHT_STORE_H__

/*
 * Weight store: a model written raw onto a block device (normally an NVMe
 * namespace) in the format of BaseHdr/Mm/weight_store_fmt.h, built on the
 * host by Tools/wstore/mkwstore. At boot an LLM kernel scans every vdisk
 * for one, validates its header and chunk table, and registers it with the
 * weight cache; its chunks then load through the loader stage
 * (Mm/weight_loader.c).
 */

#include <aurora.h>
#include <stdint.h>
#include <Fs/vdisk.h>

#define WSTORE_MAX 4

typedef struct _au_weight_store_info_ {
	int model;              /* weight cache handle */
	char name[64];
	char disk[40];
	uint64_t model_size;
	uint64_t chunk_count;
	uint64_t stored_bytes;
	uint64_t lz4_chunks;
	uint32_t flags;         /* XWS_FLAG_* */
	uint32_t fake_seed;
} AuWeightStoreInfo;

/**
 * @brief AuWeightStoreInitialize -- LLM kernels: start the loader, open
 * every weight store found on the vdisks, and run the end-to-end self test
 * on the first one. Call after the scheduler is initialised and the disk
 * drivers are loaded. No-op in a general purpose kernel.
 */
extern void AuWeightStoreInitialize(void);

/**
 * @brief AuWeightStoreProcessExit -- release the cache references and pin
 * leases a process still holds through /dev/wstoreN (its threads may have
 * been killed inside a syscall). Called from AuProcessExit; cheap when the
 * process never used the interface. No-op in a general purpose kernel.
 */
extern void AuWeightStoreProcessExit(int pid, uint64_t* root);

/**
 * @brief AuWeightStoreMmap -- Linux programs (Hal/linux_abi.c): mmap of a
 * /dev/wstoreN file. Maps [off, off + len) of the model read only, zero
 * copy, into the calling process (2 MiB blocks where the cache frames
 * allow), the same leases WSTORE_IOC_MAP takes, released on munmap or exit.
 * @return 0 with *va set, a WSTORE_E* error, or 1 when node is no store
 */
extern int AuWeightStoreMmap(void* node, uint64_t off, uint64_t len, uint64_t* va);

/**
 * @brief AuWeightStoreMunmap -- undo AuWeightStoreMmap for the range
 * @return 0 when [va, va + len) was a store mapping, 1 otherwise
 */
extern int AuWeightStoreMunmap(uint64_t va, uint64_t len);

/** @brief AuWeightStoreCount -- number of open stores */
extern int AuWeightStoreCount(void);

/** @brief AuWeightStoreGetInfo -- describe store `index` (0 based) */
extern int AuWeightStoreGetInfo(int index, AuWeightStoreInfo* out);

#endif
