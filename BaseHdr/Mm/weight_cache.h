/**
* @file weight_cache.h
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

#ifndef __WEIGHT_CACHE_H__
#define __WEIGHT_CACHE_H__

#include <aurora.h>
#include <stdint.h>

/*
 * Bounded LLM weight cache ("RAM window").
 *
 * A private pool of physical frames, carved out of the buddy allocator once at
 * boot and never handed back, that holds model weight chunks. Model storage is
 * addressed in fixed size chunks (chunk size == frame size); a chunk is loaded
 * on demand into a frame through the model's backend, and a replacement policy
 * (LRU, with pinning and "cold" hints) picks the frame to reuse when the pool
 * is full.
 *
 * Build profile:
 *   WEIGHT_CACHE_MB=0  (default) general purpose kernel. Every entry point
 *                      below is a stub that reports WCACHE_ERR_DISABLED.
 *   WEIGHT_CACHE_MB=N  LLM kernel: __XENEVA_LLM__ is defined and N MiB are
 *                      reserved for the cache at boot.
 *
 * Frame size defaults to 256 KiB (WEIGHT_CACHE_FRAME_KB in the Makefile).
 */

#ifdef __XENEVA_LLM__
#ifndef __XENEVA_WEIGHT_CACHE_MB__
#error "__XENEVA_LLM__ needs __XENEVA_WEIGHT_CACHE_MB__ (pass WEIGHT_CACHE_MB=N to make)"
#endif
#if (__XENEVA_WEIGHT_CACHE_MB__) <= 0
#error "__XENEVA_WEIGHT_CACHE_MB__ must be positive in an LLM build"
#endif
#ifndef __XENEVA_WEIGHT_CACHE_FRAME_KB__
#define __XENEVA_WEIGHT_CACHE_FRAME_KB__ 256
#endif
#if (__XENEVA_WEIGHT_CACHE_FRAME_KB__) < 4 || \
    ((__XENEVA_WEIGHT_CACHE_FRAME_KB__) & ((__XENEVA_WEIGHT_CACHE_FRAME_KB__) - 1)) != 0
#error "__XENEVA_WEIGHT_CACHE_FRAME_KB__ must be a power of two, at least 4"
#endif
#if ((__XENEVA_WEIGHT_CACHE_MB__) * 1024) < (__XENEVA_WEIGHT_CACHE_FRAME_KB__)
#error "weight cache is smaller than one frame"
#endif
#endif

/* how many models can be registered at once */
#define WCACHE_MAX_MODELS 8

/* at most this share of the frames may be pinned, so the unpinned rest can
 * still stream the non resident layers. A model mapped whole pins all of
 * its chunks: every point below 100 is RAM the cache holds but can't use */
#define WCACHE_PIN_LIMIT_PERCENT 90

/* PMM owner tag for the frames (negative ids are subsystem tags) */
#define PMM_OWNER_WEIGHT_CACHE (-1)

/* return codes (0 = success) */
#define WCACHE_OK              0
#define WCACHE_ERR_DISABLED   -1   /* general purpose kernel, or carve-out failed */
#define WCACHE_ERR_INVALID    -2   /* bad handle, range or argument */
#define WCACHE_ERR_BUSY       -3   /* every frame is pinned or held */
#define WCACHE_ERR_IO         -4   /* backend failed to fill the chunk */
#define WCACHE_ERR_NOMEM      -5
#define WCACHE_ERR_PIN_LIMIT  -6   /* pin would exceed WCACHE_PIN_LIMIT_PERCENT */
#define WCACHE_ERR_NO_SLOT    -7   /* WCACHE_MAX_MODELS models already registered */
#define WCACHE_ERR_AGAIN      -8   /* not resident yet: its load was started, retry */

/*
 * Model storage backend.
 *
 * read_chunk fills dst with len bytes of the model, starting at byte offset
 * (== chunk_index * frame size). len is the frame size, except for the last
 * chunk of a model whose size is not a multiple of it. It runs without any
 * cache lock held, in the context of the thread that missed, and may block.
 * Return WCACHE_OK, or a negative code (WCACHE_ERR_IO is reported for any
 * failure). The cache zeroes the frame past len itself.
 *
 * release (optional) is called once, after the model is unregistered.
 *
 * Frames are normal cacheable memory addressed through the kernel direct map;
 * a backend that fills them by DMA owns the cache maintenance for that.
 */
