/**
* @file weight_loader.c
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
 * The loader stage, see BaseHdr/Mm/weight_loader.h.
 *
 * Pipeline (one thread, two staging buffers):
 *
 *     pop job A, start reading A into stage 0
 *     loop:
 *         pop job B (if any), start reading B into stage 1  <- device busy
 *         wait for A's read, decompress A into its frame     <- CPU busy
 *         verify A, complete A's frame
 *         A = B, swap stages
 *
 * The ring holds at most one job per cache frame (a frame has at most one
 * load in flight), so it is sized to the frame count and can't overflow.
 * When the ring stays empty the thread spins briefly, then parks; a submit
 * that finds it parked unparks it.
 */

#include <Mm/weight_loader.h>
#include <Mm/weight_cache.h>
#include <Mm/weight_store_fmt.h>
#include <Mm/lz4.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Mm/kmalloc.h>
#include <Sync/spinlock.h>
#include <Sync/bkl.h>
#include <Hal/sched.h>
#include <aucon.h>
#include <Drivers/uart.h>
#include <string.h>
#include <_null.h>
#include <Hal/lowlevel.h>

#ifdef __XENEVA_LLM__

#define WL_STAGES		 2
#define WL_IDLE_SPIN_US	 2000
#define WL_BUSY_RETRY_MS 5000
#define WL_SYNC_PIECE	 (64u * 1024u) /* bytes per synchronous read */

typedef struct WlInflight {
	int async; /* 1: a SubmitRead tag is pending */
	uint32_t tag;
	int status;	  /* sync read result, or the async submit error */
	uint8_t* buf; /* where the stored bytes land */
} WlInflight;

static AuWeightLoadJob* ring;
static uint32_t ring_mask, ring_head, ring_tail;
static Spinlock* wl_lock;
static AuThread* wl_thread;
static volatile int wl_parked;
static uint8_t* stage_buf[WL_STAGES];
static uint64_t stage_bytes;
static AuWeightLoaderStats wl_stats;

static inline uint64_t wl_now(void) {
	return au_read_counter();
}

static inline uint64_t wl_freq(void) {
	return au_counter_freq();
}

static inline uint64_t wl_ticks_to_us(uint64_t t) {
	return t * 1000000ULL / wl_freq();
}
static inline void wl_relax(void) {
	au_cpu_relax();
}

/* ---- ring ---- */

int AuWeightLoaderSubmit(const AuWeightLoadJob* job) {
	if (!ring || !job || !job->disk || !job->dst)
		return WCACHE_ERR_INVALID;
	uint64_t d = AuAcquireSpinlockIrqSave(wl_lock);
	if (ring_tail - ring_head > ring_mask) {
		AuReleaseSpinlockIrqRestore(wl_lock, d);
		return WCACHE_ERR_BUSY;
	}
	ring[ring_tail & ring_mask] = *job;
	ring_tail++;
	int wake = wl_parked;
	wl_parked = 0;
	AuReleaseSpinlockIrqRestore(wl_lock, d);
	if (wake) {
		AuThreadUnpark(wl_thread);
		au_send_event();
	}
	return WCACHE_OK;
}

static bool wl_pop(AuWeightLoadJob* out) {
	uint64_t d = AuAcquireSpinlockIrqSave(wl_lock);
	bool got = ring_head != ring_tail;
	if (got) {
		*out = ring[ring_head & ring_mask];
		ring_head++;
	}
	AuReleaseSpinlockIrqRestore(wl_lock, d);
	return got;
}

/* nothing to do: spin a little (back-to-back misses), then park */
static void wl_idle(AuThread* self) {
	uint64_t end = wl_now() + wl_freq() / 1000000 * WL_IDLE_SPIN_US;
	while (wl_now() < end) {
		if (*(volatile uint32_t*)&ring_tail != *(volatile uint32_t*)&ring_head)
			return;
		wl_relax();
		AuBKLReleaseAll();
	}
	uint64_t d = AuAcquireSpinlockIrqSave(wl_lock);
	if (ring_head != ring_tail) {
		AuReleaseSpinlockIrqRestore(wl_lock, d);
		return;
	}
	wl_parked = 1;
	wl_stats.parks++;
	AuReleaseSpinlockIrqRestore(wl_lock, d);
	/* a submit between here and the park leaves a wakeup token, so the
	 * park returns at once */
	if (AuThreadPark(self)) {
		while (*(volatile uint8_t*)&self->state == THREAD_STATE_BLOCKED)
			au_wait_event();
	}
	AuBKLReleaseAll();
}

