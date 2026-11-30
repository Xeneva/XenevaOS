/**
* @file weight_cache.c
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
 * Bounded LLM weight cache ("RAM window"), see BaseHdr/Mm/weight_cache.h.
 *
 * Layout
 *   The pool is a set of 2 MiB groups (one frame when frames are larger),
 *   each a naturally aligned buddy block tagged PMM_OWNER_WEIGHT_CACHE, all
 *   taken at boot. Frame i lives in group i / WC_GROUP_FRAMES at a fixed
 *   index, so chunk c of a model loaded into frame c sits in 2 MiB blocks.
 *
 * Shrink and grow
 *   AuWeightCacheDropModel gives every group whose frames are all FREE back
 *   to the buddy allocator (its frames become ABSENT: on no list, no memory),
 *   so the RAM is free for any program. A miss that needs a frame takes it
 *   back: the chunk's own frame group first, then any free frame, then any
 *   absent group, then the LRU tail. The cache never grows past its boot
 *   size; when RAM is short the old eviction path still works.
 *
 * Frame lifecycle
 *   FREE    -> on the free list, no model data.
 *   LOADING -> claimed by a miss; in the hash so concurrent lookups find it and
 *              wait; the backend fills it with no lock held.
 *   VALID   -> holds a chunk. On the LRU list exactly when it is evictable:
 *              refs == 0 and pins == 0.
 *   ERROR   -> the fill failed; out of the hash, waiters bail out, and the
 *              last reference drop returns it to the free list.
 *
 * Victim choice: free list first, otherwise the LRU tail. Pinned frames and
 * frames someone holds are never on the LRU list, so they can't be evicted.
 */

#include <Mm/weight_cache.h>
#include <Mm/pmmngr.h>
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

extern bool _scheduler_initialized;

#define WC_PAGE_SHIFT     12
#define WC_FRAME_SIZE     ((uint64_t)(__XENEVA_WEIGHT_CACHE_FRAME_KB__) * 1024ULL)
#define WC_FRAME_PAGES    ((uint32_t)(WC_FRAME_SIZE >> WC_PAGE_SHIFT))
#define WC_REQUEST_BYTES  ((uint64_t)(__XENEVA_WEIGHT_CACHE_MB__) * 1024ULL * 1024ULL)
#define WC_GROUP_BYTES    (WC_FRAME_SIZE >= (2ULL << 20) ? WC_FRAME_SIZE : (2ULL << 20))
#define WC_GROUP_FRAMES   ((uint32_t)(WC_GROUP_BYTES / WC_FRAME_SIZE))
#define WC_GROUP_PAGES    ((uint32_t)(WC_GROUP_BYTES >> WC_PAGE_SHIFT))
#define WC_NONE           (-1)

/* WEIGHT_CACHE_TRACE=1 at build time: one console line per miss/eviction */
#ifdef __XENEVA_WCACHE_TRACE__
#define WC_TRACE(...) UARTDebugOut(__VA_ARGS__)
#else
#define WC_TRACE(...) do { } while (0)
#endif

enum { WC_FREE, WC_LOADING, WC_VALID, WC_ERROR, WC_ABSENT };

typedef struct WcFrame {
	uint8_t* virt;
	uint64_t phys;
	uint64_t chunk;
	uint64_t hits;
	uint32_t valid_bytes;
	uint32_t fill_len;      /* bytes the current load writes */
	uint32_t load_seq;      /* bumped per load: stale completions are ignored */
	uint32_t refs;
	int32_t hnext;          /* hash chain */
	int32_t prev, next;     /* LRU list, or free list (next only) */
	uint16_t pins;
	uint8_t slot;           /* model slot */
	uint8_t state;
	uint8_t on_lru;
} WcFrame;

typedef struct WcModel {
	AuWeightCacheBackend ops;
	void* ctx;
	uint64_t size;
	uint64_t chunks;
	uint32_t gen;
	uint32_t resident;
	uint8_t in_use;
} WcModel;


static WcFrame* frames;
static uint32_t frame_count;
static int32_t* buckets;
static uint32_t bucket_mask;
static int32_t free_list;
static int32_t lru_head, lru_tail;   /* head = most recently used */
static uint32_t free_count, lru_count, pinned_count, pin_limit, model_count;
static WcModel models[WCACHE_MAX_MODELS];
static uint64_t* group_phys;          /* 0: given back to the buddy */
static uint32_t group_count, backed_groups;
static uint64_t capacity_bytes;      /* boot size: the most it ever holds */
static uint64_t shrunk_groups, grown_groups;
static AuWeightCacheStats counters;   /* only the event counters are used */
static Spinlock* wc_lock;
static bool wc_online;
static bool wc_quiet_errors;   /* self test injects a load failure on purpose */

static inline uint64_t wc_lock_irq(void) { return AuAcquireSpinlockIrqSave(wc_lock); }
static inline void wc_unlock_irq(uint64_t daif) { AuReleaseSpinlockIrqRestore(wc_lock, daif); }
static inline void wc_cpu_relax(void) { au_cpu_relax(); }

/* ---- handles ---- */

static inline int wc_make_handle(uint32_t slot, uint32_t gen) {
	return (int)((gen << 4) | (slot + 1));
}

/* lock held. NULL for a stale or malformed handle. */
static WcModel* wc_model_locked(int handle, uint32_t* slot_out) {
	if (handle <= 0)
		return NULL;
	uint32_t slot = ((uint32_t)handle & 0xF) - 1;
	uint32_t gen = (uint32_t)handle >> 4;
	if (slot >= WCACHE_MAX_MODELS)
		return NULL;
	WcModel* m = &models[slot];
	if (!m->in_use || m->gen != gen)
		return NULL;
	if (slot_out)
		*slot_out = slot;
	return m;
}

/* ---- hash: (slot, chunk) -> frame ---- */

static inline uint32_t wc_hash(uint32_t slot, uint64_t chunk) {
	uint64_t h = (chunk + 1) * 0x9E3779B97F4A7C15ULL;
	h ^= (uint64_t)(slot + 1) * 0xC2B2AE3D27D4EB4FULL;
	h ^= h >> 29;
	return (uint32_t)h & bucket_mask;
}

static int32_t wc_hash_find(uint32_t slot, uint64_t chunk) {
	for (int32_t i = buckets[wc_hash(slot, chunk)]; i != WC_NONE; i = frames[i].hnext)
		if (frames[i].slot == slot && frames[i].chunk == chunk)
			return i;
	return WC_NONE;
}

static void wc_hash_insert(int32_t idx) {
	uint32_t b = wc_hash(frames[idx].slot, frames[idx].chunk);
	frames[idx].hnext = buckets[b];
	buckets[b] = idx;
}

static void wc_hash_remove(int32_t idx) {
	int32_t* link = &buckets[wc_hash(frames[idx].slot, frames[idx].chunk)];
	while (*link != WC_NONE) {
		if (*link == idx) {
			*link = frames[idx].hnext;
			frames[idx].hnext = WC_NONE;
			return;
		}
		link = &frames[*link].hnext;
	}
}

/* ---- LRU and free lists ---- */

static void wc_lru_remove(int32_t idx) {
	WcFrame* f = &frames[idx];
	if (!f->on_lru)
		return;
	if (f->prev != WC_NONE) frames[f->prev].next = f->next; else lru_head = f->next;
	if (f->next != WC_NONE) frames[f->next].prev = f->prev; else lru_tail = f->prev;
	f->prev = f->next = WC_NONE;
	f->on_lru = 0;
	lru_count--;
}

