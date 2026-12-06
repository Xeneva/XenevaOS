/*
 * memtest -- the kernel mechanisms Android's runtime (ART) leans on, under
 * load, each checked for exact results:
 *
 *  1. async signals: a worker keeps integer and NEON values in registers
 *     while another thread tgkill()s it; every register must survive.
 *  2. fault + resume: ART's implicit suspend check. A worker loads through
 *     a pointer another thread sets to NULL; the SIGSEGV handler resumes it
 *     past the load (as ART resumes compiled code); register state checked.
 *  3. first touch: threads fault in fresh pages of one mapping at once,
 *     each page's contents checked.
 *  4. release: madvise(DONTNEED) pages read back zero, untouched ones keep
 *     their data; mprotect NONE/RW cycles keep data.
 *
 * Prints "memtest: N/N passed".
 */

#define _GNU_SOURCE
#include <arm_neon.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <poll.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static int passed, total;

static void check(const char* what, int ok) {
	total++;
	if (ok)
		passed++;
	printf("memtest: %-46s %s\n", what, ok ? "ok" : "FAILED");
	fflush(stdout);
}

static pid_t gettid_(void) {
	return (pid_t)syscall(SYS_gettid);
}

/* ---- 1. async signals ---- */

static atomic_int sig_count;
static atomic_int stop_flag;
static atomic_int worker_tid;

static void on_usr1(int sig) {
	(void)sig;
	/* clobber what a handler may: caller-saved integer and vector regs */
	volatile float32x4_t junk = vdupq_n_f32(123.0f);
	(void)junk;
	atomic_fetch_add(&sig_count, 1);
}

/* the worker: sums kept in registers across a long loop; compared with
 * the closed form */
static void* async_worker(void* arg) {
	(void)arg;
	worker_tid = gettid_();
	uint64_t a = 0, b = 0, c = 0;
	float32x4_t v = vdupq_n_f32(0.0f), inc = {1.0f, 2.0f, 3.0f, 4.0f};
	const uint64_t N = 4000000;
	for (uint64_t i = 1; i <= N; i++) {
		a += i;
		b ^= i * 0x9E3779B97F4A7C15ull;
		c += (i & 7);
		if ((i & 0xffff) == 0)
			v = vaddq_f32(v, inc); /* every 65536: N / 65536 = 61 times */
	}
	uint64_t eb = 0, ec = 0;
	for (uint64_t i = 1; i <= N; i++) {
		eb ^= i * 0x9E3779B97F4A7C15ull;
		ec += (i & 7);
	}
	float k = (float)(N / 65536);
	int ok = a == N * (N + 1) / 2 && b == eb && c == ec && vgetq_lane_f32(v, 0) == k * 1.0f &&
			 vgetq_lane_f32(v, 1) == k * 2.0f && vgetq_lane_f32(v, 2) == k * 3.0f && vgetq_lane_f32(v, 3) == k * 4.0f;
	stop_flag = 1;
	return (void*)(intptr_t)ok;
}

static void test_async(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_usr1;
	sigaction(SIGUSR1, &sa, NULL);
	stop_flag = 0;
	worker_tid = 0;
	pthread_t t;
	pthread_create(&t, NULL, async_worker, NULL);
	while (!worker_tid)
		sched_yield();
	int sent = 0;
	while (!stop_flag) {
		syscall(SYS_tgkill, getpid(), worker_tid, SIGUSR1);
		sent++;
		usleep(200);
	}
	void* r;
	pthread_join(t, &r);
	printf("memtest: async: %d signals sent, %d handled\n", sent, (int)sig_count);
	check("registers survive async signals", r != NULL && sig_count > 0);
}

/* ---- 2. fault + resume (ART's suspend check) ---- */

static uintptr_t trigger_slot;			  /* points at itself while no suspend is asked */
static uintptr_t* volatile trigger_ptr; /* what the worker loads through */
static atomic_int suspends;

