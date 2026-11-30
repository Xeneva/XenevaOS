/**
* @file xe_cpu.h
*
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

#ifndef __XE_CPU_H__
#define __XE_CPU_H__

/*
 * The few CPU instructions user space reaches for, one name on both
 * architectures. The AArch64 versions are the instructions the callers
 * used inline before.
 *
 *   xe_dmb_ish()     memory barrier between cores (shared memory rings)
 *   xe_dsb_sy()      full barrier, also orders device (MMIO) accesses
 *   xe_cpu_yield()   spin-wait hint
 *   xe_counter_us()  microseconds from the CPU counter, no system call
 *
 * x86_64: the counter is the TSC (readable from user mode). Its rate is
 * not, so the first xe_counter_us() call measures it against the kernel
 * clock: between two of its 1 ms tick edges about 50 ms apart, so the
 * tick granularity cancels out (once per process, ~50 ms).
 */

#include <stdint.h>

#if defined(__aarch64__) || defined(ARCH_ARM64)

static inline void xe_dmb_ish(void) {
	__asm__ volatile("dmb ish" ::: "memory");
}
static inline void xe_dsb_sy(void) {
	__asm__ volatile("dsb sy" ::: "memory");
}
static inline void xe_cpu_yield(void) {
	__asm__ volatile("yield");
}
static inline uint64_t xe_counter_us(void) {
	uint64_t c, f;
	__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(c));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f ? c / f * 1000000ull + c % f * 1000000ull / f : 0;
}

#else /* x86_64 */

#include <sys/_ketime.h>
#include <sys/_keproc.h>

static inline void xe_dmb_ish(void) {
	__asm__ volatile("mfence" ::: "memory");
}
static inline void xe_dsb_sy(void) {
	__asm__ volatile("mfence" ::: "memory");
}
static inline void xe_cpu_yield(void) {
	__asm__ volatile("pause");
}

static inline uint64_t xe_rdtsc(void) {
	uint32_t lo, hi;
	__asm__ volatile("lfence\n rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

/* TSC ticks at the start of a kernel clock tick, and that clock's value */
static inline uint64_t xe_tsc_at_tick_edge(uint64_t* us) {
	uint64_t start = _KeGetCurrentUS(), now;
	while ((now = _KeGetCurrentUS()) == start)
		xe_cpu_yield();
	*us = now;
	return xe_rdtsc();
}

static inline uint64_t xe_tsc_hz(void) {
	static uint64_t hz;
	if (!hz) {
		uint64_t us0, us1;
		uint64_t t0 = xe_tsc_at_tick_edge(&us0);
		_KeProcessSleep(50);
		uint64_t t1 = xe_tsc_at_tick_edge(&us1);
		uint64_t dus = us1 > us0 ? us1 - us0 : 1;
		hz = (t1 - t0) * 1000000ull / dus;
		if (!hz)
			hz = 1;
	}
	return hz;
}

static inline uint64_t xe_counter_us(void) {
	uint64_t f = xe_tsc_hz(), c = xe_rdtsc();
	return c / f * 1000000ull + c % f * 1000000ull / f;
}

#endif

#endif