static void wc_lru_push_head(int32_t idx) {
	WcFrame* f = &frames[idx];
	f->prev = WC_NONE;
	f->next = lru_head;
	if (lru_head != WC_NONE) frames[lru_head].prev = idx; else lru_tail = idx;
	lru_head = idx;
	f->on_lru = 1;
	lru_count++;
}

static void wc_lru_push_tail(int32_t idx) {
	WcFrame* f = &frames[idx];
	f->next = WC_NONE;
	f->prev = lru_tail;
	if (lru_tail != WC_NONE) frames[lru_tail].next = idx; else lru_head = idx;
	lru_tail = idx;
	f->on_lru = 1;
	lru_count++;
}

static void wc_free_push(int32_t idx) {
	WcFrame* f = &frames[idx];
	f->state = WC_FREE;
	f->refs = 0;
	f->pins = 0;
	f->hits = 0;
	f->valid_bytes = 0;
	f->prev = WC_NONE;
	f->next = free_list;
	if (free_list != WC_NONE)
		frames[free_list].prev = idx;
	free_list = idx;
	free_count++;
}

/* lock held: take a given frame off the free list (doubly linked through
 * prev/next, which only the LRU list shares and never at the same time) */
static void wc_free_remove(int32_t idx) {
	WcFrame* f = &frames[idx];
	if (f->prev != WC_NONE)
		frames[f->prev].next = f->next;
	else
		free_list = f->next;
	if (f->next != WC_NONE)
		frames[f->next].prev = f->prev;
	f->prev = f->next = WC_NONE;
	free_count--;
}

static int32_t wc_free_pop(void) {
	int32_t idx = free_list;
	if (idx != WC_NONE)
		wc_free_remove(idx);
	return idx;
}

/* lock held: take group g back from the buddy allocator (nests the PMM
 * lock inside wc_lock; the PMM never calls into the cache). Its frames go on
 * the free list, lowest first out */
static bool wc_grow_locked(uint32_t g) {
	if (g >= group_count || group_phys[g])
		return false;
	uint64_t phys = AuPmmngrAllocPagesForOwner(WC_GROUP_PAGES, WC_GROUP_PAGES, 0,
		AURORA_PAGE_KERNEL, PMM_OWNER_WEIGHT_CACHE);
	if (phys == PMM_INVALID_PHYS)
		return false;
	group_phys[g] = phys;
	backed_groups++;
	grown_groups++;
	for (uint32_t k = WC_GROUP_FRAMES; k-- > 0;) {
		WcFrame* f = &frames[g * WC_GROUP_FRAMES + k];
		f->phys = phys + (uint64_t)k * WC_FRAME_SIZE;
		f->virt = (uint8_t*)P2V(f->phys);
		f->hnext = WC_NONE;
		wc_free_push((int32_t)(g * WC_GROUP_FRAMES + k));
	}
	return true;
}

/* lock held: any absent group back (a miss found no free frame) */
static bool wc_grow_any_locked(void) {
	if (backed_groups >= group_count)
		return false;
	for (uint32_t g = 0; g < group_count; ++g)
		if (!group_phys[g])
			return wc_grow_locked(g);
	return false;
}

/* lock held: unhook up to max wholly free groups; their physical addresses
 * go to out[] for release once the lock is dropped */
static int wc_shrink_collect_locked(uint64_t* out, int max) {
	int n = 0;
	for (uint32_t g = 0; g < group_count && n < max; ++g) {
		if (!group_phys[g])
			continue;
		uint32_t base = g * WC_GROUP_FRAMES, k;
		for (k = 0; k < WC_GROUP_FRAMES; ++k)
			if (frames[base + k].state != WC_FREE)
				break;
		if (k < WC_GROUP_FRAMES)
			continue;
		for (k = 0; k < WC_GROUP_FRAMES; ++k) {
			WcFrame* f = &frames[base + k];
			wc_free_remove((int32_t)(base + k));
			f->state = WC_ABSENT;
			f->phys = 0;
			f->virt = NULL;
		}
		out[n++] = group_phys[g];
		group_phys[g] = 0;
		backed_groups--;
		shrunk_groups++;
	}
	return n;
}

/* give every wholly free group back to the buddy allocator: returns bytes */
static uint64_t wc_shrink(void) {
	uint64_t freed = 0;
	uint64_t batch[32];
	for (;;) {
		uint64_t daif = wc_lock_irq();
		int n = wc_shrink_collect_locked(batch, 32);
		wc_unlock_irq(daif);
		for (int i = 0; i < n; ++i) {
			if (AuPmmngrReleasePages(batch[i]))
				freed += WC_GROUP_BYTES;
			else
				UARTDebugOut("[wcache]: group %x could not be released\r\n", batch[i]);
		}
		if (n < 32)
			return freed;
	}
}

/* lock held: put a frame on the LRU list if nothing keeps it resident */
static void wc_make_evictable(int32_t idx) {
	WcFrame* f = &frames[idx];
	if (f->state == WC_VALID && f->refs == 0 && f->pins == 0 && !f->on_lru)
		wc_lru_push_head(idx);
}

/* lock held: drop one reference */
static void wc_put_locked(int32_t idx) {
	WcFrame* f = &frames[idx];
	if (f->refs == 0)
		return;
	if (--f->refs)
		return;
	if (f->state == WC_ERROR)
		wc_free_push(idx);
	else
		wc_make_evictable(idx);
}

/* lock held: a frame for a new chunk -- free list first, else the LRU tail */
static int32_t wc_take_victim(void) {
	int32_t idx = wc_free_pop();
	if (idx != WC_NONE)
		return idx;
	if (wc_grow_any_locked() && (idx = wc_free_pop()) != WC_NONE)
		return idx;
	idx = lru_tail;
	if (idx == WC_NONE)
		return WC_NONE;
	WcFrame* f = &frames[idx];
	wc_lru_remove(idx);
	wc_hash_remove(idx);
	models[f->slot].resident--;
	counters.evictions++;
	WC_TRACE("[wcache]: evict slot=%d chunk=%d frame=%d hits=%d\r\n",
		(uint64_t)f->slot, f->chunk, (uint64_t)idx, f->hits);
	return idx;
}

/* ---- waiting for a load ----
 *
 * A thread that needs a LOADING frame first spins (loads from a warm loader
 * finish in well under a millisecond), then parks. Kernel threads park the
 * way the rest of the kernel does it from thread context (see
 * Board/Rpi3bp/rpi3bpXPT2046.c): mark the thread blocked, sit in wfi until
 * the next tick switches it out or a wakeup makes it runnable again, and
 * drop the BKL the scheduler hands back on resume. Wakers unpark every
 * registered waiter; a waiter that is woken for another frame just looks
 * again. Threads that can't park (no scheduler yet, the idle thread, user
 * threads in a syscall) keep spinning.
 */

#define WC_MAX_WAITERS  32
#define WC_SPIN_US      300

static AuThread* wc_waiters[WC_MAX_WAITERS];

static inline uint64_t wc_now(void) {
	return au_read_counter();
}

static inline uint64_t wc_us_to_ticks(uint64_t us) {
	uint64_t f = au_counter_freq();
	return f / 1000000 * us;
}