static void on_segv(int sig, siginfo_t* si, void* ctx) {
	(void)sig;
	ucontext_t* uc = (ucontext_t*)ctx;
	if ((uintptr_t)si->si_addr >= 4096) {
		/* not ours: die */
		signal(SIGSEGV, SIG_DFL);
		return;
	}
	/* ldr x21, [x21] faulted with x21 == 0: like ART, give x21 the live
	 * trigger again and resume after the load */
	atomic_fetch_add(&suspends, 1);
	uc->uc_mcontext.regs[21] = (uint64_t)&trigger_slot;
	uc->uc_mcontext.pc += 4;
}

static void* suspend_worker(void* arg) {
	(void)arg;
	uint64_t a = 0, b = 1, c = 0;
	float64x2_t v = vdupq_n_f64(0.0);
	const uint64_t N = 3000000;
	register uint64_t x21 __asm__("x21") = (uint64_t)&trigger_slot;
	for (uint64_t i = 1; i <= N; i++) {
		a += i * 3;
		b = b * 6364136223846793005ull + 1442695040888963407ull;
		c += i >> 3;
		v = vaddq_f64(v, vdupq_n_f64(0.5));
		/* the suspend check: reload the trigger (another thread NULLs it) */
		if ((i & 0x3ff) == 0) {
			x21 = (uint64_t)trigger_ptr;
			__asm__ volatile("ldr %0, [%0]" : "+r"(x21)::"memory");
		}
	}
	uint64_t eb = 1, ec = 0;
	for (uint64_t i = 1; i <= N; i++) {
		eb = eb * 6364136223846793005ull + 1442695040888963407ull;
		ec += i >> 3;
	}
	int ok = a == 3 * (N * (N + 1) / 2) && b == eb && c == ec && vgetq_lane_f64(v, 0) == N * 0.5 &&
			 vgetq_lane_f64(v, 1) == N * 0.5;
	stop_flag = 1;
	return (void*)(intptr_t)ok;
}

static void test_suspend(void) {
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_segv;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGSEGV, &sa, NULL);
	trigger_slot = (uintptr_t)&trigger_slot;
	trigger_ptr = &trigger_slot;
	stop_flag = 0;
	pthread_t t;
	pthread_create(&t, NULL, suspend_worker, NULL);
	int asked = 0;
	while (!stop_flag) {
		trigger_ptr = NULL; /* "suspend": the next check faults */
		usleep(300);
		trigger_ptr = &trigger_slot;
		usleep(300);
		asked++;
	}
	void* r;
	pthread_join(t, &r);
	printf("memtest: suspend: %d requests, %d faults resumed\n", asked, (int)suspends);
	check("registers survive fault + resume", r != NULL && suspends > 0);
}

/* ---- 3. concurrent first touch ---- */

#define TOUCH_PAGES 2048
#define TOUCH_THREADS 4
static uint8_t* touch_area;

static void* toucher(void* arg) {
	int id = (int)(intptr_t)arg;
	/* interleaved pages, and every thread also writes one word into its
	 * neighbours' pages (faults racing on the same page) */
	for (int p = 0; p < TOUCH_PAGES; p++) {
		uint32_t* w = (uint32_t*)(touch_area + (size_t)p * 4096);
		w[16 + id] = 0xA5000000u | ((uint32_t)p << 4) | (uint32_t)id;
		if (p % TOUCH_THREADS == id)
			for (int k = 64; k < 1024; k++)
				w[k] = (uint32_t)(p * 1024 + k);
	}
	return NULL;
}

