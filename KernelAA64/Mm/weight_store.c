/**
* @file weight_store.c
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

/*
 * Weight store discovery and the cache backend, see BaseHdr/Mm/weight_store.h.
 *
 * Also the end-to-end test that runs at boot when the store holds a fake
 * model (mkwstore --fake): every chunk is pulled through
 * NVMe -> loader (LZ4) -> weight cache and compared byte for byte with the
 * generator's output, in three patterns an inference loop produces:
 *   1. streaming with a prefetch window and "done with it" cold hints;
 *   2. demand paging only, with the first and last chunks pinned
 *      (embeddings / LM head);
 *   3. two threads streaming the same model at once (shared misses).
 */

#include <Mm/weight_store.h>
#include <Mm/weight_store_fmt.h>
#include <Mm/weight_loader.h>
#include <Mm/weight_cache.h>
#include <Mm/wstore_ioctl.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Mm/kmalloc.h>
#include <Sync/bkl.h>
#include <Hal/sched.h>
#include <Fs/Dev/devfs.h>
#include <Cred/group.h>
#include <process.h>
#include <fixup.h>
#include <aucon.h>
#include <Drivers/uart.h>
#include <string.h>
#include <stdio.h>
#include <_null.h>
#include <Hal/lowlevel.h>

#ifdef __XENEVA_LLM__

typedef struct WStore {
	AuVDisk* disk;
	uint64_t block;          /* device block size */
	XwsHeader hdr;
	XwsChunkEntry* table;
	uint64_t lz4_chunks;
	int model;
} WStore;

static WStore stores[WSTORE_MAX];
static int store_count;

/* ---- cache backend ---- */

static int ws_submit(void* ctx, uint64_t chunk, uint64_t offset, void* dst, uint32_t len, uint64_t token) {
	WStore* s = (WStore*)ctx;
	(void)offset;
	if (chunk >= s->hdr.chunk_count)
		return WCACHE_ERR_INVALID;
	const XwsChunkEntry* e = &s->table[chunk];
	if (e->raw_size != len)
		return WCACHE_ERR_IO;
	AuWeightLoadJob j;
	j.disk = s->disk;
	j.lba = s->disk->startingLBA + e->offset / s->block;
	j.blocks = (uint32_t)((e->stored_size + s->block - 1) / s->block);
	j.stored_size = e->stored_size;
	j.raw_size = e->raw_size;
	j.codec = e->codec;
	j.checksum = e->checksum;
	j.dst = dst;
	j.token = token;
	return AuWeightLoaderSubmit(&j);
}

/* ---- discovery ---- */