static AuThread* wc_parkable_self(void) {
	if (!_scheduler_initialized)
		return NULL;
	AuThread* self = AuGetCurrentThread();
	if (!self || self == AuGetIdleThread() || (self->threadType & THREAD_LEVEL_USER))
		return NULL;
	return self;
}

/* lock held */
static int wc_waiter_add(AuThread* t) {
	for (int i = 0; i < WC_MAX_WAITERS; i++)
		if (!wc_waiters[i]) {
			wc_waiters[i] = t;
			return i;
		}
	return -1;
}

static void wc_park(AuThread* self) {
	if (AuThreadPark(self)) {
		while (*(volatile uint8_t*)&self->state == THREAD_STATE_BLOCKED)
			au_wait_event();
	}
	AuBKLReleaseAll();
}

/* lock held (released and retaken while waiting): return once frame idx is
 * no longer LOADING. The caller holds a reference or the frame's load, so
 * the frame can't be recycled meanwhile.
 *
 * The load finishes on another core (the loader), which needs the BKL
 * whenever the scheduler resumes it, so never wait holding the BKL
 * (Sync/bkl.h). Returns the depth the caller held: it takes it back with
 * AuBKLAcquireDepth after dropping the cache lock (order is BKL first) */
static uint32_t wc_wait_loaded(int32_t idx, uint64_t* daif) {
	WcFrame* f = &frames[idx];
	if (f->state != WC_LOADING)
		return 0;
	uint32_t depth = AuBKLReleaseAll();
	uint64_t spin_end = wc_now() + wc_us_to_ticks(WC_SPIN_US);
	while (f->state == WC_LOADING) {
		AuThread* self = wc_now() < spin_end ? NULL : wc_parkable_self();
		int slot = self ? wc_waiter_add(self) : -1;
		wc_unlock_irq(*daif);
		if (slot < 0) {
			wc_cpu_relax();
			/* a preempted kernel thread is resumed holding one level */
			AuBKLReleaseAll();
		} else {
			counters.parks++;
			wc_park(self);
		}
		*daif = wc_lock_irq();
		if (slot >= 0 && wc_waiters[slot] == self)
			wc_waiters[slot] = NULL;
	}
	return depth;
}

/* lock held: take every parked waiter, to be woken after the unlock */
static int wc_take_waiters(AuThread** out) {
	int n = 0;
	for (int i = 0; i < WC_MAX_WAITERS; i++)
		if (wc_waiters[i]) {
			out[n++] = wc_waiters[i];
			wc_waiters[i] = NULL;
		}
	return n;
}

static void wc_wake(AuThread** list, int n) {
	for (int i = 0; i < n; i++)
		AuThreadUnpark(list[i]);
	if (n)
		au_send_event();
}

/* ---- core lookup/load path ---- */

/* lock held: claim a frame for (slot, chunk) in LOADING state with `refs`
 * references; WC_NONE when nothing can be evicted */
static int32_t wc_claim_locked(WcModel* m, uint32_t slot, uint64_t chunk, uint32_t refs) {
	/* chunk c goes to frame c when that frame is free: frames are in
	 * physical order inside each 2 MiB group, so a model loaded
	 * into a fresh cache sits in chunk order and its user mapping can use
	 * 2 MiB blocks. A frame in use is never evicted for this */
	int32_t idx;
	if (chunk < frame_count && frames[chunk].state == WC_ABSENT)
		wc_grow_locked((uint32_t)(chunk / WC_GROUP_FRAMES));   /* fails: any frame below */
	if (chunk < frame_count && frames[chunk].state == WC_FREE) {
		idx = (int32_t)chunk;
		wc_free_remove(idx);
	} else {
		idx = wc_take_victim();
	}
	if (idx == WC_NONE) {
		counters.no_frame++;
		return WC_NONE;
	}
	WcFrame* f = &frames[idx];
	uint64_t left = m->size - chunk * WC_FRAME_SIZE;
	f->slot = (uint8_t)slot;
	f->chunk = chunk;
	f->state = WC_LOADING;
	f->refs = refs;
	f->pins = 0;
	f->hits = 0;
	f->valid_bytes = 0;
	f->fill_len = (uint32_t)(left < WC_FRAME_SIZE ? left : WC_FRAME_SIZE);
	f->load_seq++;
	wc_hash_insert(idx);
	m->resident++;
	return idx;
}

/*
 * Finish the load of frame idx (any thread, no lock held). On success the
 * frame becomes VALID -- evictable at once if nobody holds it (a prefetch)
 * -- and on failure it leaves the hash and is freed when unreferenced.
 * A stale token (frame already finished) is ignored.
 */
static void wc_finish_load(int32_t idx, uint32_t seq, int status) {
	if (idx < 0 || (uint32_t)idx >= frame_count)
		return;
	WcFrame* f = &frames[idx];
	/* the frame is still LOADING and only this load touches its data */
	if (status == WCACHE_OK && f->fill_len < WC_FRAME_SIZE)
		memset(f->virt + f->fill_len, 0, (uint32_t)(WC_FRAME_SIZE - f->fill_len));

	AuThread* wake[WC_MAX_WAITERS];
	uint64_t daif = wc_lock_irq();
	if (f->state != WC_LOADING || f->load_seq != seq) {
		wc_unlock_irq(daif);
		return;
	}
	uint32_t slot = f->slot;
	uint64_t chunk = f->chunk;
	if (status == WCACHE_OK) {
		f->state = WC_VALID;
		f->valid_bytes = f->fill_len;
		counters.installs++;
		counters.bytes_loaded += f->fill_len;
		wc_make_evictable(idx);
	} else {
		f->state = WC_ERROR;
		wc_hash_remove(idx);
		models[slot].resident--;
		counters.load_errors++;
		if (!f->refs)
			wc_free_push(idx);
	}
	int n = wc_take_waiters(wake);
	wc_unlock_irq(daif);
	wc_wake(wake, n);
	if (status != WCACHE_OK && !wc_quiet_errors)
		UARTDebugOut("[wcache]: load failed slot=%d chunk=%d err=%d\r\n",
			(uint64_t)slot, chunk, (uint64_t)(int64_t)status);
}

void AuWeightCacheLoadDone(uint64_t token, int status) {
	wc_finish_load((int32_t)(token & 0xFFFFFFFF), (uint32_t)(token >> 32), status);
}

/*
 * Start filling a frame just claimed for model m (no lock held). A
 * synchronous backend fills it right here; an asynchronous one only queues
 * the work and the load finishes through AuWeightCacheLoadDone.
 * Unregister refuses while a frame of the model is LOADING, so ops/ctx stay
 * valid until the load finishes.
 */
static void wc_start_fill(int32_t idx, const AuWeightCacheBackend* ops, void* ctx) {
	WcFrame* f = &frames[idx];
	uint64_t offset = f->chunk * WC_FRAME_SIZE;
	uint32_t seq = f->load_seq;
	WC_TRACE("[wcache]: miss slot=%d chunk=%d -> frame=%d\r\n",
		(uint64_t)f->slot, f->chunk, (uint64_t)idx);
	int r;
	if (ops->submit_chunk) {
		uint64_t token = ((uint64_t)seq << 32) | (uint32_t)idx;
		r = ops->submit_chunk(ctx, f->chunk, offset, f->virt, f->fill_len, token);
		if (r == WCACHE_OK) {
			uint64_t daif = wc_lock_irq();
			counters.async_loads++;
			wc_unlock_irq(daif);
			return;
		}
	} else {
		r = ops->read_chunk(ctx, f->chunk, offset, f->virt, f->fill_len);
	}
	wc_finish_load(idx, seq, r);
}