/* ---- one job ---- */

/* start reading job j's stored bytes: raw chunks go straight into the frame */
static void wl_issue(const AuWeightLoadJob* j, int stage, WlInflight* io) {
	AuVDisk* disk = j->disk;
	io->async = 0;
	io->status = 0;
	io->buf = j->codec == XWS_CODEC_RAW ? (uint8_t*)j->dst : stage_buf[stage];

	if ((uint64_t)j->blocks * disk->blockSize >
		(j->codec == XWS_CODEC_RAW ? AuWeightCacheFrameSize() : stage_bytes)) {
		io->status = -1;
		return;
	}
	if (disk->SubmitRead && disk->PollIO) {
		uint64_t until = wl_now() + wl_freq() / 1000 * WL_BUSY_RETRY_MS;
		int r;
		/* the queue is shared with other users of the disk: wait for room */
		while ((r = disk->SubmitRead(disk, j->lba, j->blocks, (uint64_t*)io->buf, &io->tag)) ==
				   VDISK_IO_BUSY &&
			   wl_now() < until) {
			wl_relax();
			AuBKLReleaseAll();
		}
		if (r == 0)
			io->async = 1;
		else
			io->status = -1;
		return;
	}
	/* synchronous (PIO) reads are slow and every resume hands this thread
	 * the BKL again: read in pieces and drop it before each one */
	uint32_t step = (uint32_t)(WL_SYNC_PIECE / disk->blockSize);
	uint32_t left = j->blocks;
	uint64_t lba = j->lba;
	uint8_t* p = io->buf;
	if (!step)
		step = 1;
	while (left) {
		uint32_t n = left < step ? left : step;
		AuBKLReleaseAll();
		if (disk->Read(disk, lba, n, (uint64_t*)p) <= 0) {
			io->status = -1;
			break;
		}
		lba += n;
		left -= n;
		p += (uint64_t)n * disk->blockSize;
	}
}

/* wait for job j's read, decode it into the frame, verify, complete it */
static void wl_finish(const AuWeightLoadJob* j, WlInflight* io) {
	uint64_t t0 = wl_now();
	int status = io->status;
	if (io->async) {
		int r;
		while ((r = j->disk->PollIO(j->disk, io->tag)) == 0) {
			wl_relax();
			AuBKLReleaseAll();
		}
		status = r > 0 ? 0 : -1;
	}
	uint64_t t1 = wl_now();
	wl_stats.io_wait_us += wl_ticks_to_us(t1 - t0);

	int result = WCACHE_OK;
	if (status) {
		wl_stats.io_errors++;
		result = WCACHE_ERR_IO;
	} else {
		wl_stats.bytes_read += (uint64_t)j->blocks * j->disk->blockSize;
		if (j->codec == XWS_CODEC_LZ4) {
			int64_t n =
				AuLZ4DecompressBlock(io->buf, j->stored_size, (uint8_t*)j->dst, j->raw_size);
			if (n != (int64_t)j->raw_size) {
				wl_stats.decode_errors++;
				result = WCACHE_ERR_IO;
			}
			wl_stats.lz4_chunks++;
		} else {
			wl_stats.raw_chunks++;
		}
		if (result == WCACHE_OK && xws_checksum(j->dst, j->raw_size) != j->checksum) {
			wl_stats.checksum_errors++;
			result = WCACHE_ERR_IO;
		}
		if (result == WCACHE_OK)
			wl_stats.bytes_out += j->raw_size;
	}
	wl_stats.decode_us += wl_ticks_to_us(wl_now() - t1);
	wl_stats.jobs++;
	AuWeightCacheLoadDone(j->token, result);
}

/* the highest isolated core is the loader's: no other thread is scheduled
 * there, so decompression never competes with general work. Init applies
 * --isolate-cpus (/cores.cnf) after this thread starts, so the loader looks
 * again whenever it wakes up until it is bound */