static void test_touch(void) {
	touch_area = mmap(NULL, (size_t)TOUCH_PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	pthread_t t[TOUCH_THREADS];
	for (int i = 0; i < TOUCH_THREADS; i++)
		pthread_create(&t[i], NULL, toucher, (void*)(intptr_t)i);
	for (int i = 0; i < TOUCH_THREADS; i++)
		pthread_join(t[i], NULL);
	int bad = 0;
	for (int p = 0; p < TOUCH_PAGES && bad < 5; p++) {
		uint32_t* w = (uint32_t*)(touch_area + (size_t)p * 4096);
		for (int id = 0; id < TOUCH_THREADS; id++)
			if (w[16 + id] != (0xA5000000u | ((uint32_t)p << 4) | (uint32_t)id)) {
				printf("memtest: page %d word of thread %d lost (%08x)\n", p, id, w[16 + id]);
				bad++;
			}
		for (int k = 64; k < 1024; k++)
			if (w[k] != (uint32_t)(p * 1024 + k)) {
				printf("memtest: page %d word %d lost (%08x)\n", p, k, w[k]);
				bad++;
				break;
			}
	}
	check("concurrent first touch keeps every write", bad == 0);
	munmap(touch_area, (size_t)TOUCH_PAGES * 4096);
}

/* ---- 4. release and protection ---- */

static void test_release(void) {
	const int pages = 256;
	uint8_t* m = mmap(NULL, (size_t)pages * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int ok = 1;
	for (int round = 0; round < 20 && ok; round++) {
		for (int p = 0; p < pages; p++)
			memset(m + (size_t)p * 4096, (p + round) & 0xff, 4096);
		/* release the odd pages */
		for (int p = 1; p < pages; p += 2)
			madvise(m + (size_t)p * 4096, 4096, MADV_DONTNEED);
		/* protect everything, then give it back */
		mprotect(m, (size_t)pages * 4096, PROT_NONE);
		mprotect(m, (size_t)pages * 4096, PROT_READ | PROT_WRITE);
		for (int p = 0; p < pages && ok; p++) {
			uint8_t want = (p & 1) ? 0 : (uint8_t)((p + round) & 0xff);
			uint8_t* pg = m + (size_t)p * 4096;
			for (int k = 0; k < 4096; k += 97)
				if (pg[k] != want) {
					printf("memtest: round %d page %d byte %d is %02x, not %02x\n", round, p, k, pg[k], want);
					ok = 0;
					break;
				}
		}
	}
	check("madvise zeroes, mprotect keeps", ok);
	munmap(m, (size_t)pages * 4096);
}

/* ---- 5. registers across blocking syscalls ----
 * q0..q31 and x19..x28 hold patterns; a syscall that sleeps (nanosleep,
 * ppoll with a timeout: the kernel's sleep / restart / resume path) runs;
 * every register must come back. Linux keeps all of them across a call. */

static uint8_t qin[32][16], qout[32][16];
static uint64_t xin[10], xout[10];

static long svc_check(long nr, long a0, long a1, long a2, long a3) {
	register long x8 __asm__("x8") = nr;
	register long x0 __asm__("x0") = a0;
	register long x1 __asm__("x1") = a1;
	register long x2 __asm__("x2") = a2;
	register long x3 __asm__("x3") = a3;
	__asm__ volatile(
		"stp x19, x20, [sp, #-16]!\n stp x21, x22, [sp, #-16]!\n stp x23, x24, [sp, #-16]!\n"
		"stp x25, x26, [sp, #-16]!\n stp x27, x28, [sp, #-16]!\n"
		"adrp x9, qin\n add x9, x9, :lo12:qin\n"
		"ldp q0, q1, [x9, #0]\n ldp q2, q3, [x9, #32]\n ldp q4, q5, [x9, #64]\n ldp q6, q7, [x9, #96]\n"
		"ldp q8, q9, [x9, #128]\n ldp q10, q11, [x9, #160]\n ldp q12, q13, [x9, #192]\n ldp q14, q15, [x9, #224]\n"
		"ldp q16, q17, [x9, #256]\n ldp q18, q19, [x9, #288]\n ldp q20, q21, [x9, #320]\n ldp q22, q23, [x9, #352]\n"
		"ldp q24, q25, [x9, #384]\n ldp q26, q27, [x9, #416]\n ldp q28, q29, [x9, #448]\n ldp q30, q31, [x9, #480]\n"
		"adrp x9, xin\n add x9, x9, :lo12:xin\n"
		"ldp x19, x20, [x9, #0]\n ldp x21, x22, [x9, #16]\n ldp x23, x24, [x9, #32]\n ldp x25, x26, [x9, #48]\n"
		"ldp x27, x28, [x9, #64]\n"
		"svc #0\n"
		"adrp x9, qout\n add x9, x9, :lo12:qout\n"
		"stp q0, q1, [x9, #0]\n stp q2, q3, [x9, #32]\n stp q4, q5, [x9, #64]\n stp q6, q7, [x9, #96]\n"
		"stp q8, q9, [x9, #128]\n stp q10, q11, [x9, #160]\n stp q12, q13, [x9, #192]\n stp q14, q15, [x9, #224]\n"
		"stp q16, q17, [x9, #256]\n stp q18, q19, [x9, #288]\n stp q20, q21, [x9, #320]\n stp q22, q23, [x9, #352]\n"
		"stp q24, q25, [x9, #384]\n stp q26, q27, [x9, #416]\n stp q28, q29, [x9, #448]\n stp q30, q31, [x9, #480]\n"
		"adrp x9, xout\n add x9, x9, :lo12:xout\n"
		"stp x19, x20, [x9, #0]\n stp x21, x22, [x9, #16]\n stp x23, x24, [x9, #32]\n stp x25, x26, [x9, #48]\n"
		"stp x27, x28, [x9, #64]\n"
		"ldp x27, x28, [sp], #16\n ldp x25, x26, [sp], #16\n ldp x23, x24, [sp], #16\n"
		"ldp x21, x22, [sp], #16\n ldp x19, x20, [sp], #16\n"
		: "+r"(x0)
		: "r"(x8), "r"(x1), "r"(x2), "r"(x3)
		: "x9", "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13",
		  "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28",
		  "v29", "v30", "v31");
	return x0;
}

static atomic_int busy_stop;

/* another thread keeps the CPU (and the FP unit) busy meanwhile */
static void* fp_busy(void* arg) {
	(void)arg;
	float32x4_t v = vdupq_n_f32(1.5f);
	while (!busy_stop)
		v = vmulq_f32(vaddq_f32(v, vdupq_n_f32(0.25f)), vdupq_n_f32(0.999f));
	return (void*)(intptr_t)(vgetq_lane_f32(v, 0) > 0);
}

static int regs_same(const char* what, int round) {
	if (memcmp(qin, qout, sizeof(qin)) == 0 && memcmp(xin, xout, sizeof(xin)) == 0)
		return 1;
	for (int i = 0; i < 32; i++)
		if (memcmp(qin[i], qout[i], 16)) {
			printf("memtest: %s round %d: q%d changed\n", what, round, i);
			break;
		}
	for (int i = 0; i < 10; i++)
		if (xin[i] != xout[i]) {
			printf("memtest: %s round %d: x%d changed\n", what, round, 19 + i);
			break;
		}
	return 0;
}

static void test_syscall_regs(void) {
	busy_stop = 0;
	pthread_t t;
	pthread_create(&t, NULL, fp_busy, NULL);
	int ok = 1;
	for (int round = 0; round < 200 && ok; round++) {
		for (int i = 0; i < 32; i++)
			for (int k = 0; k < 16; k++)
				qin[i][k] = (uint8_t)(i * 16 + k + round * 7);
		for (int i = 0; i < 10; i++)
			xin[i] = 0x1111111111111111ull * (uint64_t)(i + 1) + (uint64_t)round;
		struct timespec ts = {0, 300000}; /* 0.3 ms */
		long r;
		switch (round % 3) {
		case 0:
			r = svc_check(SYS_nanosleep, (long)&ts, 0, 0, 0);
			ok = regs_same("nanosleep", round);
			break;
		case 1: {
			int p[2];
			pipe(p);
			struct pollfd pf = {p[0], POLLIN, 0};
			r = svc_check(SYS_ppoll, (long)&pf, 1, (long)&ts, 0);
			ok = regs_same("ppoll", round);
			close(p[0]);
			close(p[1]);
			break;
		}
		default:
			r = svc_check(SYS_getpid, 0, 0, 0, 0);
			ok = regs_same("getpid", round);
			break;
		}
		(void)r;
	}
	busy_stop = 1;
	pthread_join(t, NULL);
	check("registers survive blocking syscalls", ok);
}

/* ---- 6. mapping bookkeeping ----
 * Thread stacks the way bionic makes them (a mapping, its lowest page
 * PROT_NONE as a guard), created and unmapped among other mappings and
 * madvise()d neighbours: a new mapping must never land on a live one, and
 * live data must stay. */

#define MAP_SLOTS 48
typedef struct {
	uint8_t* base;
	size_t len;
	uint32_t tag;
} MapSlot;

static int overlaps(MapSlot* m, uint8_t* b, size_t len) {
	for (int i = 0; i < MAP_SLOTS; i++)
		if (m[i].base && b < m[i].base + m[i].len && m[i].base < b + len)
			return i;
	return -1;
}

static int slot_ok(MapSlot* m) {
	/* the first word of every page after the guard holds the tag */
	for (size_t off = 4096; off < m->len; off += 4096)
		if (*(uint32_t*)(m->base + off) != m->tag + (uint32_t)off)
			return 0;
	return 1;
}

static void test_mappings(void) {
	MapSlot m[MAP_SLOTS];
	memset(m, 0, sizeof(m));
	uint32_t seed = 12345;
	int ok = 1;
	for (int round = 0; round < 3000 && ok; round++) {
		seed = seed * 1103515245u + 12345u;
		int i = (int)((seed >> 8) % MAP_SLOTS);
		if (m[i].base) {
			if (!slot_ok(&m[i])) {
				printf("memtest: mapping %d (%p) lost its data at round %d\n", i, m[i].base, round);
				ok = 0;
				break;
			}
			munmap(m[i].base, m[i].len);
			m[i].base = NULL;
			continue;
		}
		size_t pages = 2 + (seed >> 20) % 64;
		size_t len = pages * 4096;
		uint8_t* b = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (b == MAP_FAILED) {
			printf("memtest: mmap failed at round %d\n", round);
			ok = 0;
			break;
		}
		int o = overlaps(m, b, len);
		if (o >= 0) {
			printf("memtest: new mapping %p+%zx lands on live mapping %d (%p+%zx) at round %d\n", b, len, o,
				   m[o].base, m[o].len, round);
			ok = 0;
			break;
		}
		mprotect(b, 4096, PROT_NONE); /* the guard page */
		m[i].base = b;
		m[i].len = len;
		m[i].tag = seed & 0xfffff000u;
		for (size_t off = 4096; off < len; off += 4096)
			*(uint32_t*)(b + off) = m[i].tag + (uint32_t)off;
		/* a neighbour's scratch released, as allocators do */
		if ((seed & 7) == 0) {
			uint8_t* tmp = mmap(NULL, 8 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			memset(tmp, 0x5a, 8 * 4096);
			madvise(tmp, 8 * 4096, MADV_DONTNEED);
			munmap(tmp, 8 * 4096);
		}
	}
	for (int i = 0; i < MAP_SLOTS && ok; i++)
		if (m[i].base && !slot_ok(&m[i])) {
			printf("memtest: mapping %d lost its data at the end\n", i);
			ok = 0;
		}
	for (int i = 0; i < MAP_SLOTS; i++)
		if (m[i].base)
			munmap(m[i].base, m[i].len);
	check("mappings never overlap, keep their data", ok);
}

int main(void) {
	static uint8_t altstack[65536];
	stack_t ss = {.ss_sp = altstack, .ss_size = sizeof(altstack), .ss_flags = 0};
	sigaltstack(&ss, NULL);
	test_mappings();
	test_touch();
	test_release();
	test_async();
	test_suspend();
	test_syscall_regs();
	printf("memtest: %d/%d passed\n", passed, total);
	return passed == total ? 0 : 1;
}