/*
 * Return the frame holding (model, chunk) with one reference taken, loading
 * it on a miss and waiting for the load. WC_NONE on failure, with *err set.
 */
static int32_t wc_get(int handle, uint64_t chunk, int* err) {
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	WcModel* m = wc_model_locked(handle, &slot);
	if (!m || chunk >= m->chunks) {
		wc_unlock_irq(daif);
		*err = WCACHE_ERR_INVALID;
		return WC_NONE;
	}

	int32_t idx = wc_hash_find(slot, chunk);
	bool hit = idx != WC_NONE;
	if (hit) {
		frames[idx].refs++;
		if (frames[idx].state == WC_LOADING)
			counters.load_waits++;   /* someone else's load is in flight */
		wc_lru_remove(idx);
	} else {
		counters.misses++;
		idx = wc_claim_locked(m, slot, chunk, 1);
		if (idx == WC_NONE) {
			wc_unlock_irq(daif);
			*err = WCACHE_ERR_BUSY;
			return WC_NONE;
		}
		AuWeightCacheBackend ops = m->ops;
		void* ctx = m->ctx;
		wc_unlock_irq(daif);
		wc_start_fill(idx, &ops, ctx);
		daif = wc_lock_irq();
	}

	/* another thread's load, or our own asynchronous one */
	uint32_t bkl = wc_wait_loaded(idx, &daif);
	WcFrame* f = &frames[idx];
	bool ok = f->state == WC_VALID;
	if (!ok) {
		wc_put_locked(idx);
	} else if (hit) {
		counters.hits++;
		f->hits++;
	}
	wc_unlock_irq(daif);
	AuBKLAcquireDepth(bkl);
	if (!ok) {
		*err = WCACHE_ERR_IO;
		return WC_NONE;
	}
	return idx;
}

/* byte range -> inclusive chunk range, validated against the model */
static int wc_range(int handle, uint64_t offset, uint64_t length,
	uint64_t* first, uint64_t* last) {
	if (!wc_online)
		return WCACHE_ERR_DISABLED;
	if (!length)
		return WCACHE_ERR_INVALID;
	uint64_t daif = wc_lock_irq();
	WcModel* m = wc_model_locked(handle, NULL);
	uint64_t size = m ? m->size : 0;
	wc_unlock_irq(daif);
	if (!m || offset >= size || length > size - offset)
		return WCACHE_ERR_INVALID;
	*first = offset / WC_FRAME_SIZE;
	*last = (offset + length - 1) / WC_FRAME_SIZE;
	return WCACHE_OK;
}

/* drop one pin from each chunk of [first, last] that has one */
static void wc_unpin_chunks(int handle, uint64_t first, uint64_t last) {
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	if (wc_model_locked(handle, &slot)) {
		for (uint64_t c = first; c <= last; ++c) {
			int32_t idx = wc_hash_find(slot, c);
			if (idx == WC_NONE || frames[idx].pins == 0)
				continue;
			if (--frames[idx].pins == 0) {
				pinned_count--;
				wc_make_evictable(idx);
			}
		}
	}
	wc_unlock_irq(daif);
}

/* ---- public API ---- */

bool AuWeightCacheEnabled(void) { return wc_online; }

uint64_t AuWeightCacheFrameSize(void) { return wc_online ? WC_FRAME_SIZE : 0; }

int AuWeightCacheRegisterModel(const AuWeightCacheBackend* backend, void* ctx, uint64_t size_bytes) {
	if (!wc_online)
		return WCACHE_ERR_DISABLED;
	if (!backend || (!backend->read_chunk && !backend->submit_chunk) || !size_bytes)
		return WCACHE_ERR_INVALID;
	uint64_t daif = wc_lock_irq();
	for (uint32_t s = 0; s < WCACHE_MAX_MODELS; ++s) {
		WcModel* m = &models[s];
		if (m->in_use)
			continue;
		m->in_use = 1;
		m->gen = (m->gen + 1) & 0x07FFFFFF;
		if (!m->gen)
			m->gen = 1;
		m->ops = *backend;
		m->ctx = ctx;
		m->size = size_bytes;
		m->chunks = (size_bytes + WC_FRAME_SIZE - 1) / WC_FRAME_SIZE;
		m->resident = 0;
		model_count++;
		int handle = wc_make_handle(s, m->gen);
		wc_unlock_irq(daif);
		UARTDebugOut("[wcache]: model %d registered, %d KiB in %d chunks\r\n",
			(uint64_t)handle, size_bytes >> 10, m->chunks);
		return handle;
	}
	wc_unlock_irq(daif);
	return WCACHE_ERR_NO_SLOT;
}

int AuWeightCacheUnregisterModel(int handle) {
	if (!wc_online)
		return WCACHE_ERR_DISABLED;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	WcModel* m = wc_model_locked(handle, &slot);
	if (!m) {
		wc_unlock_irq(daif);
		return WCACHE_ERR_INVALID;
	}
	for (uint32_t i = 0; i < frame_count; ++i) {
		WcFrame* f = &frames[i];
		if (f->state != WC_FREE && f->slot == slot && (f->refs || f->state == WC_LOADING)) {
			wc_unlock_irq(daif);
			return WCACHE_ERR_BUSY;
		}
	}
	for (uint32_t i = 0; i < frame_count; ++i) {
		WcFrame* f = &frames[i];
		if (f->state != WC_VALID || f->slot != slot)
			continue;
		wc_lru_remove((int32_t)i);
		if (f->pins)
			pinned_count--;
		wc_hash_remove((int32_t)i);
		wc_free_push((int32_t)i);
	}
	AuWeightCacheBackend ops = m->ops;
	void* ctx = m->ctx;
	m->in_use = 0;
	m->ctx = NULL;
	m->resident = 0;
	model_count--;
	wc_unlock_irq(daif);
	if (ops.release)
		ops.release(ctx);
	return WCACHE_OK;
}

void* AuWeightCacheAcquire(int handle, uint64_t chunk, uint32_t* valid_bytes, int* err) {
	int e = WCACHE_ERR_DISABLED;
	void* va = NULL;
	if (wc_online) {
		int32_t idx = wc_get(handle, chunk, &e);
		if (idx != WC_NONE) {
			va = frames[idx].virt;
			if (valid_bytes)
				*valid_bytes = frames[idx].valid_bytes;
			e = WCACHE_OK;
		}
	}
	if (err)
		*err = e;
	return va;
}

/*
 * Non-blocking lookups for user syscalls (Mm/weight_store.c). Neither
 * holds anything while a load is in flight: the load is started with no
 * reference, like a prefetch, and the caller retries once it landed.
 */