typedef struct _au_weight_cache_backend_ {
	int (*read_chunk)(void* ctx, uint64_t chunk_index, uint64_t offset,
		void* dst, uint32_t len);
	void (*release)(void* ctx);
	/*
	 * Asynchronous alternative to read_chunk (used instead of it when set):
	 * queue the fill of dst and return WCACHE_OK at once, then report the
	 * outcome from any thread with AuWeightCacheLoadDone(token, status).
	 * A non-OK return means nothing was queued and the load fails. The
	 * frame stays reserved until the token is completed, so a backend must
	 * complete every token it accepted.
	 */
	int (*submit_chunk)(void* ctx, uint64_t chunk_index, uint64_t offset,
		void* dst, uint32_t len, uint64_t token);
} AuWeightCacheBackend;

typedef struct _au_weight_cache_stats_ {
	uint64_t capacity_bytes;   /* bytes reserved at boot: the most the cache holds */
	uint64_t frame_size;
	uint32_t total_frames;
	uint32_t free_frames;      /* never used, or returned by unregister/error */
	uint32_t lru_frames;       /* resident and evictable */
	uint32_t pinned_frames;
	uint32_t held_frames;      /* acquired by a caller right now (incl. loading) */
	uint32_t pin_limit;
	uint32_t models;
	uint64_t hits;
	uint64_t misses;
	uint64_t installs;
	uint64_t evictions;
	uint64_t load_errors;
	uint64_t load_waits;       /* hit a chunk another thread was still loading */
	uint64_t no_frame;         /* miss with nothing evictable (WCACHE_ERR_BUSY) */
	uint64_t prefetches;
	uint64_t cold_hints;
	uint64_t bytes_loaded;
	uint64_t async_loads;      /* fills handed to an asynchronous backend */
	uint64_t parks;            /* times a waiter blocked instead of spinning */
	uint64_t backed_bytes;     /* RAM held right now (capacity_bytes minus what was given back) */
	uint32_t backed_frames;
	uint64_t shrunk_groups;    /* 2 MiB groups given back to the system */
	uint64_t grown_groups;     /* ... and taken back by a miss */
} AuWeightCacheStats;

/**
 * @brief AuWeightCacheInitialize -- reserve the cache frames from the PMM.
 * Call once, after the heap is up. No-op in a general purpose kernel.
 */
extern void AuWeightCacheInitialize(void);

/** @brief true when the kernel is an LLM build and the cache is online */
AU_EXTERN AU_EXPORT bool AuWeightCacheEnabled(void);

/**
 * @brief AuWeightCacheRegisterModel -- make a model addressable by the cache
 * @param backend -- storage callbacks (copied)
 * @param ctx -- passed back to the callbacks
 * @param size_bytes -- model size
 * @return positive model handle, or a negative WCACHE_ERR_*
 */
AU_EXTERN AU_EXPORT int AuWeightCacheRegisterModel(const AuWeightCacheBackend* backend,
	void* ctx, uint64_t size_bytes);

/**
 * @brief AuWeightCacheUnregisterModel -- drop every frame of a model, pins
 * included. Fails with WCACHE_ERR_BUSY while any of its chunks is held.
 */
AU_EXTERN AU_EXPORT int AuWeightCacheUnregisterModel(int model);

/**
 * @brief AuWeightCacheAcquire -- get a chunk, loading it on a miss.
 * The frame stays resident until the matching AuWeightCacheRelease.
 * @param valid_bytes -- optional, receives the number of model bytes in it
 * @param err -- optional, receives the WCACHE_ERR_* code on failure
 * @return kernel virtual address of the chunk, or NULL
 */
AU_EXTERN AU_EXPORT void* AuWeightCacheAcquire(int model, uint64_t chunk_index,
	uint32_t* valid_bytes, int* err);

/**
 * @brief AuWeightCacheLoadDone -- complete a fill started by a backend's
 * submit_chunk. Callable from any thread; wakes the threads waiting on it.
 * @param token -- the token submit_chunk was given
 * @param status -- WCACHE_OK, or a negative code (the load fails)
 */
AU_EXTERN AU_EXPORT void AuWeightCacheLoadDone(uint64_t token, int status);