/* read [off, off + len) of a disk into fresh contiguous pages */
static uint8_t* ws_read(AuVDisk* d, uint64_t block, uint64_t off, uint64_t len, uint64_t* phys_out, uint32_t* pages_out) {
	uint64_t lba = off / block;
	uint64_t span = off - lba * block + len;
	uint64_t blocks = (span + block - 1) / block;
	uint32_t pages = (uint32_t)((blocks * block + 4095) / 4096);
	uint64_t phys = AuPmmngrAllocPages(pages, 1, 0, AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return NULL;
	uint8_t* buf = (uint8_t*)P2V(phys);
	/* drivers take absolute LBAs; a store may live in a partition */
	if (d->Read(d, d->startingLBA + lba, (uint32_t)blocks, (uint64_t*)buf) <= 0) {
		AuPmmngrReleasePages(phys);
		return NULL;
	}
	*phys_out = phys;
	*pages_out = pages;
	return buf + (off - lba * block);
}

static bool ws_valid_table(const XwsHeader* h, const XwsChunkEntry* t) {
	for (uint64_t c = 0; c < h->chunk_count; c++) {
		const XwsChunkEntry* e = &t[c];
		uint64_t left = h->model_size - c * h->chunk_size;
		uint64_t raw = left < h->chunk_size ? left : h->chunk_size;
		if (e->raw_size != raw || !e->stored_size || e->stored_size > h->chunk_size ||
			e->offset % XWS_ALIGN || e->offset < h->data_offset ||
			e->offset + e->stored_size > h->store_size)
			return false;
		if (e->codec == XWS_CODEC_RAW ? e->stored_size != e->raw_size : e->codec != XWS_CODEC_LZ4)
			return false;
	}
	return true;
}

static void ws_probe_disk(AuVDisk* d) {
	uint64_t block = d->blockSize ? d->blockSize : 512;
	uint64_t phys;
	uint32_t pages;
	const XwsHeader* raw = (const XwsHeader*)ws_read(d, block, 0, XWS_HEADER_SIZE, &phys, &pages);
	if (!raw)
		return;
	XwsHeader h = *raw;
	AuPmmngrReleasePages(phys);
	if (memcmp(h.magic, XWS_MAGIC, XWS_MAGIC_LEN))
		return;   /* not a weight store: the common case */

	const char* why = NULL;
	uint64_t disk_bytes = d->max_blocks * block;
	if (h.version != XWS_VERSION || h.header_bytes != sizeof(XwsHeader) || h.entry_bytes != sizeof(XwsChunkEntry))
		why = "unsupported version";
	else if (xws_header_checksum(&h) != h.header_checksum)
		why = "header checksum mismatch";
	else if (h.chunk_size != AuWeightCacheFrameSize())
		why = "chunk size differs from the cache frame size (mkwstore -c / WEIGHT_CACHE_FRAME_KB)";
	else if (!h.model_size || h.chunk_count != (h.model_size + h.chunk_size - 1) / h.chunk_size ||
		h.table_offset % XWS_ALIGN || h.store_size > disk_bytes ||
		h.table_offset + h.chunk_count * sizeof(XwsChunkEntry) > h.data_offset)
		why = "inconsistent header";
	h.name[sizeof(h.name) - 1] = 0;
	if (why) {
		UARTDebugOut("[wstore]: %s: store \"%s\" rejected: %s\r\n", d->diskname, h.name, why);
		return;
	}
	if (store_count == WSTORE_MAX) {
		UARTDebugOut("[wstore]: %s: too many stores, ignored\r\n", d->diskname);
		return;
	}

	uint64_t table_bytes = h.chunk_count * sizeof(XwsChunkEntry);
	const XwsChunkEntry* t = (const XwsChunkEntry*)ws_read(d, block, h.table_offset, table_bytes, &phys, &pages);
	XwsChunkEntry* table = (XwsChunkEntry*)kmalloc((unsigned int)table_bytes);
	if (!t || !table) {
		UARTDebugOut("[wstore]: %s: cannot read the chunk table\r\n", d->diskname);
		if (t)
			AuPmmngrReleasePages(phys);
		if (table)
			kfree(table);
		return;
	}
	memcpy(table, t, table_bytes);
	AuPmmngrReleasePages(phys);
	if (xws_checksum(table, table_bytes) != h.table_checksum || !ws_valid_table(&h, table)) {
		UARTDebugOut("[wstore]: %s: store \"%s\" rejected: bad chunk table\r\n", d->diskname, h.name);
		kfree(table);
		return;
	}

	WStore* s = &stores[store_count];
	memset(s, 0, sizeof(*s));
	s->disk = d;
	s->block = block;
	s->hdr = h;
	s->table = table;
	for (uint64_t c = 0; c < h.chunk_count; c++)
		if (table[c].codec == XWS_CODEC_LZ4)
			s->lz4_chunks++;
	AuWeightCacheBackend ops = { NULL, NULL, ws_submit };
	s->model = AuWeightCacheRegisterModel(&ops, s, h.model_size);
	if (s->model <= 0) {
		UARTDebugOut("[wstore]: %s: cache refused the model (%d)\r\n", d->diskname, (uint64_t)(int64_t)s->model);
		kfree(table);
		return;
	}
	store_count++;
	UARTDebugOut("[wstore]: %s: \"%s\" %d MiB in %d chunks (%d lz4), %d MiB stored, model %d\r\n",
		d->diskname, h.name, h.model_size >> 20, h.chunk_count, s->lz4_chunks,
		h.stored_bytes >> 20, (uint64_t)s->model);
	UARTDebugOut("[wstore]: %s: async reads %s\r\n", d->diskname,
		(d->SubmitRead && d->PollIO) ? "yes (read/decompress overlap)" : "no (synchronous)");
}

int AuWeightStoreCount(void) { return store_count; }

int AuWeightStoreGetInfo(int index, AuWeightStoreInfo* out) {
	if (index < 0 || index >= store_count || !out)
		return -1;
	WStore* s = &stores[index];
	memset(out, 0, sizeof(*out));
	out->model = s->model;
	memcpy(out->name, s->hdr.name, sizeof(out->name));
	memcpy(out->disk, s->disk->diskname, sizeof(out->disk));
	out->model_size = s->hdr.model_size;
	out->chunk_count = s->hdr.chunk_count;
	out->stored_bytes = s->hdr.stored_bytes;
	out->lz4_chunks = s->lz4_chunks;
	out->flags = s->hdr.flags;
	out->fake_seed = s->hdr.fake_seed;
	return 0;
}

/* ---- end-to-end test ---- */

static inline uint64_t ws_now(void) {
	return au_read_counter();
}

static inline uint64_t ws_us_to_ticks(uint64_t us) {
	uint64_t f = au_counter_freq();
	return f / 1000000 * us;
}

static inline uint64_t ws_us(uint64_t ticks) {
	uint64_t f = au_counter_freq();
	return ticks * 1000000ULL / f;
}

/* sleep from a kernel thread (the pattern Bt/host.c and the XPT2046
 * sampler use: AuScheduleNext is for syscall contexts) */
static void ws_sleep_ms(uint64_t ms) {
	AuThread* t = AuGetCurrentThread();
	AuSleepThread(t, ms);
	while (*(volatile uint8_t*)&t->state == THREAD_STATE_SLEEP)
		au_wait_event();
	AuBKLReleaseAll();
}

typedef struct WsPass {
	WStore* s;
	uint8_t* expect;       /* one frame of scratch for regenerated data */
	int prefetch;          /* chunks of prefetch window, 0 = demand only */
	int cold_hints;
	int full_every;        /* full compare every n chunks, others sampled */
	uint64_t errors;
	uint64_t chunks;
	uint64_t us;
	volatile int done;
} WsPass;

/* compare a chunk with the generator: in full, or its first and last 4 KiB */
static bool ws_check(WsPass* p, uint64_t c, const uint8_t* got, uint32_t len) {
	if (!(p->s->hdr.flags & XWS_FLAG_FAKE))
		return true;   /* the loader verified the checksum already */
	xws_fake_fill(p->s->hdr.fake_seed, c, p->expect, len);
	if (p->full_every <= 1 || c % (uint64_t)p->full_every == 0)
		return memcmp(got, p->expect, len) == 0;
	uint32_t n = len < 4096 ? len : 4096;
	return memcmp(got, p->expect, n) == 0 && memcmp(got + len - n, p->expect + len - n, n) == 0;
}

static void ws_stream(WsPass* p) {
	WStore* s = p->s;
	uint64_t cs = s->hdr.chunk_size, n = s->hdr.chunk_count;
	uint64_t t0 = ws_now();
	if (p->prefetch)
		AuWeightCachePrefetch(s->model, 0, (uint64_t)p->prefetch * cs < s->hdr.model_size ?
			(uint64_t)p->prefetch * cs : s->hdr.model_size);
	for (uint64_t c = 0; c < n; c++) {
		/* test threads are kernel threads: drop the BKL level a resume
		 * hands back, or init's syscalls would wait on this loop */
		AuBKLReleaseAll();
		/* keep the window full: "I will need chunk c + W" */
		if (p->prefetch && c + (uint64_t)p->prefetch < n)
			AuWeightCachePrefetch(s->model, (c + (uint64_t)p->prefetch) * cs, 1);
		uint32_t len = 0;
		int err = WCACHE_OK;
		const uint8_t* w = (const uint8_t*)AuWeightCacheAcquire(s->model, c, &len, &err);
		if (!w) {
			if (p->errors++ < 4)
				UARTDebugOut("[wstore]: chunk %d: acquire failed (%d)\r\n", c, (uint64_t)(int64_t)err);
			continue;
		}
		if (!ws_check(p, c, w, len) && p->errors++ < 4)
			UARTDebugOut("[wstore]: chunk %d: contents differ from the generator\r\n", c);
		AuWeightCacheRelease(s->model, c);
		/* "done with this layer" */
		if (p->cold_hints)
			AuWeightCacheHintCold(s->model, c * cs, 1);
		p->chunks++;
	}
	p->us = ws_us(ws_now() - t0);
}

static uint8_t* ws_scratch(uint64_t bytes) {
	uint64_t phys = AuPmmngrAllocPages((uint32_t)((bytes + 4095) / 4096), 1, 0, AURORA_PAGE_NORMAL);
	return phys == PMM_INVALID_PHYS ? NULL : (uint8_t*)P2V(phys);
}

/* AuCreateKthread starts the thread at once and passes it no argument, so
 * the workers take their pass from this table in creation order */
#define WS_WORKERS 2
static WsPass* ws_worker_pass[WS_WORKERS];
static uint32_t ws_worker_next;

static void ws_worker_main(uint64_t arg) {
	(void)arg;
	AuBKLReleaseAll();
	uint32_t i = __atomic_fetch_add(&ws_worker_next, 1, __ATOMIC_RELAXED);
	if (i < WS_WORKERS) {
		WsPass* p = ws_worker_pass[i];
		ws_stream(p);
		__atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
	}
	for (;;)
		ws_sleep_ms(60000);
}

static void ws_report(const char* what, WsPass* p) {
	uint64_t bytes = p->chunks * p->s->hdr.chunk_size;
	uint64_t kib_s = p->us ? bytes / 1024 * 1000000 / p->us : 0;
	UARTDebugOut("[wstore]: %s: %d chunks in %d ms, %d.%d MiB/s, %d errors\r\n", what,
		p->chunks, p->us / 1000, kib_s / 1024, (kib_s % 1024) * 10 / 1024, p->errors);
}

static void ws_dump(void) {
	AuWeightLoaderStats l;
	AuWeightCacheStats c;
	AuWeightLoaderGetStats(&l);
	AuWeightCacheGetStats(&c);
	UARTDebugOut("[wload]: jobs=%d lz4=%d raw=%d read=%d KiB out=%d KiB overlapped=%d\r\n",
		l.jobs, l.lz4_chunks, l.raw_chunks, l.bytes_read >> 10, l.bytes_out >> 10, l.overlapped);
	UARTDebugOut("[wload]: io wait %d ms, decode+verify %d ms, parks=%d\r\n",
		l.io_wait_us / 1000, l.decode_us / 1000, l.parks);
	UARTDebugOut("[wload]: errors io=%d lz4=%d checksum=%d\r\n",
		l.io_errors, l.decode_errors, l.checksum_errors);
	UARTDebugOut("[wcache]: hits=%d misses=%d installs=%d evictions=%d prefetches=%d\r\n",
		c.hits, c.misses, c.installs, c.evictions, c.prefetches);
	UARTDebugOut("[wcache]: waits=%d parks=%d async=%d busy=%d errors=%d\r\n",
		c.load_waits, c.parks, c.async_loads, c.no_frame, c.load_errors);
	UARTDebugOut("[wcache]: frames free=%d lru=%d pinned=%d held=%d\r\n",
		(uint64_t)c.free_frames, (uint64_t)c.lru_frames, (uint64_t)c.pinned_frames, (uint64_t)c.held_frames);
}

static WStore* ws_test_store;

static void ws_test_main(uint64_t arg) {
	(void)arg;
	WStore* s = ws_test_store;
	AuBKLReleaseAll();
	AuWeightCacheStats cs;
	AuWeightCacheGetStats(&cs);
	UARTDebugOut("[wstore]: end-to-end test on \"%s\": %d MiB model through a %d MiB cache\r\n",
		s->hdr.name, s->hdr.model_size >> 20, cs.capacity_bytes >> 20);

	uint64_t errors = 0;
	static WsPass a, b, w[WS_WORKERS];
	uint64_t chunk = s->hdr.chunk_size, last = s->hdr.chunk_count - 1;
	uint64_t tail = s->hdr.model_size - last * chunk;
	uint8_t* scratch[1 + WS_WORKERS];
	for (int i = 0; i < 1 + WS_WORKERS; i++) {
		scratch[i] = ws_scratch(chunk);
		if (!scratch[i]) {
			UARTDebugOut("[wstore]: test: out of memory\r\n");
			goto out;
		}
	}

	/* 1: stream with a prefetch window and cold hints, like a decode step
	 * walking the layers */
	memset(&a, 0, sizeof(a));
	a.s = s;
	a.expect = scratch[0];
	a.prefetch = (int)(cs.total_frames / 4 < 8 ? cs.total_frames / 4 : 8);
	a.cold_hints = 1;
	a.full_every = 1;
	ws_stream(&a);
	ws_report("pass 1, prefetch window + cold hints, full compare", &a);
	errors += a.errors;

	/* 2: demand paging only, with the "embeddings" (first two chunks) and
	 * the "LM head" (last chunk) pinned */
	{
		int r1 = AuWeightCachePin(s->model, 0, 2 * chunk);
		int r2 = AuWeightCachePin(s->model, last * chunk, tail);
		memset(&b, 0, sizeof(b));
		b.s = s;
		b.expect = scratch[0];
		b.full_every = 16;
		ws_stream(&b);
		ws_report("pass 2, demand paging, ends pinned", &b);
		errors += b.errors;
		if (r1 || r2 || !AuWeightCacheIsResident(s->model, 0) || !AuWeightCacheIsResident(s->model, 1) ||
			!AuWeightCacheIsResident(s->model, last)) {
			UARTDebugOut("[wstore]: pinned chunks were not kept resident\r\n");
			errors++;
		}
		AuWeightCacheUnpin(s->model, 0, 2 * chunk);
		AuWeightCacheUnpin(s->model, last * chunk, tail);
	}

	/* 3: two threads streaming the same chunks: a chunk one of them is
	 * already loading must be waited for, not loaded twice */
	{
		AuWeightCacheStats before, after;
		AuWeightCacheGetStats(&before);
		uint64_t t0 = ws_now();
		for (int i = 0; i < WS_WORKERS; i++) {
			memset(&w[i], 0, sizeof(w[i]));
			w[i].s = s;
			w[i].expect = scratch[1 + i];
			w[i].full_every = 8;
			ws_worker_pass[i] = &w[i];
		}
		int started = 0;
		for (int i = 0; i < WS_WORKERS; i++)
			if (AuCreateKthread(ws_worker_main, AuGetRootPageTable(), i ? "wsw1" : "wsw0"))
				started++;
		for (;;) {
			int done = 0;
			for (int i = 0; i < WS_WORKERS; i++)
				done += __atomic_load_n(&w[i].done, __ATOMIC_ACQUIRE);
			if (done >= started || ws_us(ws_now() - t0) > 600ULL * 1000000ULL)
				break;
			ws_sleep_ms(20);
		}
		AuWeightCacheGetStats(&after);
		for (int i = 0; i < WS_WORKERS; i++) {
			ws_report(i ? "pass 3, worker 1" : "pass 3, worker 0", &w[i]);
			errors += w[i].errors;
			if (!w[i].done || w[i].chunks != s->hdr.chunk_count) {
				UARTDebugOut("[wstore]: worker %d did not finish\r\n", (uint64_t)i);
				errors++;
			}
		}
		uint64_t loads = after.installs - before.installs;
		UARTDebugOut("[wstore]: pass 3: %d chunk loads for %d chunk reads, %d waits on a shared load\r\n",
			loads, 2 * s->hdr.chunk_count, after.load_waits - before.load_waits);
		if (loads > s->hdr.chunk_count + cs.total_frames) {
			UARTDebugOut("[wstore]: pass 3 loaded chunks more often than expected\r\n");
			errors++;
		}
	}

	{
		AuWeightCacheStats fin;
		AuWeightCacheGetStats(&fin);
		if (fin.held_frames || fin.pinned_frames) {
			UARTDebugOut("[wstore]: frames still held/pinned after the test\r\n");
			errors++;
		}
	}
	ws_dump();
	UARTDebugOut("[wstore]: end-to-end test %s (%d errors)\r\n", errors ? "FAILED" : "PASSED", errors);
out:
	for (;;)
		ws_sleep_ms(60000);
}

/* ---- user space interface: /dev/wstoreN (BaseHdr/Mm/wstore_ioctl.h) ----
 *
 * Every ioctl runs with the BKL dropped: a READ may wait for the loader,
 * which takes the BKL whenever the scheduler resumes it. Nothing here needs
 * it -- the store table is immutable after boot, the cache has its own
 * lock, and the two tables below have ws_lock.
 *
 * A thread killed inside a syscall is never resumed, so nothing may stay
 * held across a wait on its behalf:
 *  - waits hold no cache reference (TryAcquire/TryPin start loads like a
 *    prefetch does);
 *  - a reference exists only while one chunk is copied, and is recorded in
 *    the in-flight table in the same ws_lock section that took it, so
 *    AuWeightStoreProcessExit can drop it if the thread never returns;
 *  - each pin is recorded in a lease as it is taken, and the leases of an
 *    exiting process are unpinned.
 * Generations on both tables stop a thread that did come back from acting
 * on an entry the exit path already reclaimed.
 *
 * Lock order: ws_lock -> cache lock -> loader ring lock.
 */

#define WS_MAX_INFLIGHT       32
/* one MAP lease covers at most WSTORE_MAP_MAX_CHUNKS (64 MiB of 256 KiB
 * chunks): 16 per process capped a mapping at 1 GiB, which a 1.7B model
 * (1169 MiB) on the Pi 5 passes. 64 per process = 4 GiB. */
#define WS_MAX_LEASES         256
#define WS_LEASES_PER_PROC    64
/* MAP windows: store N at WS_MAP_BASE + N TiB, far above every user region
 * (heap 0x30_0000_0000, stacks 0xA0_0000_0000, mmap/shm below 1 TiB) */
#define WS_MAP_BASE           0x0000400000000000ULL
#define WS_MAP_STRIDE         0x0000010000000000ULL
#define WS_SPIN_US            200
#define WS_WAIT_TIMEOUT_MS    30000
#define WS_LOAD_RETRIES       8

enum { WSI_FREE, WSI_RESERVED, WSI_HELD };

typedef struct WsInflight {
	int pid;
	uint32_t gen;
	uint8_t state;
	uint8_t store;
	uint64_t chunk;
} WsInflight;

enum { WSL_PIN = 1, WSL_MAP = 2 };

typedef struct WsLease {
	int pid;
	uint32_t gen;
	uint8_t used;
	uint8_t kind;                 /* WSL_* */
	uint8_t store;
	uint8_t mapped;               /* MAP: page table entries may exist */
	uint64_t first, next, last;   /* chunks; [first, next) are pinned */
} WsLease;

static Spinlock* ws_lock;
static WsInflight ws_inflight[WS_MAX_INFLIGHT];
static WsLease ws_leases[WS_MAX_LEASES];
static AuVFSNode* ws_nodes[WSTORE_MAX];
static uint64_t ws_user_reads, ws_user_bytes, ws_user_waits, ws_reclaimed;
/* MAP: 2 MiB blocks, 64 KiB contiguous groups and plain 4 KiB pages mapped */
static uint64_t ws_map_blocks, ws_map_bytes_block, ws_map_bytes_page;

extern bool _scheduler_initialized;

static inline uint64_t ws_lock_irq(void) { return AuAcquireSpinlockIrqSave(ws_lock); }
static inline void ws_unlock_irq(uint64_t d) { AuReleaseSpinlockIrqRestore(ws_lock, d); }

static int ws_err(int wc) {
	switch (wc) {
	case WCACHE_OK: return 0;
	case WCACHE_ERR_BUSY: return WSTORE_EBUSY;
	case WCACHE_ERR_IO: return WSTORE_EIO;
	case WCACHE_ERR_PIN_LIMIT: return WSTORE_EPINLIMIT;
	default: return WSTORE_EINVAL;
	}
}

/* give the core away for ~1 ms from a user thread's syscall (the Bt/host.c
 * pattern: syscall contexts may reschedule), spin briefly otherwise. A
 * resume may hand back a BKL level: drop it, the ioctl runs without */
static void ws_user_pause(bool spin) {
	AuThread* t = AuGetCurrentThread();
	if (!spin && _scheduler_initialized && t && (t->threadType & THREAD_LEVEL_USER)) {
		AuSleepThread(t, 1);
		AuScheduleNext();
	} else {
		au_cpu_relax();
	}
	AuBKLReleaseAll();
}

/* wait, holding nothing, until a chunk's load is no longer in flight */
static int ws_wait_not_loading(WStore* s, uint64_t chunk, uint64_t deadline) {
	uint64_t spin_end = ws_now() + ws_us_to_ticks(WS_SPIN_US);
	uint64_t warn = ws_now() + ws_us_to_ticks(5000000);
	for (;;) {
		int st = AuWeightCacheChunkState(s->model, chunk);
		if (st < 0)
			return WSTORE_EINVAL;
		if (st != WCACHE_CHUNK_LOADING)
			return 0;
		if (ws_now() > deadline) {
			UARTDebugOut("[wstore]: chunk %d still loading at the deadline \r\n", chunk);
			return WSTORE_ETIMEDOUT;
		}
		if (warn && ws_now() > warn) {
			UARTDebugOut("[wstore]: chunk %d loading for 5 s \r\n", chunk);
			warn = 0;
		}
		ws_user_pause(ws_now() < spin_end);
	}
}

static AuProcess* ws_current_proc(void) {
	AuThread* t = AuGetCurrentThread();
	if (!t)
		return NULL;
	AuProcess* p = AuProcessFindThread(t);
	if (!p)
		p = AuProcessFindSubThread(t);
	return p;
}

/* copy one chunk's bytes [in_off, in_off + n) to user memory */
static int ws_read_chunk(WStore* s, int slot, uint32_t gen, uint64_t chunk,
	uint64_t in_off, uint64_t n, uint8_t* ubuf, uint64_t deadline) {
	int tries = 0;
	for (;;) {
		uint32_t valid = 0;
		int e = WCACHE_OK;
		uint64_t d = ws_lock_irq();
		if (ws_inflight[slot].gen != gen) {
			ws_unlock_irq(d);
			return WSTORE_EINVAL;   /* reclaimed: the process is exiting */
		}
		const uint8_t* va = (const uint8_t*)AuWeightCacheTryAcquire(s->model, chunk, &valid, &e);
		if (va) {
			ws_inflight[slot].state = WSI_HELD;
			ws_inflight[slot].chunk = chunk;
		}
		ws_unlock_irq(d);

		if (va) {
			long left = in_off + n <= valid ?
				__bordoisila_copy_to_user_wide(ubuf, va + in_off, n) : -1;
			d = ws_lock_irq();
			bool mine = ws_inflight[slot].gen == gen && ws_inflight[slot].state == WSI_HELD;
			if (mine) {
				AuWeightCacheRelease(s->model, chunk);
				ws_inflight[slot].state = WSI_RESERVED;
			}
			ws_unlock_irq(d);
			if (!mine)
				return WSTORE_EINVAL;
			return left == 0 ? 0 : WSTORE_EFAULT;
		}
		if (e != WCACHE_ERR_AGAIN)
			return ws_err(e);
		/* a load we keep having to restart failed (or lost its frame
		 * every time): give up rather than spin on a broken chunk */
		if (++tries > WS_LOAD_RETRIES)
			return WSTORE_EIO;
		__atomic_fetch_add(&ws_user_waits, 1, __ATOMIC_RELAXED);
		int w = ws_wait_not_loading(s, chunk, deadline);
		if (w)
			return w;
	}
}

/* [off, off + len) of the model into user memory at ubuf; *done is set
 * even after an error. BKL not held */
static int ws_read_range(WStore* s, int pid, uint64_t off, uint64_t len, uint64_t ubuf, uint64_t* done_out) {
	WStoreReadReq req = { off, len, ubuf, 0 };
	uint64_t size = s->hdr.model_size;
	*done_out = 0;
	if (req.length > WSTORE_READ_MAX || req.offset > size || req.length > size - req.offset)
		return WSTORE_EINVAL;

	uint64_t d = ws_lock_irq();
	int slot = -1;
	for (int i = 0; i < WS_MAX_INFLIGHT; i++)
		if (ws_inflight[i].state == WSI_FREE) {
			slot = i;
			ws_inflight[i].state = WSI_RESERVED;
			ws_inflight[i].pid = pid;
			ws_inflight[i].store = (uint8_t)(s - stores);
			break;
		}
	uint32_t gen = slot >= 0 ? ws_inflight[slot].gen : 0;
	ws_unlock_irq(d);
	if (slot < 0)
		return WSTORE_EBUSY;

	int r = 0;
	uint64_t cs = s->hdr.chunk_size;
	uint64_t deadline = ws_now() + ws_us_to_ticks((uint64_t)WS_WAIT_TIMEOUT_MS * 1000);
	while (req.done < req.length && r == 0) {
		uint64_t pos = req.offset + req.done;
		uint64_t in_off = pos % cs;
		uint64_t n = cs - in_off;
		if (n > req.length - req.done)
			n = req.length - req.done;
		r = ws_read_chunk(s, slot, gen, pos / cs, in_off, n, (uint8_t*)(uintptr_t)(req.buffer + req.done), deadline);
		if (r == 0)
			req.done += n;
	}

	d = ws_lock_irq();
	if (ws_inflight[slot].gen == gen) {
		ws_inflight[slot].state = WSI_FREE;
		ws_inflight[slot].gen++;
	}
	ws_user_reads++;
	ws_user_bytes += req.done;
	ws_unlock_irq(d);
	*done_out = req.done;
	return r;
}

static int ws_ioc_read(WStore* s, int pid, void* uarg) {
	WStoreReadReq req;
	if (__bordoisila_copy_from_user(&req, uarg, sizeof(req)) != 0)
		return WSTORE_EFAULT;
	uint64_t done = 0;
	int r = ws_read_range(s, pid, req.offset, req.length, req.buffer, &done);
	/* report progress even after an error */
	if (__bordoisila_copy_to_user(&((WStoreReadReq*)uarg)->done, &done, sizeof(done)) != 0)
		return WSTORE_EFAULT;
	return r;
}

/* byte range -> chunk range, bounded */
static int ws_user_range(WStore* s, void* uarg, uint64_t* first, uint64_t* last) {
	WStoreRange rg;
	if (__bordoisila_copy_from_user(&rg, uarg, sizeof(rg)) != 0)
		return WSTORE_EFAULT;
	uint64_t size = s->hdr.model_size;
	if (!rg.length || rg.offset >= size || rg.length > size - rg.offset)
		return WSTORE_EINVAL;
	*first = rg.offset / s->hdr.chunk_size;
	*last = (rg.offset + rg.length - 1) / s->hdr.chunk_size;
	if (*last - *first >= WSTORE_RANGE_MAX_CHUNKS)
		return WSTORE_EINVAL;
	return 0;
}

static void ws_unpin_chunks(WStore* s, uint64_t first, uint64_t next) {
	if (next <= first)
		return;
	uint64_t cs = s->hdr.chunk_size;
	uint64_t end = next * cs < s->hdr.model_size ? next * cs : s->hdr.model_size;
	AuWeightCacheUnpin(s->model, first * cs, end - first * cs);
}

static inline uint64_t ws_map_base(const WStore* s) {
	return WS_MAP_BASE + (uint64_t)(s - stores) * WS_MAP_STRIDE;
}

/*
 * Take a lease of `kind` on chunks [first, last] and pin them all, each pin
 * recorded in the lease in the same ws_lock section that takes it (so the
 * exit path always finds every pin). Waits for loads holding nothing.
 * Returns 0 with the lease index and generation, or an error (no lease).
 */
static int ws_lease_pin(WStore* s, int pid, uint64_t first, uint64_t last, uint8_t kind,
	int* li_out, uint32_t* gen_out) {
	uint64_t d = ws_lock_irq();
	int li = -1, mine = 0;
	for (int i = 0; i < WS_MAX_LEASES; i++) {
		if (ws_leases[i].used && ws_leases[i].pid == pid)
			mine++;
		else if (!ws_leases[i].used && li < 0)
			li = i;
	}
	if (li < 0 || mine >= WS_LEASES_PER_PROC) {
		ws_unlock_irq(d);
		return WSTORE_ENOSPC;
	}
	WsLease* l = &ws_leases[li];
	l->used = 1;
	l->kind = kind;
	l->mapped = 0;
	l->pid = pid;
	l->store = (uint8_t)(s - stores);
	l->first = l->next = first;
	l->last = last;
	uint32_t gen = l->gen;
	ws_unlock_irq(d);

	uint64_t deadline = ws_now() + ws_us_to_ticks((uint64_t)WS_WAIT_TIMEOUT_MS * 1000);
	int tries = 0, r = 0;
	while (r == 0) {
		d = ws_lock_irq();
		if (l->gen != gen) {
			ws_unlock_irq(d);
			return WSTORE_EINVAL;   /* reclaimed by exit */
		}
		if (l->next > l->last) {
			ws_unlock_irq(d);
			*li_out = li;
			*gen_out = gen;
			return 0;
		}
		uint64_t c = l->next;
		int e = AuWeightCacheTryPin(s->model, c);
		if (e == WCACHE_OK) {
			l->next++;
			tries = 0;
		}
		ws_unlock_irq(d);
		if (e == WCACHE_OK) {
			/* the timeout is per chunk: a slow disk may take long for a
			 * whole range, only a load that stalls is an error */
			deadline = ws_now() + ws_us_to_ticks((uint64_t)WS_WAIT_TIMEOUT_MS * 1000);
			continue;
		}
		if (e != WCACHE_ERR_AGAIN || ++tries > WS_LOAD_RETRIES) {
			r = e == WCACHE_ERR_AGAIN ? WSTORE_EIO : ws_err(e);
			break;
		}
		r = ws_wait_not_loading(s, c, deadline);
	}

	/* failed: undo the pins this lease took and drop it */
	UARTDebugOut("[wstore]: pin of chunks %d-%d failed at %d: %d \r\n", first, last, l->next, (uint64_t)(int64_t)r);
	d = ws_lock_irq();
	if (l->gen == gen) {
		ws_unpin_chunks(s, l->first, l->next);
		l->used = 0;
		l->gen++;
	}
	ws_unlock_irq(d);
	return r;
}

/* ws_lock held: is chunk c of store st still mapped for pid by another lease */
static bool ws_mapped_elsewhere(int pid, uint8_t st, uint64_t c, const WsLease* skip) {
	for (int i = 0; i < WS_MAX_LEASES; i++) {
		const WsLease* l = &ws_leases[i];
		if (l != skip && l->used && l->kind == WSL_MAP && l->mapped && l->pid == pid && l->store == st &&
			c >= l->first && c < l->next)
			return true;
	}
	return false;
}

/* ws_lock (and the BKL) held: clear lease l's page table entries in root,
 * except chunks another mapping lease of the process still covers. The
 * caller flushes the TLB before it unpins anything (returns whether needed) */
static bool ws_unmap_lease(WsLease* l, uint64_t* root) {
	if (l->kind != WSL_MAP || !l->mapped || !root) {
		l->mapped = 0;
		return false;
	}
	WStore* s = &stores[l->store];
	uint64_t cs = s->hdr.chunk_size;
	bool any = false, partial = false;
	/* whole runs of chunks no other lease maps, one call each: a block
	 * reaching past a run is one that another lease still uses */
	for (uint64_t c = l->first; c < l->next;) {
		if (ws_mapped_elsewhere(l->pid, l->store, c, l)) {
			c++;
			continue;
		}
		uint64_t e = c + 1;
		while (e < l->next && !ws_mapped_elsewhere(l->pid, l->store, e, l))
			e++;
		int r = AuVmmUnmapRange(root, ws_map_base(s) + c * cs, (e - c) * cs / 4096);
		any |= (r & VMM_UNMAP_DONE) != 0;
		partial |= (r & VMM_UNMAP_PARTIAL_BLOCK) != 0;
		c = e;
	}
	l->mapped = 0;
	if (partial) {
		/* a block went whole although another lease still maps part of it:
		 * the old entries leave every TLB first, then that lease's chunks
		 * come back as pages (always the calling process here) */
		AuVmmTlbFlushUser(root);
		for (int i = 0; i < WS_MAX_LEASES; i++) {
			WsLease* o = &ws_leases[i];
			if (o == l || !o->used || o->kind != WSL_MAP || !o->mapped || o->pid != l->pid || o->store != l->store)
				continue;
			for (uint64_t c = o->first; c < o->next; c++) {
				uint64_t phys = AuWeightCacheChunkPhys(s->model, c);
				if (phys)
					AuVmmMapUserRO(ws_map_base(s) + c * cs, phys, cs / 4096);
			}
		}
	}
	return any;
}

/*
 * ws_lock and the BKL held: map chunks [first, last] of lease l. Where 2 MiB
 * of the model sits in physically consecutive cache frames, aligned on both
 * sides, inside this lease and mapped by no other lease of the process, it
 * goes in as one block entry: one TLB entry instead of 512, and a page walk
 * one level shorter. Everything else is mapped page by page with the 64 KiB
 * contiguous hint where it applies.
 */
static int ws_map_chunks(WStore* s, WsLease* l, uint64_t first, uint64_t last) {
	uint64_t cs = s->hdr.chunk_size;
	uint64_t per_block = (2ULL << 20) / cs;
	uint64_t base = ws_map_base(s);
	for (uint64_t c = first; c <= last;) {
		uint64_t phys = AuWeightCacheChunkPhys(s->model, c);
		if (!phys)
			return WSTORE_EIO;
		uint64_t va = base + c * cs;
		if (per_block >= 1 && cs <= (2ULL << 20) && !(va & ((2ULL << 20) - 1)) && !(phys & ((2ULL << 20) - 1)) &&
			c + per_block - 1 <= last) {
			bool ok = true;
			for (uint64_t k = 1; k < per_block && ok; k++)
				ok = AuWeightCacheChunkPhys(s->model, c + k) == phys + k * cs;
			for (uint64_t k = 0; k < per_block && ok; k++)
				ok = !ws_mapped_elsewhere(l->pid, l->store, c + k, l);
			if (ok && AuVmmMapUserBlock(va, phys) == 0) {
				ws_map_blocks++;
				ws_map_bytes_block += 2ULL << 20;
				c += per_block;
				continue;
			}
		}
		if (AuVmmMapUserRO(va, phys, cs / 4096))
			return WSTORE_ENOMEM;
		ws_map_bytes_page += cs;
		c++;
	}
	return 0;
}

static int ws_ioc_pin(WStore* s, int pid, void* uarg) {
	uint64_t first, last;
	int r = ws_user_range(s, uarg, &first, &last);
	if (r)
		return r;
	int li;
	uint32_t gen;
	return ws_lease_pin(s, pid, first, last, WSL_PIN, &li, &gen);
}

/* the complete lease of `kind` matching the range exactly, ws_lock held */
static WsLease* ws_find_lease(WStore* s, int pid, uint8_t kind, uint64_t first, uint64_t last) {
	for (int i = 0; i < WS_MAX_LEASES; i++) {
		WsLease* l = &ws_leases[i];
		if (l->used && l->kind == kind && l->pid == pid && l->store == (uint8_t)(s - stores) &&
			l->first == first && l->last == last && l->next > l->last)
			return l;
	}
	return NULL;
}

static int ws_ioc_unpin(WStore* s, int pid, void* uarg) {
	uint64_t first, last;
	int r = ws_user_range(s, uarg, &first, &last);
	if (r)
		return r;
	uint64_t d = ws_lock_irq();
	WsLease* l = ws_find_lease(s, pid, WSL_PIN, first, last);
	if (l) {
		ws_unpin_chunks(s, l->first, l->next);
		l->used = 0;
		l->gen++;
	}
	ws_unlock_irq(d);
	return l ? 0 : WSTORE_ENOENT;
}

/*
 * MAP: pin, then point the caller's page tables at the frames. Page tables
 * change under the BKL (munmap and every other mapper hold it); lock order
 * BKL -> ws_lock. The cache cannot move a pinned chunk, so the frame
 * address read here stays valid until UNMAP or exit unpins it -- and both
 * clear the entries and flush the TLB before they unpin.
 */
static int ws_map_range(WStore* s, int pid, uint64_t* root, uint64_t first, uint64_t last) {
	int r;
	if (last - first >= WSTORE_MAP_MAX_CHUNKS || !root)
		return WSTORE_EINVAL;
	int li;
	uint32_t gen;
	r = ws_lease_pin(s, pid, first, last, WSL_MAP, &li, &gen);
	if (r)
		return r;
	WsLease* l = &ws_leases[li];

	AuBKLLock();
	uint64_t d = ws_lock_irq();
	if (l->gen != gen) {
		ws_unlock_irq(d);
		AuBKLUnlock();
		return WSTORE_EINVAL;
	}
	l->mapped = 1;   /* from here on failure and exit clean the entries up */
	r = ws_map_chunks(s, l, first, last);
	if (r) {
		if (ws_unmap_lease(l, root))
			AuVmmTlbFlushUser(root);
		ws_unpin_chunks(s, l->first, l->next);
		l->used = 0;
		l->gen++;
	}
	ws_unlock_irq(d);
	AuBKLUnlock();
	return r;
}

static int ws_ioc_map(WStore* s, int pid, uint64_t* root, void* uarg) {
	uint64_t first, last;
	int r = ws_user_range(s, uarg, &first, &last);
	if (r)
		return r;
	return ws_map_range(s, pid, root, first, last);
}

static int ws_ioc_unmap(WStore* s, int pid, uint64_t* root, void* uarg) {
	uint64_t first, last;
	int r = ws_user_range(s, uarg, &first, &last);
	if (r)
		return r;
	AuBKLLock();
	uint64_t d = ws_lock_irq();
	WsLease* l = ws_find_lease(s, pid, WSL_MAP, first, last);
	if (l) {
		/* entries gone and the TLB flushed before the frames are free */
		if (ws_unmap_lease(l, root))
			AuVmmTlbFlushUser(root);
		ws_unpin_chunks(s, l->first, l->next);
		l->used = 0;
		l->gen++;
	}
	ws_unlock_irq(d);
	AuBKLUnlock();
	return l ? 0 : WSTORE_ENOENT;
}

static int ws_ioc_info(WStore* s, void* uarg) {
	WStoreInfo info;
	AuWeightCacheStats cs;
	AuWeightCacheGetStats(&cs);
	memset(&info, 0, sizeof(info));
	info.model_size = s->hdr.model_size;
	info.chunk_size = s->hdr.chunk_size;
	info.chunk_count = s->hdr.chunk_count;
	info.stored_bytes = s->hdr.stored_bytes;
	info.cache_bytes = cs.capacity_bytes;
	info.cache_frames = cs.total_frames;
	info.pin_limit_frames = cs.pin_limit;
	info.flags = s->hdr.flags;
	info.fake_seed = s->hdr.fake_seed;
	memcpy(info.name, s->hdr.name, sizeof(info.name));
	memcpy(info.disk, s->disk->diskname, sizeof(info.disk));
	info.map_base = ws_map_base(s);
	return __bordoisila_copy_to_user(uarg, &info, sizeof(info)) ? WSTORE_EFAULT : 0;
}

static int ws_ioc_stats(void* uarg) {
	WStoreStats st;
	AuWeightCacheStats c;
	AuWeightLoaderStats l;
	AuWeightCacheGetStats(&c);
	AuWeightLoaderGetStats(&l);
	memset(&st, 0, sizeof(st));
	st.hits = c.hits;
	st.misses = c.misses;
	st.installs = c.installs;
	st.evictions = c.evictions;
	st.prefetches = c.prefetches;
	st.cold_hints = c.cold_hints;
	st.load_waits = c.load_waits;
	st.load_errors = c.load_errors;
	st.bytes_loaded = c.bytes_loaded;
	st.free_frames = c.free_frames;
	st.lru_frames = c.lru_frames;
	st.pinned_frames = c.pinned_frames;
	st.held_frames = c.held_frames;
	st.jobs = l.jobs;
	st.lz4_chunks = l.lz4_chunks;
	st.raw_chunks = l.raw_chunks;
	st.bytes_read = l.bytes_read;
	st.io_wait_us = l.io_wait_us;
	st.decode_us = l.decode_us;
	st.loader_cpu = l.cpu;
	st.user_reads = ws_user_reads;
	st.user_bytes = ws_user_bytes;
	st.user_waits = ws_user_waits;
	st.leases_reclaimed = ws_reclaimed;
	st.map_blocks = ws_map_blocks;
	st.map_bytes_block = ws_map_bytes_block;
	st.map_bytes_page = ws_map_bytes_page;
	return __bordoisila_copy_to_user(uarg, &st, sizeof(st)) ? WSTORE_EFAULT : 0;
}

static int ws_iocontrol(AuVFSNode* file, int code, void* arg) {
	WStore* s = (WStore*)file->private_data;
	/* DROP is the one code without an argument */
	if (!s || (!arg && code != WSTORE_IOC_DROP))
		return WSTORE_EINVAL;
	/* looked up while the BKL still protects the process list */
	AuProcess* proc = ws_current_proc();
	if (!proc)
		return WSTORE_EINVAL;
	int pid = proc->proc_id;
	uint64_t* root = proc->cr3;
	uint32_t bkl = AuBKLReleaseAll();
	int r;
	uint64_t first, last;
	switch (code) {
	case WSTORE_IOC_INFO:
		r = ws_ioc_info(s, arg);
		break;
	case WSTORE_IOC_READ:
		r = ws_ioc_read(s, pid, arg);
		break;
	case WSTORE_IOC_PREFETCH:
		/* asynchronous backend: queues loads, never waits */
		r = ws_user_range(s, arg, &first, &last);
		if (!r) {
			uint64_t cs = s->hdr.chunk_size;
			uint64_t end = (last + 1) * cs < s->hdr.model_size ? (last + 1) * cs : s->hdr.model_size;
			int e = AuWeightCachePrefetch(s->model, first * cs, end - first * cs);
			r = e == WCACHE_ERR_BUSY ? 0 : ws_err(e);   /* a full cache is not an error for a hint */
		}
		break;
	case WSTORE_IOC_COLD:
		r = ws_user_range(s, arg, &first, &last);
		if (!r) {
			uint64_t cs = s->hdr.chunk_size;
			uint64_t end = (last + 1) * cs < s->hdr.model_size ? (last + 1) * cs : s->hdr.model_size;
			r = ws_err(AuWeightCacheHintCold(s->model, first * cs, end - first * cs));
		}
		break;
	case WSTORE_IOC_PIN:
		r = ws_ioc_pin(s, pid, arg);
		break;
	case WSTORE_IOC_UNPIN:
		r = ws_ioc_unpin(s, pid, arg);
		break;
	case WSTORE_IOC_DROP: {
		int n = AuWeightCacheDropModel(s->model);
		r = n < 0 ? ws_err(n) : n;
		if (n > 0)
			UARTDebugOut("[wstore]: dropped %d cached chunks (model moved elsewhere)\r\n", n);
		break;
	}
	case WSTORE_IOC_STATS:
		r = ws_ioc_stats(arg);
		break;
	case WSTORE_IOC_MAP:
		r = ws_ioc_map(s, pid, root, arg);
		break;
	case WSTORE_IOC_UNMAP:
		r = ws_ioc_unmap(s, pid, root, arg);
		break;
	default:
		r = WSTORE_EINVAL;
		break;
	}
	AuBKLReleaseAll();
	AuBKLAcquireDepth(bkl);
	return r;
}

/* read(): the model's bytes at the file position, so programs that only
 * know files (llama.cpp through the Linux ABI) can parse the GGUF header.
 * The node is shared by every opener, and so is its position */
static size_t ws_node_read(AuVFSNode* node, AuVFSNode* file, uint64_t* buffer, uint32_t length) {
	(void)node;
	WStore* s = (WStore*)file->private_data;
	AuProcess* proc = ws_current_proc();
	if (!s || !proc || !buffer || !length)
		return 0;
	uint64_t size = s->hdr.model_size, off = file->pos;
	if (off >= size)
		return 0;
	uint64_t want = length < size - off ? length : size - off, done = 0;
	int pid = proc->proc_id;
	uint32_t bkl = AuBKLReleaseAll();
	while (done < want) {
		uint64_t n = want - done < WSTORE_READ_MAX ? want - done : WSTORE_READ_MAX, got = 0;
		int r = ws_read_range(s, pid, off + done, n, (uint64_t)buffer + done, &got);
		done += got;
		if (r || got < n)
			break;
	}
	AuBKLReleaseAll();
	AuBKLAcquireDepth(bkl);
	file->pos = (uint32_t)(off + done);
	return (size_t)done;
}

/* ws_lock and BKL taken here: drop every mapping lease of pid on store s
 * that lies inside chunks [first, last], then flush once and unpin. A lease
 * only partly inside stays: a program that unmaps a fragment it no longer
 * needs (llama.cpp drops the GGUF header) must keep the rest of the lease;
 * the fragment stays mapped until the whole lease goes or the process exits */
static void ws_unmap_overlap(WStore* s, int pid, uint64_t* root, uint64_t first, uint64_t last) {
	AuBKLLock();
	uint64_t d = ws_lock_irq();
	bool flush = false;
	for (int i = 0; i < WS_MAX_LEASES; i++) {
		WsLease* l = &ws_leases[i];
		if (l->used && l->pid == pid && l->kind == WSL_MAP && l->store == (uint8_t)(s - stores) &&
			l->first >= first && l->last <= last)
			flush |= ws_unmap_lease(l, root);
	}
	if (flush)
		AuVmmTlbFlushUser(root);
	for (int i = 0; i < WS_MAX_LEASES; i++) {
		WsLease* l = &ws_leases[i];
		if (l->used && l->pid == pid && l->kind == WSL_MAP && l->store == (uint8_t)(s - stores) &&
			l->first >= first && l->last <= last && !l->mapped) {
			ws_unpin_chunks(s, l->first, l->next);
			l->used = 0;
			l->gen++;
		}
	}
	ws_unlock_irq(d);
	AuBKLUnlock();
}

int AuWeightStoreMmap(void* vnode, uint64_t off, uint64_t len, uint64_t* va) {
	AuVFSNode* node = (AuVFSNode*)vnode;
	if (!node || node->iocontrol != ws_iocontrol)
		return 1;
	WStore* s = (WStore*)node->private_data;
	AuProcess* proc = ws_current_proc();
	if (!s || !proc || !va || !len)
		return WSTORE_EINVAL;
	uint64_t size = s->hdr.model_size, cs = s->hdr.chunk_size;
	if (off >= size || (off & 0xFFF))
		return WSTORE_EINVAL;
	if (len > size - off)
		len = size - off;
	int pid = proc->proc_id;
	uint64_t* root = proc->cr3;
	uint64_t first = off / cs, last = (off + len - 1) / cs;
	uint32_t bkl = AuBKLReleaseAll();
	int r = 0;
	uint64_t c = first;
	while (c <= last && !r) {
		uint64_t e = c + WSTORE_MAP_MAX_CHUNKS - 1 < last ? c + WSTORE_MAP_MAX_CHUNKS - 1 : last;
		r = ws_map_range(s, pid, root, c, e);
		if (!r)
			c = e + 1;
	}
	if (r && c > first)
		ws_unmap_overlap(s, pid, root, first, c - 1);
	AuBKLReleaseAll();
	AuBKLAcquireDepth(bkl);
	if (r)
		return r;
	*va = ws_map_base(s) + off;
	return 0;
}

int AuWeightStoreMunmap(uint64_t va, uint64_t len) {
	if (va < WS_MAP_BASE || !len)
		return 1;
	int st = (int)((va - WS_MAP_BASE) / WS_MAP_STRIDE);
	if (st >= store_count)
		return 1;
	WStore* s = &stores[st];
	uint64_t off = va - ws_map_base(s), cs = s->hdr.chunk_size;
	if (off >= s->hdr.model_size)
		return 1;
	AuProcess* proc = ws_current_proc();
	if (!proc)
		return 1;
	/* the end of the model counts as a chunk end: a munmap of the whole
	 * mapping (length rounded to pages) covers the last, partial chunk */
	uint64_t end = off + len >= s->hdr.model_size ? s->hdr.chunk_count * cs : off + len;
	uint64_t first = (off + cs - 1) / cs, stop = end / cs;
	if (stop <= first)
		return 0;   /* inside one chunk: nothing a lease could be made of */
	uint32_t bkl = AuBKLReleaseAll();
	ws_unmap_overlap(s, proc->proc_id, proc->cr3, first, stop - 1);
	AuBKLAcquireDepth(bkl);
	return 0;
}

/* process exit: drop what its threads still hold here. Mappings first,
 * one TLB flush, then the pins (a frame must be unreachable before the
 * cache may reuse it). The cleaner's AuDestroyVirtualAddressSpace could
 * not free a cache frame anyway -- AuPmmngrReleasePage refuses pages of
 * multi-page blocks -- but stale entries must not outlive the pins */
void AuWeightStoreProcessExit(int pid, uint64_t* root) {
	if (!ws_lock || pid < 0)
		return;
	AuBKLLock();
	uint64_t d = ws_lock_irq();
	/* the process is gone: each store window it mapped is cleared whole,
	 * blocks included, with no lease bookkeeping and nothing re-mapped */
	bool flush = false;
	for (int st = 0; st < store_count; st++) {
		bool mapped = false;
		for (int i = 0; i < WS_MAX_LEASES; i++) {
			WsLease* l = &ws_leases[i];
			if (l->used && l->pid == pid && l->kind == WSL_MAP && l->store == st && l->mapped) {
				mapped = true;
				l->mapped = 0;
			}
		}
		if (mapped && root) {
			uint64_t len = stores[st].hdr.chunk_count * stores[st].hdr.chunk_size;
			flush |= (AuVmmUnmapRange(root, ws_map_base(&stores[st]), len / 4096) & VMM_UNMAP_DONE) != 0;
		}
	}
	if (flush)
		AuVmmTlbFlushUser(root);
	for (int i = 0; i < WS_MAX_INFLIGHT; i++) {
		WsInflight* f = &ws_inflight[i];
		if (f->state == WSI_FREE || f->pid != pid)
			continue;
		if (f->state == WSI_HELD) {
			AuWeightCacheRelease(stores[f->store].model, f->chunk);
			ws_reclaimed++;
		}
		f->state = WSI_FREE;
		f->gen++;
	}
	for (int i = 0; i < WS_MAX_LEASES; i++) {
		WsLease* l = &ws_leases[i];
		if (!l->used || l->pid != pid)
			continue;
		ws_unpin_chunks(&stores[l->store], l->first, l->next);
		l->used = 0;
		l->gen++;
		ws_reclaimed++;
	}
	ws_unlock_irq(d);
	AuBKLUnlock();
}

static void ws_create_nodes(void) {
	AuVFSNode* dev = AuVFSFind("/dev");
	ws_lock = AuCreateSpinlock(false);
	if (!dev || !ws_lock)
		return;
	for (int i = 0; i < store_count; i++) {
		AuVFSNode* n = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
		if (!n)
			return;
		memset(n, 0, sizeof(AuVFSNode));
		strcpy(n->filename, "wstore");
		sztoa((size_t)i, n->filename + strlen(n->filename), 10);
		n->flags = FS_FLAG_DEVICE;
		n->uid = 0;
		/* model weights are for any application to run */
		n->gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD);
		n->device = dev;
		n->private_data = &stores[i];
		n->iocontrol = ws_iocontrol;
		/* a file of the model's size for read(), lseek() and fstat() */
		n->read = ws_node_read;
		n->size = stores[i].hdr.model_size < 0xFFFFFFFFull ? (uint32_t)stores[i].hdr.model_size : 0xFFFFFFFFu;
		AuDevFSAddFile(dev, "/", n);
		ws_nodes[i] = n;
		UARTDebugOut("[wstore]: /dev/%s -> %s \"%s\"\r\n", n->filename, stores[i].disk->diskname, stores[i].hdr.name);
	}
}