void* AuWeightCacheTryAcquire(int handle, uint64_t chunk, uint32_t* valid_bytes, int* err) {
	int e = WCACHE_ERR_DISABLED;
	void* va = NULL;
	if (wc_online) {
		uint64_t daif = wc_lock_irq();
		uint32_t slot;
		WcModel* m = wc_model_locked(handle, &slot);
		int32_t idx = WC_NONE;
		if (!m || chunk >= m->chunks) {
			e = WCACHE_ERR_INVALID;
		} else if ((idx = wc_hash_find(slot, chunk)) != WC_NONE) {
			WcFrame* f = &frames[idx];
			if (f->state == WC_VALID) {
				f->refs++;
				wc_lru_remove(idx);
				counters.hits++;
				f->hits++;
				va = f->virt;
				if (valid_bytes)
					*valid_bytes = f->valid_bytes;
				e = WCACHE_OK;
			} else {
				e = WCACHE_ERR_AGAIN;   /* someone's load is in flight */
			}
		} else {
			counters.misses++;
			idx = wc_claim_locked(m, slot, chunk, 0);
			if (idx == WC_NONE) {
				e = WCACHE_ERR_BUSY;
			} else {
				AuWeightCacheBackend ops = m->ops;
				void* ctx = m->ctx;
				wc_unlock_irq(daif);
				wc_start_fill(idx, &ops, ctx);
				if (err)
					*err = WCACHE_ERR_AGAIN;
				return NULL;
			}
		}
		wc_unlock_irq(daif);
	}
	if (err)
		*err = e;
	return va;
}

int AuWeightCacheTryPin(int handle, uint64_t chunk) {
	if (!wc_online)
		return WCACHE_ERR_DISABLED;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	WcModel* m = wc_model_locked(handle, &slot);
	if (!m || chunk >= m->chunks) {
		wc_unlock_irq(daif);
		return WCACHE_ERR_INVALID;
	}
	int32_t idx = wc_hash_find(slot, chunk);
	if (idx != WC_NONE) {
		WcFrame* f = &frames[idx];
		int r = WCACHE_ERR_AGAIN;
		if (f->state == WC_VALID) {
			if (f->pins == 0 && pinned_count >= pin_limit) {
				r = WCACHE_ERR_PIN_LIMIT;
			} else {
				if (f->pins++ == 0)
					pinned_count++;
				wc_lru_remove(idx);
				r = WCACHE_OK;
			}
		}
		wc_unlock_irq(daif);
		return r;
	}
	counters.misses++;
	idx = wc_claim_locked(m, slot, chunk, 0);
	if (idx == WC_NONE) {
		wc_unlock_irq(daif);
		return WCACHE_ERR_BUSY;
	}
	AuWeightCacheBackend ops = m->ops;
	void* ctx = m->ctx;
	wc_unlock_irq(daif);
	wc_start_fill(idx, &ops, ctx);
	return WCACHE_ERR_AGAIN;
}

int AuWeightCacheRelease(int handle, uint64_t chunk) {
	if (!wc_online)
		return WCACHE_ERR_DISABLED;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	int r = WCACHE_ERR_INVALID;
	if (wc_model_locked(handle, &slot)) {
		int32_t idx = wc_hash_find(slot, chunk);
		if (idx != WC_NONE && frames[idx].refs) {
			wc_put_locked(idx);
			r = WCACHE_OK;
		}
	}
	wc_unlock_irq(daif);
	return r;
}

int AuWeightCachePin(int handle, uint64_t offset, uint64_t length) {
	uint64_t first, last;
	int r = wc_range(handle, offset, length, &first, &last);
	if (r != WCACHE_OK)
		return r;
	uint64_t c;
	for (c = first; c <= last; ++c) {
		int32_t idx = wc_get(handle, c, &r);
		if (idx == WC_NONE)
			break;
		uint64_t daif = wc_lock_irq();
		WcFrame* f = &frames[idx];
		if (f->pins == 0 && pinned_count >= pin_limit) {
			wc_put_locked(idx);
			wc_unlock_irq(daif);
			r = WCACHE_ERR_PIN_LIMIT;
			break;
		}
		if (f->pins++ == 0)
			pinned_count++;
		wc_put_locked(idx);
		wc_unlock_irq(daif);
	}
	if (r != WCACHE_OK && c > first)
		wc_unpin_chunks(handle, first, c - 1);
	return r;
}

int AuWeightCacheUnpin(int handle, uint64_t offset, uint64_t length) {
	uint64_t first, last;
	int r = wc_range(handle, offset, length, &first, &last);
	if (r != WCACHE_OK)
		return r;
	wc_unpin_chunks(handle, first, last);
	return WCACHE_OK;
}

int AuWeightCachePrefetch(int handle, uint64_t offset, uint64_t length) {
	uint64_t first, last;
	int r = wc_range(handle, offset, length, &first, &last);
	if (r != WCACHE_OK)
		return r;
	for (uint64_t c = first; c <= last; ++c) {
		uint64_t daif = wc_lock_irq();
		uint32_t slot;
		WcModel* m = wc_model_locked(handle, &slot);
		if (!m) {
			wc_unlock_irq(daif);
			return WCACHE_ERR_INVALID;
		}
		int32_t idx = wc_hash_find(slot, c);
		if (idx != WC_NONE) {
			/* already there or on its way: just make it recent */
			if (frames[idx].on_lru) {
				wc_lru_remove(idx);
				wc_lru_push_head(idx);
			}
			wc_unlock_irq(daif);
			continue;
		}
		/* no reference: the frame turns evictable (most recent) as soon as
		 * its load finishes. An asynchronous backend returns at once */
		idx = wc_claim_locked(m, slot, c, 0);
		if (idx == WC_NONE) {
			wc_unlock_irq(daif);
			return WCACHE_ERR_BUSY;
		}
		counters.prefetches++;
		AuWeightCacheBackend ops = m->ops;
		void* ctx = m->ctx;
		wc_unlock_irq(daif);
		wc_start_fill(idx, &ops, ctx);
	}
	return WCACHE_OK;
}

int AuWeightCacheDropModel(int handle) {
	if (!wc_online)
		return WCACHE_ERR_DISABLED;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	WcModel* m = wc_model_locked(handle, &slot);
	if (!m) {
		wc_unlock_irq(daif);
		return WCACHE_ERR_INVALID;
	}
	int dropped = 0;
	for (uint32_t i = 0; i < frame_count; ++i) {
		WcFrame* f = &frames[i];
		/* only idle frames: on the LRU list means no pin and no reader */
		if (f->state != WC_VALID || f->slot != slot || !f->on_lru || f->refs || f->pins)
			continue;
		wc_lru_remove((int32_t)i);
		wc_hash_remove((int32_t)i);
		m->resident--;
		wc_free_push((int32_t)i);
		dropped++;
	}
	wc_unlock_irq(daif);
	/* the RAM itself goes back: other programs can use it until a model
	 * needs the frames again */
	uint64_t freed = wc_shrink();
	if (dropped || freed)
		UARTDebugOut("[wcache]: dropped %d chunks, %d MiB given back to the system (%d of %d MiB kept)\r\n",
			(uint64_t)dropped, freed >> 20, ((uint64_t)backed_groups * WC_GROUP_BYTES) >> 20, capacity_bytes >> 20);
	return dropped;
}

int AuWeightCacheHintCold(int handle, uint64_t offset, uint64_t length) {
	uint64_t first, last;
	int r = wc_range(handle, offset, length, &first, &last);
	if (r != WCACHE_OK)
		return r;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	if (wc_model_locked(handle, &slot)) {
		/* walk backwards so the range keeps its order at the tail:
		 * the first chunk of the range ends up evicted first */
		for (uint64_t c = last + 1; c-- > first;) {
			int32_t idx = wc_hash_find(slot, c);
			if (idx == WC_NONE || !frames[idx].on_lru)
				continue;
			wc_lru_remove(idx);
			wc_lru_push_tail(idx);
			counters.cold_hints++;
		}
	}
	wc_unlock_irq(daif);
	return WCACHE_OK;
}

