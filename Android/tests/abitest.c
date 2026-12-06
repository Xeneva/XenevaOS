/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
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
 * abitest -- what an Android (bionic) program needs from the kernel, one
 * check at a time. Built with the Android NDK as a static AArch64 Linux
 * executable (Android/tests/build.sh) and run by XenevaOS's Linux layer:
 * every line goes to stdout (the serial log), "[abitest] SUMMARY n/m".
 *
 * Milestone 1 of Android/README.md: bionic's own start-up (TLS, auxv,
 * the Scudo allocator's reserve-then-commit memory), threads, futexes,
 * time, files, directories, pipes, eventfd + epoll, signals, mmap /
 * mprotect / munmap, randomness.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>

static int passed, total;

static void check(const char* name, int ok, const char* detail) {
	total++;
	if (ok)
		passed++;
	printf("[abitest] %-22s %s%s%s\n", name, ok ? "ok" : "FAIL", detail && *detail ? "  " : "",
		   detail ? detail : "");
	fflush(stdout);
}

static int64_t now_ns(clockid_t c) {
	struct timespec ts;
	clock_gettime(c, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

/* ---- threads ---- */

static atomic_int counter;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long locked_counter;
static __thread int tls_value;

static void* worker(void* arg) {
	int id = (int)(intptr_t)arg;
	tls_value = id * 100;
	for (int i = 0; i < 10000; i++) {
		atomic_fetch_add(&counter, 1);
		pthread_mutex_lock(&lock);
		locked_counter++;
		pthread_mutex_unlock(&lock);
	}
	return (void*)(intptr_t)(tls_value == id * 100);
}

static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static int ready_flag;

static void* signaller(void* arg) {
	(void)arg;
	struct timespec d = {0, 20 * 1000000};
	nanosleep(&d, NULL);
	pthread_mutex_lock(&lock);
	ready_flag = 1;
	pthread_cond_signal(&cond);
	pthread_mutex_unlock(&lock);
	return NULL;
}

/* ---- signals ---- */

static volatile sig_atomic_t got_signal;

static void on_usr1(int sig) {
	got_signal = sig;
}

int main(int argc, char** argv) {
	char d[160];
	printf("[abitest] bionic static AArch64, argc %d, argv[0] %s\n", argc, argc ? argv[0] : "-");

	/* start-up: the auxiliary vector */
	unsigned long pagesz = getauxval(AT_PAGESZ);
	const uint8_t* rnd = (const uint8_t*)getauxval(AT_RANDOM);
	int rnd_nonzero = 0;
	for (int i = 0; rnd && i < 16; i++)
		rnd_nonzero |= rnd[i];
	snprintf(d, sizeof d, "page %lu, hwcap %lx", pagesz, getauxval(AT_HWCAP));
	check("auxv", pagesz == 4096 && rnd && rnd_nonzero, d);

	/* identity */
	snprintf(d, sizeof d, "pid %d tid %d uid %d", getpid(), gettid(), getuid());
	check("ids", getpid() > 0 && gettid() > 0, d);
	struct utsname u;
	int r = uname(&u);
	snprintf(d, sizeof d, "%s %s %s", r == 0 ? u.sysname : "?", r == 0 ? u.release : "?",
			 r == 0 ? u.machine : "?");
	check("uname", r == 0, d);

	/* the allocator (Scudo: reserve with PROT_NONE, commit later) */
	int heap_ok = 1;
	void* small[64];
	for (int i = 0; i < 64; i++) {
		small[i] = malloc(16 + i * 24);
		if (!small[i])
			heap_ok = 0;
		else
			memset(small[i], i, 16 + i * 24);
	}
	for (int i = 0; i < 64; i++)
		free(small[i]);
	char* big = (char*)malloc(32 << 20);
	if (big) {
		big[0] = 1;
		big[(32 << 20) - 1] = 2;
		free(big);
	} else {
		heap_ok = 0;
	}
	check("malloc", heap_ok, "64 small blocks, one of 32 MiB");

	/* mmap: a large reservation, touched sparsely, then given back */
	size_t res = (size_t)1 << 30;
	char* m = (char*)mmap(NULL, res, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	int mm_ok = m != MAP_FAILED;
	if (mm_ok) {
		mm_ok = mprotect(m + (64 << 20), 2 * 4096, PROT_READ | PROT_WRITE) == 0;
		if (mm_ok) {
			m[(64 << 20)] = 'x';
			m[(64 << 20) + 4096] = 'y';
			mm_ok = m[(64 << 20)] == 'x' && m[(64 << 20) + 4096] == 'y';
		}
		munmap(m, res);
	}
	snprintf(d, sizeof d, "1 GiB PROT_NONE at %p, 2 pages committed", (void*)m);
	check("mmap reserve", mm_ok, d);
	char* fixed = (char*)mmap((void*)0x7e0000000000, 8192, PROT_READ | PROT_WRITE,
							  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	int fx_ok = fixed == (char*)0x7e0000000000;
	if (fx_ok) {
		fixed[8191] = 7;
		fx_ok = fixed[0] == 0 && fixed[8191] == 7 && munmap(fixed, 8192) == 0;
	}
	check("mmap fixed", fx_ok, "MAP_FIXED_NOREPLACE at the hint, zero filled");

	/* time */
	int64_t t0 = now_ns(CLOCK_MONOTONIC);
	struct timespec dl = {0, 50 * 1000000};
	nanosleep(&dl, NULL);
	int64_t slept = (now_ns(CLOCK_MONOTONIC) - t0) / 1000000;
	snprintf(d, sizeof d, "50 ms sleep took %lld ms, realtime %lld s", (long long)slept,
			 (long long)(now_ns(CLOCK_REALTIME) / 1000000000LL));
	check("clocks", slept >= 45 && slept < 500, d);

	/* threads, futex-backed mutexes, TLS */
	pthread_t th[4];
	int th_ok = 1;
	for (int i = 0; i < 4; i++)
		if (pthread_create(&th[i], NULL, worker, (void*)(intptr_t)(i + 1)) != 0)
			th_ok = 0;
	for (int i = 0; i < 4 && th_ok; i++) {
		void* rv = NULL;
		pthread_join(th[i], &rv);
		th_ok &= rv != NULL;
	}
	snprintf(d, sizeof d, "atomic %d, mutex %ld (want 40000), TLS %s", atomic_load(&counter),
			 locked_counter, th_ok ? "per thread" : "shared?");
	check("pthreads", th_ok && atomic_load(&counter) == 40000 && locked_counter == 40000, d);

	pthread_t sg;
	pthread_create(&sg, NULL, signaller, NULL);
	pthread_mutex_lock(&lock);
	struct timespec abst;
	clock_gettime(CLOCK_REALTIME, &abst);
	abst.tv_sec += 2;
	int cr = 0;
	while (!ready_flag && cr == 0)
		cr = pthread_cond_timedwait(&cond, &lock, &abst);
	pthread_mutex_unlock(&lock);
	pthread_join(sg, NULL);
	check("condvar", ready_flag && cr == 0, "signalled from another thread");

	/* files and directories */
	int fd = open(argc ? argv[0] : "/abitest.elf", O_RDONLY | O_CLOEXEC);
	char mag[4] = {0};
	struct stat st;
	memset(&st, 0, sizeof st);
	int f_ok = fd >= 0 && read(fd, mag, 4) == 4 && fstat(fd, &st) == 0;
	snprintf(d, sizeof d, "%s: %s, %lld bytes", argc ? argv[0] : "?",
			 f_ok && mag[1] == 'E' ? "ELF" : "?", (long long)st.st_size);
	check("open/read/fstat", f_ok && mag[1] == 'E' && st.st_size > 4, d);
	if (fd >= 0) {
		off_t o = lseek(fd, 1, SEEK_SET);
		char c = 0;
		check("lseek", o == 1 && read(fd, &c, 1) == 1 && c == 'E', "");
		close(fd);
	}
	DIR* dir = opendir("/");
	int entries = 0;
	if (dir) {
		while (readdir(dir))
			entries++;
		closedir(dir);
	}
	snprintf(d, sizeof d, "%d entries in /", entries);
	check("readdir", entries > 2, d);

	/* pipes */
	int p[2];
	char buf[8] = {0};
	int pp = pipe2(p, O_CLOEXEC) == 0 && write(p[1], "pipe", 4) == 4 && read(p[0], buf, 4) == 4 &&
			 memcmp(buf, "pipe", 4) == 0;
	check("pipe", pp, "");

	/* eventfd + epoll: what Android's Looper is built on */
	int efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	int ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev = {.events = EPOLLIN, .data = {.u32 = 42}};
	int e_ok = efd >= 0 && ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, efd, &ev) == 0;
	struct epoll_event out;
	int n0 = e_ok ? epoll_wait(ep, &out, 1, 0) : -1;
	uint64_t one = 1;
	if (e_ok)
		write(efd, &one, 8);
	int n1 = e_ok ? epoll_wait(ep, &out, 1, 100) : -1;
	snprintf(d, sizeof d, "empty %d, after write %d (data %u)", n0, n1, n1 == 1 ? out.data.u32 : 0);
	check("eventfd+epoll", e_ok && n0 == 0 && n1 == 1 && out.data.u32 == 42, d);

	/* signals */
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_usr1;
	int s_ok = sigaction(SIGUSR1, &sa, NULL) == 0;
	if (s_ok)
		raise(SIGUSR1);
	snprintf(d, sizeof d, "handler saw %d", (int)got_signal);
	check("signal handler", s_ok && got_signal == SIGUSR1, d);

	/* randomness */
	uint8_t rb[32];
	memset(rb, 0, sizeof rb);
	ssize_t gr = getrandom(rb, sizeof rb, 0);
	int nz = 0;
	for (int i = 0; i < 32; i++)
		nz |= rb[i];
	check("getrandom", gr == 32 && nz, "");

	/* cpus */
	snprintf(d, sizeof d, "%ld online", sysconf(_SC_NPROCESSORS_ONLN));
	check("sysconf", sysconf(_SC_NPROCESSORS_ONLN) >= 1, d);

	printf("[abitest] SUMMARY %d/%d\n", passed, total);
	fflush(stdout);
	return passed == total ? 0 : 1;
}
