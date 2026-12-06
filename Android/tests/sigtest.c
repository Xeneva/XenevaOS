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
 * sigtest -- Linux signal semantics XenevaOS gives bionic programs:
 * faults as signals (SIGSEGV with si_addr / si_code, SIGTRAP), the FP/SIMD
 * registers in the signal frame in both directions, delivery to a thread
 * that never makes a syscall, kill of a busy process, and the status a
 * parent sees for a process a signal ended.
 *
 * Every line goes to stdout (the serial log), "[sigtest] SUMMARY n/m".
 */

#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <ucontext.h>
#include <sys/mman.h>
#include <sys/wait.h>

static int passed, total;

static void check(const char* name, int ok, const char* detail) {
	total++;
	if (ok)
		passed++;
	printf("[sigtest] %-22s %s  %s\n", name, ok ? "ok" : "FAILED", detail ? detail : "");
	fflush(stdout);
}

static sigjmp_buf jb;
static volatile int seen_sig, seen_code;
static volatile uintptr_t seen_addr;

static void on_fault(int sig, siginfo_t* si, void* ucv) {
	(void)ucv;
	seen_sig = sig;
	seen_code = si->si_code;
	seen_addr = (uintptr_t)si->si_addr;
	siglongjmp(jb, 1);
}

static void catch(int sig) {
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigaction(sig, &sa, NULL);
}

/* FP/SIMD in the frame: d16 seen by the handler, and the value the
 * handler leaves there comes back after rt_sigreturn */

static volatile uint64_t fp_seen;

static void on_trap_fp(int sig, siginfo_t* si, void* ucv) {
	(void)sig;
	(void)si;
	ucontext_t* uc = (ucontext_t*)ucv;
	uint8_t* res = (uint8_t*)uc->uc_mcontext.__reserved;
	uint32_t magic, size;
	memcpy(&magic, res, 4);
	memcpy(&size, res + 4, 4);
	if (magic == 0x46508001u && size == 528) {
		uint8_t* v16 = res + 16 + 16 * 16;
		memcpy((void*)&fp_seen, v16, 8);
		uint64_t repl = 0x1122334455667788ULL;
		memcpy(v16, &repl, 8);
	}
	uc->uc_mcontext.pc += 4; /* past the brk */
}

static volatile int spin_flag;
static void on_usr1(int sig) {
	(void)sig;
	spin_flag = 1;
}

static void* spinner(void* arg) {
	(void)arg;
	while (!spin_flag) {
	}
	return NULL;
}

static void sleep_ms(long ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

int main(void) {
	char d[160];
	setvbuf(stdout, NULL, _IONBF, 0);

	/* 1. SIGSEGV for an unmapped address */
	catch(SIGSEGV);
	seen_sig = 0;
	if (sigsetjmp(jb, 1) == 0)
		*(volatile int*)0x10 = 1;
	snprintf(d, sizeof d, "sig %d code %d addr %#lx", seen_sig, seen_code, (unsigned long)seen_addr);
	check("SIGSEGV unmapped", seen_sig == SIGSEGV && seen_code == SEGV_MAPERR && seen_addr == 0x10, d);

	/* 2. SIGSEGV for a write to a read-only page */
	volatile char* ro = (volatile char*)mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	(void)ro[0];
	seen_sig = 0;
	if (sigsetjmp(jb, 1) == 0)
		ro[8] = 1;
	snprintf(d, sizeof d, "sig %d code %d addr ok %d", seen_sig, seen_code, seen_addr == (uintptr_t)(ro + 8));
	check("SIGSEGV read-only", seen_sig == SIGSEGV && seen_code == SEGV_ACCERR && seen_addr == (uintptr_t)(ro + 8), d);

	/* 3. SIGTRAP from a brk */
	catch(SIGTRAP);
	seen_sig = 0;
	if (sigsetjmp(jb, 1) == 0)
		__builtin_trap();
	snprintf(d, sizeof d, "sig %d", seen_sig);
	check("SIGTRAP brk", seen_sig == SIGTRAP, d);

	/* 4. FP/SIMD state through the frame, both ways */
	{
		struct sigaction sa;
		memset(&sa, 0, sizeof sa);
		sa.sa_sigaction = on_trap_fp;
		sa.sa_flags = SA_SIGINFO;
		sigaction(SIGTRAP, &sa, NULL);
		uint64_t in = 0xA5A5000012345678ULL, out = 0;
		__asm__ volatile("fmov d16, %1\n brk #0\n fmov %0, d16" : "=r"(out) : "r"(in) : "v16");
		snprintf(d, sizeof d, "handler saw %#llx, after %#llx", (unsigned long long)fp_seen,
				 (unsigned long long)out);
		check("FP state in frame", fp_seen == in && out == 0x1122334455667788ULL, d);
	}

	/* 5. a signal for a thread that never makes a syscall */
	{
		signal(SIGUSR1, on_usr1);
		pthread_t t;
		spin_flag = 0;
		pthread_create(&t, NULL, spinner, NULL);
		sleep_ms(50);
		pthread_kill(t, SIGUSR1);
		struct timespec a, b;
		clock_gettime(CLOCK_MONOTONIC, &a);
		int joined = 0;
		for (int i = 0; i < 200 && !spin_flag; i++)
			sleep_ms(5);
		if (spin_flag)
			joined = pthread_join(t, NULL) == 0;
		clock_gettime(CLOCK_MONOTONIC, &b);
		long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
		snprintf(d, sizeof d, "handler ran in a busy loop after %ld ms", ms);
		check("signal to busy thread", spin_flag && joined, d);
	}

	/* 6. kill of a busy child: it ends with the signal */
	{
		pid_t pid = fork();
		if (pid == 0) {
			volatile unsigned long n = 0;
			while (1)
				n++;
		}
		sleep_ms(50);
		kill(pid, SIGTERM);
		int st = 0;
		pid_t w = waitpid(pid, &st, 0);
		snprintf(d, sizeof d, "waited %d, signaled %d sig %d", (int)w, WIFSIGNALED(st), WIFSIGNALED(st) ? WTERMSIG(st) : 0);
		check("kill busy child", w == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGTERM, d);
	}

	/* 7. a fault without a handler (and blocked: forced anyway) ends the child */
	{
		pid_t pid = fork();
		if (pid == 0) {
			signal(SIGSEGV, SIG_DFL);
			sigset_t set;
			sigemptyset(&set);
			sigaddset(&set, SIGSEGV);
			sigprocmask(SIG_BLOCK, &set, NULL);
			*(volatile int*)0x20 = 1;
			_exit(0);
		}
		int st = 0;
		pid_t w = waitpid(pid, &st, 0);
		snprintf(d, sizeof d, "signaled %d sig %d", WIFSIGNALED(st), WIFSIGNALED(st) ? WTERMSIG(st) : 0);
		check("fatal SIGSEGV", w == pid && WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV, d);
	}

	/* 8. exit status, WNOHANG, ECHILD */
	{
		pid_t pid = fork();
		if (pid == 0) {
			sleep_ms(30);
			_exit(3);
		}
		int st = 0;
		pid_t early = waitpid(pid, &st, WNOHANG);
		pid_t w = waitpid(pid, &st, 0);
		pid_t none = waitpid(-1, &st, 0);
		snprintf(d, sizeof d, "nohang %d, exit %d, then %d", (int)early, WIFEXITED(st) ? WEXITSTATUS(st) : -1, (int)none);
		check("exit status + wait", early == 0 && w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 3 && none == -1, d);
	}

	printf("[sigtest] SUMMARY %d/%d\n", passed, total);
	return passed == total ? 0 : 1;
}