uint64_t AuWeightCacheChunkPhys(int handle, uint64_t chunk) {
	if (!wc_online)
		return 0;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	uint64_t phys = 0;
	if (wc_model_locked(handle, &slot)) {
		int32_t idx = wc_hash_find(slot, chunk);
		if (idx != WC_NONE && frames[idx].state == WC_VALID)
			phys = frames[idx].phys;
	}
	wc_unlock_irq(daif);
	return phys;
}

int AuWeightCacheChunkState(int handle, uint64_t chunk) {
	if (!wc_online)
		return WCACHE_ERR_DISABLED;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	int r = WCACHE_ERR_INVALID;
	WcModel* m = wc_model_locked(handle, &slot);
	if (m && chunk < m->chunks) {
		int32_t idx = wc_hash_find(slot, chunk);
		r = idx == WC_NONE ? WCACHE_CHUNK_ABSENT :
			frames[idx].state == WC_VALID ? WCACHE_CHUNK_RESIDENT : WCACHE_CHUNK_LOADING;
	}
	wc_unlock_irq(daif);
	return r;
}

bool AuWeightCacheIsResident(int handle, uint64_t chunk) {
	if (!wc_online)
		return false;
	uint64_t daif = wc_lock_irq();
	uint32_t slot;
	bool resident = false;
	if (wc_model_locked(handle, &slot)) {
		int32_t idx = wc_hash_find(slot, chunk);
		resident = idx != WC_NONE && frames[idx].state == WC_VALID;
	}
	wc_unlock_irq(daif);
	return resident;
}

void AuWeightCacheGetStats(AuWeightCacheStats* out) {
	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (!wc_online)
		return;
	uint64_t daif = wc_lock_irq();
	*out = counters;
	out->capacity_bytes = capacity_bytes;
	out->frame_size = WC_FRAME_SIZE;
	out->total_frames = frame_count;
	out->free_frames = free_count;
	out->lru_frames = lru_count;
	out->pinned_frames = pinned_count;
	out->pin_limit = pin_limit;
	out->models = model_count;
	out->backed_frames = backed_groups * WC_GROUP_FRAMES;
	out->backed_bytes = (uint64_t)backed_groups * WC_GROUP_BYTES;
	out->shrunk_groups = shrunk_groups;
	out->grown_groups = grown_groups;
	for (uint32_t i = 0; i < frame_count; ++i)
		if (frames[i].refs)
			out->held_frames++;
	wc_unlock_irq(daif);
}

void AuWeightCacheDumpStats(void) {
	if (!wc_online) {
		UARTDebugOut("[wcache]: disabled (general purpose kernel)\r\n");
		return;
	}
	AuWeightCacheStats s;
	AuWeightCacheGetStats(&s);
	/* at most 7 values per call: the MSVC print path only sees x1-x7 */
	UARTDebugOut("[wcache]: %d KiB, %d frames of %d KiB, %d models\r\n",
		s.capacity_bytes >> 10, (uint64_t)s.total_frames, s.frame_size >> 10, (uint64_t)s.models);
	UARTDebugOut("[wcache]: frames free=%d lru=%d pinned=%d held=%d\r\n",
		(uint64_t)s.free_frames, (uint64_t)s.lru_frames, (uint64_t)s.pinned_frames,
		(uint64_t)s.held_frames);
	UARTDebugOut("[wcache]: hits=%d misses=%d installs=%d evictions=%d\r\n",
		s.hits, s.misses, s.installs, s.evictions);
	UARTDebugOut("[wcache]: errors=%d waits=%d busy=%d loaded=%d KiB\r\n",
		s.load_errors, s.load_waits, s.no_frame, s.bytes_loaded >> 10);
}

/* ---- consistency check (self test) ---- */

/* lock held. Every frame is in exactly one place, and the counts agree. */
static bool wc_validate_locked(void) {
	uint32_t n = 0;
	for (int32_t i = free_list; i != WC_NONE; i = frames[i].next) {
		if (frames[i].state != WC_FREE || ++n > frame_count)
			return false;
	}
	if (n != free_count)
		return false;
	n = 0;
	for (int32_t i = lru_head; i != WC_NONE; i = frames[i].next) {
		WcFrame* f = &frames[i];
		if (f->state != WC_VALID || f->refs || f->pins || !f->on_lru || ++n > frame_count)
			return false;
	}
	if (n != lru_count)
		return false;
	uint32_t pinned = 0, hashed = 0, live = 0, absent = 0;
	for (uint32_t i = 0; i < frame_count; ++i) {
		WcFrame* f = &frames[i];
		if ((f->state == WC_ABSENT) != !group_phys[i / WC_GROUP_FRAMES])
			return false;
		if (f->state == WC_ABSENT)
			absent++;
		if (f->pins)
			pinned++;
		if (f->state == WC_VALID || f->state == WC_LOADING) {
			live++;
			if (wc_hash_find(f->slot, f->chunk) != (int32_t)i)
				return false;
			if (f->state == WC_VALID && !f->refs && !f->pins && !f->on_lru)
				return false;
		}
	}
	for (uint32_t b = 0; b <= bucket_mask; ++b)
		for (int32_t i = buckets[b]; i != WC_NONE; i = frames[i].hnext)
			if (++hashed > frame_count)
				return false;
	return pinned == pinned_count && hashed == live &&
		absent == (group_count - backed_groups) * WC_GROUP_FRAMES;
}

/* ---- boot self test: a synthetic model larger than the cache ---- */

typedef struct WcTestModel { uint64_t tag; uint64_t bad_chunk; uint64_t reads; } WcTestModel;

static inline uint64_t wc_stamp(uint64_t tag, uint64_t chunk, uint64_t which) {
	return (tag * 0x100000001B3ULL) ^ (chunk << 8) ^ which ^ 0x5745494748545321ULL;
}

static int wc_test_read(void* ctx, uint64_t chunk, uint64_t offset, void* dst, uint32_t len) {
	WcTestModel* t = (WcTestModel*)ctx;
	t->reads++;
	if (chunk == t->bad_chunk || offset != chunk * WC_FRAME_SIZE || len < 16)
		return WCACHE_ERR_IO;
	/* stamp the ends only: the test checks routing, not bandwidth */
	uint64_t* w = (uint64_t*)dst;
	w[0] = wc_stamp(t->tag, chunk, 0);
	w[len / 8 - 1] = wc_stamp(t->tag, chunk, 1);
	return WCACHE_OK;
}

static bool wc_test_check(int h, WcTestModel* t, uint64_t chunk, uint32_t expect_len) {
	uint32_t len = 0;
	int err;
	uint64_t* w = (uint64_t*)AuWeightCacheAcquire(h, chunk, &len, &err);
	if (!w)
		return false;
	bool ok = len == expect_len && w[0] == wc_stamp(t->tag, chunk, 0) &&
		w[len / 8 - 1] == wc_stamp(t->tag, chunk, 1);
	if (len < WC_FRAME_SIZE)
		ok = ok && ((uint8_t*)w)[WC_FRAME_SIZE - 1] == 0;
	AuWeightCacheRelease(h, chunk);
	return ok;
}

static bool wc_test_valid(void) {
	uint64_t daif = wc_lock_irq();
	bool ok = wc_validate_locked();
	wc_unlock_irq(daif);
	return ok;
}