static void wl_bind(AuThread* self) {
	static uint32_t seen_mask = 0xFFFFFFFF;
	uint32_t iso = AuCpuGetIsolatedMask();
	if (iso == seen_mask)
		return;
	seen_mask = iso;
	int cpu = -1;
	for (int c = 31; c > 0; c--)
		if ((iso >> c) & 1) {
			cpu = c;
			break;
		}
	if (AuThreadSetAffinity(self, cpu) != 0)
		cpu = -1;
	wl_stats.cpu = cpu;
	if (cpu >= 0)
		UARTDebugOut("[wload]: loader bound to isolated core %d\r\n", (uint64_t)cpu);
}

/**
 * wl_thread_main -- the main loader kernel thread
 * @param arg -- passed argument in x0 register
*/
static void wl_thread_main(uint64_t arg) {
	(void)arg;
	AuThread* self = AuGetCurrentThread();
	/* touches only its ring (own lock), the disk and the cache */
	AuBKLReleaseAll();
	wl_stats.cpu = -1;
	wl_bind(self);
	UARTDebugOut("[wload]: loader thread running, ring %d jobs, 2 x %d KiB staging\r\n",
				 (uint64_t)(ring_mask + 1),
				 stage_bytes >> 10);

	while (1) {
		AuWeightLoadJob cur, next;
		/* the scheduler hands a kernel thread one BKL level on every
		 * resume; the loader never needs it, and holding it while
		 * streaming would stall every syscall and every waiter */
		AuBKLReleaseAll();
		if (!wl_pop(&cur)) {
			wl_idle(self);
			wl_bind(self);
			continue;
		}
		int stage = 0;
		WlInflight a, b;
		wl_issue(&cur, stage, &a);

		/** the main loop */
		for (;;) {
			bool more = wl_pop(&next);
			if (more) {
				wl_issue(&next, stage ^ 1, &b);
				if (b.async && a.async)
					wl_stats.overlapped++;
			}
			wl_finish(&cur, &a);
			AuBKLReleaseAll();
			if (!more)
				break;
			cur = next;
			a = b;
			stage ^= 1;
		}
	}
}

int AuWeightLoaderStart(void) {
	if (wl_thread)
		return 0;
	if (!AuWeightCacheEnabled())
		return -1;
	AuWeightCacheStats cs;
	AuWeightCacheGetStats(&cs);
	uint32_t depth = 1;
	while (depth < cs.total_frames)
		depth <<= 1;

	/* a stored chunk is never larger than a frame (mkwstore falls back to
	 * raw), plus one block of rounding */
	stage_bytes = cs.frame_size + 4096;
	uint32_t pages = (uint32_t)(stage_bytes >> 12);
	ring = (AuWeightLoadJob*)kmalloc(depth * sizeof(AuWeightLoadJob));
	wl_lock = AuCreateSpinlock(false);
	for (int s = 0; s < WL_STAGES; s++) {
		uint64_t phys =
			AuPmmngrAllocPagesForOwner(pages, 1, 0, AURORA_PAGE_DMA, PMM_OWNER_WEIGHT_CACHE);
		stage_buf[s] = phys == PMM_INVALID_PHYS ? NULL : (uint8_t*)P2V(phys);
	}
	if (!ring || !wl_lock || !stage_buf[0] || !stage_buf[1]) {
		UARTDebugOut("[wload]: out of memory, loader not started\r\n");
		ring = NULL;
		return -1;
	}
	ring_mask = depth - 1;
	ring_head = ring_tail = 0;
	wl_stats.ring_depth = depth;
	wl_thread = AuCreateKthread(wl_thread_main, AuGetRootPageTable(), "wloader");
	if (!wl_thread) {
		UARTDebugOut("[wload]: could not create the loader thread\r\n");
		ring = NULL;
		return -1;
	}
	return 0;
}

void AuWeightLoaderGetStats(AuWeightLoaderStats* out) {
	if (!out)
		return;
	uint64_t d = wl_lock ? AuAcquireSpinlockIrqSave(wl_lock) : 0;
	*out = wl_stats;
	if (wl_lock)
		AuReleaseSpinlockIrqRestore(wl_lock, d);
}

#else /* general purpose kernel */

int AuWeightLoaderStart(void) {
	return -1;
}
int AuWeightLoaderSubmit(const AuWeightLoadJob* job) {
	(void)job;
	return WCACHE_ERR_DISABLED;
}
void AuWeightLoaderGetStats(AuWeightLoaderStats* stats) {
	if (stats)
		memset(stats, 0, sizeof(*stats));
}

#endif
