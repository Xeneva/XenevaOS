/**
* @file wstore_ioctl.h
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

#ifndef __WSTORE_IOCTL_H__
#define __WSTORE_IOCTL_H__

/*
 * User space interface to the LLM weight path: one device per weight
 * store, /dev/wstore0 .. /dev/wstore3, driven with ioctl() only.
 *
 *   int fd = _KeOpenFile("/dev/wstore0", FILE_OPEN_READ_ONLY);
 *   WStoreReadReq r = { offset, length, (uint64_t)buffer, 0 };
 *   int rc = _KeFileIoControl(fd, WSTORE_IOC_READ, &r);   // r.done = bytes
 *
 * The store holds the model file byte for byte (mkwstore -i model.gguf),
 * so offsets are file offsets: user space parses GGUF itself and reads the
 * byte ranges it needs. Reads come out of the kernel's bounded weight
 * cache, loading missing chunks from NVMe through the loader thread.
 *
 * Every call is bounded (WSTORE_READ_MAX bytes, WSTORE_RANGE_MAX_CHUNKS
 * chunks), never holds a cache reference while it waits, and copies with
 * fault-safe stores: a bad buffer returns WSTORE_EFAULT. Pins are leases
 * owned by the calling process and are dropped when it exits.
 *
 * Fixed width types only: included by the kernel and by applications.
 */

#include <stdint.h>

#define WSTORE_DEVICE_PREFIX     "/dev/wstore"

#define WSTORE_IOC_INFO          0x5701   /* WStoreInfo*      out */
#define WSTORE_IOC_READ          0x5702   /* WStoreReadReq*   in/out */
#define WSTORE_IOC_PREFETCH      0x5703   /* WStoreRange*     in: start loading */
#define WSTORE_IOC_COLD          0x5704   /* WStoreRange*     in: evict these first */
#define WSTORE_IOC_PIN           0x5705   /* WStoreRange*     in: keep resident */
#define WSTORE_IOC_UNPIN         0x5706   /* WStoreRange*     in: exactly a pinned range */
#define WSTORE_IOC_STATS         0x5707   /* WStoreStats*     out */
#define WSTORE_IOC_MAP           0x5708   /* WStoreRange*     in: zero copy, see below */
#define WSTORE_IOC_UNMAP         0x5709   /* WStoreRange*     in: exactly a mapped range */
#define WSTORE_IOC_DROP          0x570A   /* none: free every resident chunk of this store
                                             that nothing maps, pins or reads; returns the
                                             count (a model moved to another device) */

/*
 * Zero copy: MAP pins the chunks covering the range and maps their cache
 * frames read only (never executable) into the caller at
 *     info.map_base + offset
 * so byte X of the model is at map_base + X while mapped. UNMAP takes the
 * mapping away before the chunks are unpinned. Each MAP is a lease like a
 * PIN: released at exit if the process does not. Mapped chunks count
 * against the cache's pin limit. Writing to the mapping faults.
 */
#define WSTORE_MAP_MAX_CHUNKS    256          /* chunks per MAP call */

#define WSTORE_READ_MAX          (1u << 20)   /* bytes per READ call */
#define WSTORE_RANGE_MAX_CHUNKS  1024         /* chunks per PREFETCH/COLD/PIN call */

/* return values (0 = success) */
#define WSTORE_EINVAL    -1
#define WSTORE_EFAULT    -2   /* bad user pointer */
#define WSTORE_EBUSY     -3   /* every frame pinned or held, or no request slot */
#define WSTORE_EIO       -4   /* a chunk failed to load */
#define WSTORE_ENOSPC    -5   /* pin lease table full */
#define WSTORE_EPINLIMIT -6   /* the cache's pin limit is reached */
#define WSTORE_ETIMEDOUT -7
#define WSTORE_ENOENT    -8   /* UNPIN/UNMAP: no such lease */
#define WSTORE_ENOMEM    -9   /* no memory for page tables */

typedef struct _wstore_info_ {
	uint64_t model_size;       /* bytes in the store (the model file) */
	uint64_t chunk_size;       /* cache frame size */
	uint64_t chunk_count;
	uint64_t stored_bytes;     /* on the device, after compression */
	uint64_t cache_bytes;      /* weight cache capacity, shared by all stores */
	uint32_t cache_frames;
	uint32_t pin_limit_frames;
	uint32_t flags;            /* XWS_FLAG_* (weight_store_fmt.h) */
	uint32_t fake_seed;
	char name[64];
	char disk[40];
	uint64_t map_base;         /* MAP: byte X of the model appears at map_base + X */
} WStoreInfo;

typedef struct _wstore_read_req_ {
	uint64_t offset;
	uint64_t length;           /* <= WSTORE_READ_MAX */
	uint64_t buffer;           /* user address */
	uint64_t done;             /* out: bytes copied */
} WStoreReadReq;

typedef struct _wstore_range_ {
	uint64_t offset;
	uint64_t length;
} WStoreRange;

typedef struct _wstore_stats_ {
	/* weight cache (all stores) */
	uint64_t hits, misses, installs, evictions, prefetches, cold_hints;
	uint64_t load_waits, load_errors, bytes_loaded;
	uint32_t free_frames, lru_frames, pinned_frames, held_frames;
	/* loader thread */
	uint64_t jobs, lz4_chunks, raw_chunks, bytes_read, io_wait_us, decode_us;
	int32_t loader_cpu;
	uint32_t reserved;
	/* this interface */
	uint64_t user_reads, user_bytes, user_waits, leases_reclaimed;
	/* MAP: 2 MiB blocks made, bytes mapped as blocks / as 4 KiB pages */
	uint64_t map_blocks, map_bytes_block, map_bytes_page;
} WStoreStats;

#endif