#define WC_CHECK(cond, what) do { \
	if (!(cond)) { UARTDebugOut("[wcache]: self test FAILED: %s\r\n", what); failed = true; goto done; } \
} while (0)

static void wc_self_test(void) {
	const uint32_t F = frame_count;
	if (F < 8) {
		UARTDebugOut("[wcache]: self test skipped (%d frames, needs 8)\r\n", (uint64_t)F);
		return;
	}
	bool failed = false;
	static WcTestModel t;
	t.tag = 0x11A;
	t.bad_chunk = UINT64_MAX;
	t.reads = 0;
	AuWeightCacheBackend ops = { wc_test_read, NULL, NULL };
	/* F + 4 full chunks plus a half chunk: the model doesn't fit */
	const uint64_t chunks = (uint64_t)F + 5;
	const uint64_t size = (chunks - 1) * WC_FRAME_SIZE + WC_FRAME_SIZE / 2;
	const uint64_t lastc = chunks - 1;
	AuWeightCacheStats before, after;
	AuWeightCacheGetStats(&before);

	int h = AuWeightCacheRegisterModel(&ops, &t, size);
	WC_CHECK(h > 0, "register");

	/* pin the two "always hot" tensors: first chunk and the tail chunk */
	WC_CHECK(AuWeightCachePin(h, 0, 1) == WCACHE_OK, "pin first");
	WC_CHECK(AuWeightCachePin(h, lastc * WC_FRAME_SIZE, WC_FRAME_SIZE / 2) == WCACHE_OK, "pin last");

	/* stream every chunk once, verifying contents and the short tail */
	for (uint64_t c = 0; c < chunks; ++c)
		WC_CHECK(wc_test_check(h, &t, c, c == lastc ? (uint32_t)(WC_FRAME_SIZE / 2) : (uint32_t)WC_FRAME_SIZE),
			"chunk contents");
	WC_CHECK(AuWeightCacheIsResident(h, 0) && AuWeightCacheIsResident(h, lastc), "pins survive streaming");
	WC_CHECK(!AuWeightCacheIsResident(h, 1) && !AuWeightCacheIsResident(h, 3), "LRU evicted the oldest");
	WC_CHECK(wc_test_valid(), "consistency after streaming");

	/* cold hint: 1 and 2 become MRU, then 2 is marked cold and must be
	 * the next victim while 1 stays */
	WC_CHECK(AuWeightCachePrefetch(h, 1 * WC_FRAME_SIZE, 2 * WC_FRAME_SIZE) == WCACHE_OK, "prefetch");
	WC_CHECK(AuWeightCacheHintCold(h, 2 * WC_FRAME_SIZE, 1) == WCACHE_OK, "cold hint");
	WC_CHECK(wc_test_check(h, &t, 3, (uint32_t)WC_FRAME_SIZE), "reload after cold hint");
	WC_CHECK(!AuWeightCacheIsResident(h, 2) && AuWeightCacheIsResident(h, 1), "cold chunk evicted first");

	/* a held frame is not evictable: hold chunk 1, stream past it */
	WC_CHECK(AuWeightCacheAcquire(h, 1, NULL, NULL) != NULL, "hold");
	for (uint64_t c = 4; c < lastc; ++c)
		WC_CHECK(wc_test_check(h, &t, c, (uint32_t)WC_FRAME_SIZE), "stream while holding");
	WC_CHECK(AuWeightCacheIsResident(h, 1), "held chunk survives");
	WC_CHECK(AuWeightCacheUnregisterModel(h) == WCACHE_ERR_BUSY, "unregister refuses while held");
	WC_CHECK(AuWeightCacheRelease(h, 1) == WCACHE_OK, "release");

	/* pinning the whole model must hit the limit and roll back */
	WC_CHECK(AuWeightCachePin(h, 0, size) == WCACHE_ERR_PIN_LIMIT, "pin limit");
	{
		AuWeightCacheStats s;
		AuWeightCacheGetStats(&s);
		WC_CHECK(s.pinned_frames == 2, "pin rollback");
	}

	/* a failing backend read frees the frame and reports IO. The model is
	 * larger than the cache, so some chunk is not resident */
	t.bad_chunk = UINT64_MAX;
	for (uint64_t c = 1; c < lastc && t.bad_chunk == UINT64_MAX; ++c)
		if (!AuWeightCacheIsResident(h, c))
			t.bad_chunk = c;
	WC_CHECK(t.bad_chunk != UINT64_MAX, "find a non resident chunk");
	{
		int err = WCACHE_OK;
		uint64_t bad = t.bad_chunk;
		wc_quiet_errors = true;
		void* va = AuWeightCacheAcquire(h, bad, NULL, &err);
		wc_quiet_errors = false;
		WC_CHECK(va == NULL && err == WCACHE_ERR_IO, "load error reported");
		WC_CHECK(!AuWeightCacheIsResident(h, bad), "failed chunk not resident");
	}
	t.bad_chunk = UINT64_MAX;
	WC_CHECK(wc_test_valid(), "consistency after load error");

	/* bad handles and ranges */
	WC_CHECK(AuWeightCacheAcquire(h, chunks, NULL, NULL) == NULL, "chunk out of range");
	WC_CHECK(AuWeightCachePin(h, size, 1) == WCACHE_ERR_INVALID, "range out of model");
	WC_CHECK(AuWeightCacheAcquire(h + 16, 0, NULL, NULL) == NULL, "stale handle");

	WC_CHECK(AuWeightCacheUnpin(h, 0, size) == WCACHE_OK, "unpin");
	WC_CHECK(AuWeightCacheUnregisterModel(h) == WCACHE_OK, "unregister");
	WC_CHECK(AuWeightCacheAcquire(h, 0, NULL, NULL) == NULL, "handle dead after unregister");
	AuWeightCacheGetStats(&after);
	WC_CHECK(after.free_frames == F && after.lru_frames == 0 && after.pinned_frames == 0 &&
		after.held_frames == 0 && after.models == 0, "all frames back on the free list");
	WC_CHECK(after.evictions - before.evictions >= chunks - F, "evictions counted");
	WC_CHECK(wc_test_valid(), "final consistency");

	/* shrink: every group back to the buddy, then a miss takes one back */
	{
		AuPmmStats p0, p1;
		AuPmmngrGetStats(&p0);
		uint64_t freed = wc_shrink();
		AuPmmngrGetStats(&p1);
		WC_CHECK(freed == capacity_bytes && backed_groups == 0, "shrink gives every group back");
		WC_CHECK((p1.free_pages - p0.free_pages) << WC_PAGE_SHIFT == capacity_bytes, "shrink frees the RAM");
		WC_CHECK(wc_test_valid(), "consistency after shrink");
		int h2 = AuWeightCacheRegisterModel(&ops, &t, 2 * WC_FRAME_SIZE);
		WC_CHECK(h2 > 0, "register after shrink");
		WC_CHECK(wc_test_check(h2, &t, 1, (uint32_t)WC_FRAME_SIZE), "a miss grows the cache");
		WC_CHECK(backed_groups == 1 && AuWeightCacheChunkPhys(h2, 1) == group_phys[0] + WC_FRAME_SIZE,
			"chunk c lands in frame c of its grown group");
		WC_CHECK(AuWeightCacheUnregisterModel(h2) == WCACHE_OK, "unregister after grow");
		uint64_t daif = wc_lock_irq();
		while (wc_grow_any_locked())
			;
		wc_unlock_irq(daif);
		WC_CHECK(backed_groups == group_count && free_count == F, "grow back to the boot size");
		WC_CHECK(wc_test_valid(), "consistency after grow");
	}
done:
	if (failed) {
		AuWeightCacheDumpStats();
		return;
	}
	UARTDebugOut("[wcache]: self test passed (%d backend reads, %d evictions)\r\n",
		t.reads, after.evictions - before.evictions);
	/* leave the counters clean for real users */
	memset(&counters, 0, sizeof(counters));
}

