/**
* @file weight_loader.h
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

#ifndef __WEIGHT_LOADER_H__
#define __WEIGHT_LOADER_H__

/*
 * Loader stage of the LLM weight path (design doc section 3.4, figure 2):
 *
 *   storage (compressed chunks) -> loader thread -> weight cache frames
 *
 * One kernel thread, bound to an isolated core when the system has one
 * (--isolate-cpus), takes jobs from a ring the cache's asynchronous
 * backend fills, reads the stored chunk, decompresses it into the frame,
 * verifies its checksum and completes the frame (AuWeightCacheLoadDone).
 *
 * With a disk that supports asynchronous reads (vdisk SubmitRead/PollIO,
 * i.e. NVMe) two staging buffers overlap the device read of the next chunk
 * with the decompression of the current one. Raw (uncompressed) chunks are
 * read by DMA straight into their frame. Disks with only synchronous Read
 * work too, without the overlap.
 */

#include <aurora.h>
#include <stdint.h>
#include <Fs/vdisk.h>

typedef struct _au_weight_load_job_ {
	AuVDisk* disk;
	uint64_t lba;           /* first block of the stored chunk */
	uint32_t blocks;        /* blocks covering stored_size */
	uint32_t stored_size;
	uint32_t raw_size;
	uint32_t codec;         /* XWS_CODEC_* */
	uint64_t checksum;      /* xws_checksum of the raw bytes */
	void* dst;              /* the frame */
	uint64_t token;         /* for AuWeightCacheLoadDone */
} AuWeightLoadJob;

typedef struct _au_weight_loader_stats_ {
	uint64_t jobs;
	uint64_t lz4_chunks;
	uint64_t raw_chunks;
	uint64_t bytes_read;       /* from the device */
	uint64_t bytes_out;        /* into frames */
	uint64_t io_errors;
	uint64_t decode_errors;
	uint64_t checksum_errors;
	uint64_t overlapped;       /* jobs whose read ran during the previous decode */
	uint64_t io_wait_us;       /* waiting for the device */
	uint64_t decode_us;        /* decompressing + verifying */
	uint64_t parks;
	int32_t cpu;               /* core the loader is bound to, -1 = any */
	uint32_t ring_depth;
} AuWeightLoaderStats;

/** @brief AuWeightLoaderStart -- create the loader thread (after the scheduler) */
extern int AuWeightLoaderStart(void);

/**
 * @brief AuWeightLoaderSubmit -- queue one job
 * @return WCACHE_OK, or a WCACHE_ERR_* code (the job was not queued)
 */
extern int AuWeightLoaderSubmit(const AuWeightLoadJob* job);

extern void AuWeightLoaderGetStats(AuWeightLoaderStats* stats);

#endif