/** @brief AuWeightCacheRelease -- drop one reference taken by Acquire */
AU_EXTERN AU_EXPORT int AuWeightCacheRelease(int model, uint64_t chunk_index);

/**
 * @brief AuWeightCachePin -- load and pin every chunk overlapping
 * [offset, offset + length). Pins nest. All or nothing: on failure the
 * chunks this call pinned are unpinned again.
 */
AU_EXTERN AU_EXPORT int AuWeightCachePin(int model, uint64_t offset, uint64_t length);

/** @brief AuWeightCacheUnpin -- undo one AuWeightCachePin of the range */
AU_EXTERN AU_EXPORT int AuWeightCacheUnpin(int model, uint64_t offset, uint64_t length);

/**
 * @brief AuWeightCachePrefetch -- "I will need this range": start loading
 * what is missing and make resident chunks most recently used. With an
 * asynchronous backend (the weight loader) it returns without waiting;
 * with a synchronous one the loads happen in the caller. Stops early, with
 * WCACHE_ERR_BUSY, once nothing more can be evicted.
 */
AU_EXTERN AU_EXPORT int AuWeightCachePrefetch(int model, uint64_t offset, uint64_t length);

/**
 * @brief AuWeightCacheHintCold -- "done with this range": move its resident,
 * evictable chunks to the eviction end of the LRU list.
 */
AU_EXTERN AU_EXPORT int AuWeightCacheHintCold(int model, uint64_t offset, uint64_t length);

/** @brief AuWeightCacheDropModel -- give back every frame of a model that
 * nothing pins, maps or reads (the model stays registered); returns the
 * number of frames freed, or a WCACHE_ERR_* */
AU_EXTERN AU_EXPORT int AuWeightCacheDropModel(int model);

/**
 * @brief AuWeightCacheTryAcquire -- non-blocking Acquire. A resident chunk
 * is returned with one reference taken. Otherwise no reference is held:
 * the chunk's load is started (or already running) and *err is
 * WCACHE_ERR_AGAIN. For callers that must never wait while holding a
 * reference -- a thread killed in a syscall is never resumed, so a
 * reference held across a wait would leak with it. Never sleeps (a
 * synchronous backend fills inline, so the retry succeeds).
 */
AU_EXTERN AU_EXPORT void* AuWeightCacheTryAcquire(int model, uint64_t chunk_index,
	uint32_t* valid_bytes, int* err);

/**
 * @brief AuWeightCacheTryPin -- pin one chunk if it is resident (pins
 * nest); otherwise start its load and return WCACHE_ERR_AGAIN. Never
 * sleeps and takes no reference. Undo with AuWeightCacheUnpin.
 */
AU_EXTERN AU_EXPORT int AuWeightCacheTryPin(int model, uint64_t chunk_index);

/** @brief AuWeightCacheChunkPhys -- physical address of a resident chunk's
 * frame (physically contiguous, AuWeightCacheFrameSize bytes), 0 if not
 * resident. Stable only while the caller holds a pin or reference */
AU_EXTERN AU_EXPORT uint64_t AuWeightCacheChunkPhys(int model, uint64_t chunk_index);

#define WCACHE_CHUNK_ABSENT    0
#define WCACHE_CHUNK_LOADING   1
#define WCACHE_CHUNK_RESIDENT  2
/** @brief AuWeightCacheChunkState -- WCACHE_CHUNK_* (no side effects), or a
 * negative WCACHE_ERR_* for a bad handle/chunk */
AU_EXTERN AU_EXPORT int AuWeightCacheChunkState(int model, uint64_t chunk_index);

/** @brief AuWeightCacheIsResident -- true if the chunk is loaded (no side effects) */
AU_EXTERN AU_EXPORT bool AuWeightCacheIsResident(int model, uint64_t chunk_index);

/** @brief AuWeightCacheFrameSize -- chunk/frame size in bytes, 0 if disabled */
AU_EXTERN AU_EXPORT uint64_t AuWeightCacheFrameSize(void);

/** @brief AuWeightCacheGetStats -- snapshot of the counters (zeroed if disabled) */
AU_EXTERN AU_EXPORT void AuWeightCacheGetStats(AuWeightCacheStats* stats);

/** @brief AuWeightCacheDumpStats -- print the counters to the console */
extern void AuWeightCacheDumpStats(void);

#endif