/* ---- init ---- */

void AuWeightCacheInitialize(void) {
	if (wc_online)
		return;
	UARTDebugOut("[wcache]: LLM kernel: reserving %d MiB weight cache, %d KiB frames\r\n",
		(uint64_t)(__XENEVA_WEIGHT_CACHE_MB__), (uint64_t)(__XENEVA_WEIGHT_CACHE_FRAME_KB__));

	/* carve the pool: aligned 2 MiB groups (the buddy's own block size, so
	 * each one can go back on its own later) */
	uint64_t want_groups = WC_REQUEST_BYTES / WC_GROUP_BYTES;
	uint64_t* phys_list = (uint64_t*)kmalloc((size_t)(want_groups ? want_groups : 1) * sizeof(uint64_t));
	uint64_t got_pages = 0, want_pages = want_groups * WC_GROUP_PAGES;
	while (phys_list && group_count < want_groups) {
		uint64_t phys = AuPmmngrAllocPagesForOwner(WC_GROUP_PAGES, WC_GROUP_PAGES, 0,
			AURORA_PAGE_KERNEL, PMM_OWNER_WEIGHT_CACHE);
		if (phys == PMM_INVALID_PHYS)
			break;
		phys_list[group_count++] = phys;
		got_pages += WC_GROUP_PAGES;
	}
	group_phys = phys_list;
	backed_groups = group_count;
	if (!got_pages) {
		UARTDebugOut("[wcache]: no memory for the weight cache, LLM support disabled\r\n");
		return;
	}
	if (got_pages < want_pages)
		UARTDebugOut("[wcache]: only %d of %d KiB available\r\n",
			got_pages << (WC_PAGE_SHIFT - 10), want_pages << (WC_PAGE_SHIFT - 10));

	frame_count = (uint32_t)(got_pages / WC_FRAME_PAGES);
	uint32_t nbuckets = 1;
	while (nbuckets < frame_count * 2)
		nbuckets <<= 1;
	frames = (WcFrame*)kmalloc(frame_count * sizeof(WcFrame));
	buckets = (int32_t*)kmalloc(nbuckets * sizeof(int32_t));
	wc_lock = AuCreateSpinlock(false);
	if (!frames || !buckets || !wc_lock) {
		/* the carve-out stays reserved; this only happens if the heap is
		 * already exhausted at boot, which nothing survives anyway */
		UARTDebugOut("[wcache]: metadata allocation failed, LLM support disabled\r\n");
		return;
	}
	bucket_mask = nbuckets - 1;
	for (uint32_t b = 0; b < nbuckets; ++b)
		buckets[b] = WC_NONE;
	memset(frames, 0, frame_count * sizeof(WcFrame));
	memset(models, 0, sizeof(models));
	free_list = lru_head = lru_tail = WC_NONE;
	free_count = lru_count = pinned_count = model_count = 0;

	/* build the free list back to front so frames come out in index order */
	uint32_t idx = frame_count;
	for (uint32_t g = group_count; g-- > 0;) {
		for (uint32_t k = WC_GROUP_FRAMES; k-- > 0;) {
			WcFrame* f = &frames[--idx];
			f->phys = group_phys[g] + (uint64_t)k * WC_FRAME_SIZE;
			f->virt = (uint8_t*)P2V(f->phys);
			f->hnext = WC_NONE;
			wc_free_push((int32_t)idx);
		}
	}
	capacity_bytes = (uint64_t)frame_count * WC_FRAME_SIZE;
	pin_limit = (uint32_t)(((uint64_t)frame_count * WCACHE_PIN_LIMIT_PERCENT) / 100);
	wc_online = true;

	UARTDebugOut("[wcache]: online, %d frames in %d groups of 2 MiB (%d KiB), pin limit %d frames\r\n",
		(uint64_t)frame_count, (uint64_t)group_count, capacity_bytes >> 10, (uint64_t)pin_limit);
	wc_self_test();
}

#else /* !__XENEVA_LLM__ : general purpose kernel, no weight cache */

void AuWeightCacheInitialize(void) { }
bool AuWeightCacheEnabled(void) { return false; }
uint64_t AuWeightCacheFrameSize(void) { return 0; }

int AuWeightCacheRegisterModel(const AuWeightCacheBackend* backend, void* ctx, uint64_t size_bytes) {
	(void)backend; (void)ctx; (void)size_bytes;
	return WCACHE_ERR_DISABLED;
}

int AuWeightCacheUnregisterModel(int model) { (void)model; return WCACHE_ERR_DISABLED; }

void* AuWeightCacheAcquire(int model, uint64_t chunk, uint32_t* valid_bytes, int* err) {
	(void)model; (void)chunk; (void)valid_bytes;
	if (err)
		*err = WCACHE_ERR_DISABLED;
	return NULL;
}

int AuWeightCacheRelease(int model, uint64_t chunk) { (void)model; (void)chunk; return WCACHE_ERR_DISABLED; }

void* AuWeightCacheTryAcquire(int model, uint64_t chunk, uint32_t* valid_bytes, int* err) {
	(void)model; (void)chunk; (void)valid_bytes;
	if (err)
		*err = WCACHE_ERR_DISABLED;
	return NULL;
}

int AuWeightCacheTryPin(int model, uint64_t chunk) { (void)model; (void)chunk; return WCACHE_ERR_DISABLED; }

void AuWeightCacheLoadDone(uint64_t token, int status) { (void)token; (void)status; }

int AuWeightCachePin(int model, uint64_t offset, uint64_t length) {
	(void)model; (void)offset; (void)length;
	return WCACHE_ERR_DISABLED;
}

int AuWeightCacheUnpin(int model, uint64_t offset, uint64_t length) {
	(void)model; (void)offset; (void)length;
	return WCACHE_ERR_DISABLED;
}

int AuWeightCachePrefetch(int model, uint64_t offset, uint64_t length) {
	(void)model; (void)offset; (void)length;
	return WCACHE_ERR_DISABLED;
}

int AuWeightCacheHintCold(int model, uint64_t offset, uint64_t length) {
	(void)model; (void)offset; (void)length;
	return WCACHE_ERR_DISABLED;
}

int AuWeightCacheDropModel(int model) { (void)model; return WCACHE_ERR_DISABLED; }

bool AuWeightCacheIsResident(int model, uint64_t chunk) { (void)model; (void)chunk; return false; }

int AuWeightCacheChunkState(int model, uint64_t chunk) { (void)model; (void)chunk; return WCACHE_ERR_DISABLED; }
uint64_t AuWeightCacheChunkPhys(int model, uint64_t chunk) { (void)model; (void)chunk; return 0; }

void AuWeightCacheGetStats(AuWeightCacheStats* stats) {
	if (stats)
		memset(stats, 0, sizeof(*stats));
}

void AuWeightCacheDumpStats(void) { }

#endif