void AuWeightStoreInitialize(void) {
	if (!AuWeightCacheEnabled())
		return;
	if (AuWeightLoaderStart()) {
		UARTDebugOut("[wstore]: loader unavailable, weight stores not opened\r\n");
		return;
	}
	for (int i = 0; i < MAX_VDISK_DEVICES; i++) {
		AuVDisk* d = AuGetVDisk(i);
		if (d && d->Read && d->online)
			ws_probe_disk(d);
	}
	if (store_count)
		ws_create_nodes();
	if (!store_count) {
		UARTDebugOut("[wstore]: no weight store found (build_and_run_qemu.sh --fake-model-mb=N or --weight-store=IMG)\r\n");
		return;
	}
	/* the end-to-end test streams the whole model three times: run it on
	 * generated test models only, never on a real one */
	for (int i = 0; i < store_count; i++)
		if (stores[i].hdr.flags & XWS_FLAG_FAKE) {
			ws_test_store = &stores[i];
			if (!AuCreateKthread(ws_test_main, AuGetRootPageTable(), "wstest"))
				UARTDebugOut("[wstore]: could not start the test thread\r\n");
			break;
		}
}

#else /* general purpose kernel */

void AuWeightStoreInitialize(void) { }
void AuWeightStoreProcessExit(int pid, uint64_t* root) { (void)pid; (void)root; }
int AuWeightStoreCount(void) { return 0; }
int AuWeightStoreGetInfo(int index, AuWeightStoreInfo* out) { (void)index; (void)out; return -1; }
int AuWeightStoreMmap(void* node, uint64_t off, uint64_t len, uint64_t* va) {
	(void)node; (void)off; (void)len; (void)va;
	return 1;
}
int AuWeightStoreMunmap(uint64_t va, uint64_t len) { (void)va; (void)len; return 1; }

#endif
