/**
* @file x86_64_lowlevel.h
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

#ifndef __X86_64_LOW_LEVEL_H__
#define __X86_64_LOW_LEVEL_H__

#include <stdint.h>
#if defined(__GNUC__) || defined(__clang__)
#ifndef __cplusplus
#include <stdbool.h>
#endif
#endif
#include <aurora.h>

/*
 * ---------------------------------------------------------------------
 * The kernel's low level HAL interface.
 *
 * The shared kernel code (KernelAA64/) and the drivers are written against
 * one set of low level primitives. That set was first written for AArch64
 * and carries AArch64 names; x86_64 implements every primitive under the
 * same name with its x86_64 meaning, so the shared code compiles unchanged:
 *
 *   mask_irqs/enable_irqs        cli / sti
 *   read_daif/restore_daif       save RFLAGS / restore its IF bit
 *   dsb_*, dmb_*                 mfence (full fence)
 *   isb_flush                    serializing nothing: a compiler barrier
 *   dc_*, *_cache_*              no-ops: x86 caches are coherent with DMA
 *                                and instruction fetch
 *   tlb_flush(va)                invlpg + shootdown to the other cores
 *   tlb_flush_vmalle1is          full flush (CR3 reload) on every core
 *   get_cntpct_el0/get_cntfrq_el0  TSC and its calibrated frequency
 *   suspendTimer/setupTimerIRQ   local APIC timer of the calling core
 *   _wfi                         hlt
 *
 * Implemented in KernelAA64/Hal/x86_64/x86_64_lowlevel.S and
 * x86_64_lowlevel.c.
 * ---------------------------------------------------------------------
 */

/* interrupt masking */
AU_EXTERN AU_EXPORT void enable_irqs();
AU_EXTERN AU_EXPORT void mask_irqs();
/* RFLAGS of the caller; only X86_RFLAGS_IF matters to restore_daif */
extern uint64_t read_daif();
extern void restore_daif(uint64_t flags);

/* barriers */
AU_EXTERN AU_EXPORT void dsb_ish();
AU_EXTERN AU_EXPORT void dmb_ish();
AU_EXTERN AU_EXPORT void dmb_sy();
AU_EXTERN AU_EXPORT void dsb_sy_barrier();
AU_EXTERN AU_EXPORT void isb_flush();

/* cache maintenance (coherent on x86_64: no-ops kept for the interface) */
AU_EXTERN AU_EXPORT void dc_cvac(uint64_t x0);
AU_EXTERN AU_EXPORT void dc_ivac(uint64_t address);
extern void data_cache_flush(uint64_t* address);
AU_EXTERN AU_EXPORT void aa64_data_cache_clean_range(void* addr, size_t size);
AU_EXTERN AU_EXPORT void aa64_dc_cvac_range(void* addr, size_t sz);
AU_EXTERN AU_EXPORT void aa64_dc_ivac_range(void* addr, size_t sz);
extern void aa64_clean_invalidate_dcache();
AU_EXTERN AU_EXPORT void AA64DCacheCleanPoU(void* addr, size_t size);
AU_EXTERN AU_EXPORT void AA64ICacheInvalidateAll();
AU_EXTERN AU_EXPORT void AA64SyncICacheRange(void* addr, size_t size);

/* TLB maintenance, broadcast to every online core */
AU_EXTERN AU_EXPORT void tlb_flush(uint64_t virtul_addr);
AU_EXTERN AU_EXPORT void tlb_flush_vmalle1is();

/* time base: the TSC */
AU_EXTERN AU_EXPORT uint64_t get_cntpct_el0();
AU_EXTERN AU_EXPORT uint64_t get_cntfrq_el0();
extern uint64_t get_cntvct_el0();

/* scheduler timer of the calling core (local APIC timer) */
extern void setupTimerIRQ();
extern void suspendTimer();
extern void resetTimer();

/* privilege level the caller runs at: 0 for the kernel */
AU_EXTERN AU_EXPORT uint64_t _getCurrentEL();

AU_EXTERN AU_EXPORT void _wfi();

/* spinlock primitives used by Sync/aa64_spinlock.c and the scheduler */
extern void aa64_spinlock_acquire(uint32_t* lock);
extern void aa64_spinlock_release(uint32_t* lock);
extern int aa64_spinlock_try_acquire(uint32_t* lock);

/**
 * aa64_enter_user -- leave the kernel thread for user mode
 * @param stack -- user space stack
 * @param entryAddr -- entry point
 * @param arg -- first argument (rcx), only used by sub threads
 */
extern void aa64_enter_user(uint64_t stack, uint64_t entryAddr, uint64_t arg);

/* ---------------------------------------------------------------------
 * x86_64 primitives
 * --------------------------------------------------------------------- */
#define X86_RFLAGS_IF (1ULL << 9)

#define IA32_APIC_BASE_MSR	   0x1B
#define IA32_EFER			   0xC0000080
#define IA32_STAR			   0xC0000081
#define IA32_LSTAR			   0xC0000082
#define IA32_CSTAR			   0xC0000083
#define IA32_SFMASK			   0xC0000084
#define IA32_FS_BASE		   0xC0000100
#define IA32_GS_BASE		   0xC0000101
#define IA32_KERNEL_GS_BASE	   0xC0000102
#define IA32_TSC_AUX		   0xC0000103
#define IA32_PAT			   0x277
#define IA32_TSC_DEADLINE	   0x6E0

static inline uint8_t x64_inportb(uint16_t port) {
	uint8_t v;
	__asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
	return v;
}

static inline uint16_t x64_inportw(uint16_t port) {
	uint16_t v;
	__asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"(port));
	return v;
}

static inline uint32_t x64_inportd(uint16_t port) {
	uint32_t v;
	__asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"(port));
	return v;
}

static inline void x64_outportb(uint16_t port, uint8_t v) {
	__asm__ volatile("outb %0, %1" ::"a"(v), "Nd"(port));
}

static inline void x64_outportw(uint16_t port, uint16_t v) {
	__asm__ volatile("outw %0, %1" ::"a"(v), "Nd"(port));
}

static inline void x64_outportd(uint16_t port, uint32_t v) {
	__asm__ volatile("outl %0, %1" ::"a"(v), "Nd"(port));
}

/* ~1 us of delay on the ISA bus, for slow legacy devices */
static inline void x64_io_wait(void) {
	x64_outportb(0x80, 0);
}

static inline uint64_t x64_read_msr(uint32_t msr) {
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static inline void x64_write_msr(uint32_t msr, uint64_t v) {
	__asm__ volatile("wrmsr" ::"c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)) : "memory");
}

static inline void x64_cpuid(uint32_t leaf, uint32_t sub, uint32_t* a, uint32_t* b, uint32_t* c,
							 uint32_t* d) {
	uint32_t ra, rb, rc, rd;
	__asm__ volatile("cpuid" : "=a"(ra), "=b"(rb), "=c"(rc), "=d"(rd) : "a"(leaf), "c"(sub));
	if (a)
		*a = ra;
	if (b)
		*b = rb;
	if (c)
		*c = rc;
	if (d)
		*d = rd;
}

static inline uint64_t x64_read_cr0(void) {
	uint64_t v;
	__asm__ volatile("mov %%cr0, %0" : "=r"(v));
	return v;
}

static inline void x64_write_cr0(uint64_t v) {
	__asm__ volatile("mov %0, %%cr0" ::"r"(v) : "memory");
}

static inline uint64_t x64_read_cr2(void) {
	uint64_t v;
	__asm__ volatile("mov %%cr2, %0" : "=r"(v));
	return v;
}

static inline uint64_t x64_read_cr3(void) {
	uint64_t v;
	__asm__ volatile("mov %%cr3, %0" : "=r"(v));
	return v;
}

static inline void x64_write_cr3(uint64_t v) {
	__asm__ volatile("mov %0, %%cr3" ::"r"(v) : "memory");
}

static inline uint64_t x64_read_cr4(void) {
	uint64_t v;
	__asm__ volatile("mov %%cr4, %0" : "=r"(v));
	return v;
}

static inline void x64_write_cr4(uint64_t v) {
	__asm__ volatile("mov %0, %%cr4" ::"r"(v) : "memory");
}

static inline uint64_t x64_rdtsc(void) {
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

static inline void x64_invlpg(uint64_t va) {
	__asm__ volatile("invlpg (%0)" ::"r"(va) : "memory");
}

static inline void x64_pause(void) {
	__asm__ volatile("pause" ::: "memory");
}

static inline uint64_t x64_read_rflags(void) {
	uint64_t f;
	__asm__ volatile("pushfq\n popq %0" : "=r"(f)::"memory");
	return f;
}

/* local TLB flush of every non global entry */
static inline void x64_flush_tlb_local(void) {
	x64_write_cr3(x64_read_cr3());
}

/* local TLB flush including global entries (toggle CR4.PGE) */
extern void x64_flush_tlb_local_all(void);

/*
 * Architecture neutral inline helpers for the shared kernel code
 * (AArch64: Hal/AA64/aa64lowlevel.h)
 */
extern uint64_t _x64_tsc_hz;
static inline void au_cpu_relax(void) {
	__asm__ volatile("pause" ::: "memory");
}
static inline void au_smp_mb(void) {
	__asm__ volatile("mfence" ::: "memory");
}
static inline uint64_t au_read_counter(void) {
	uint32_t lo, hi;
	__asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}
static inline uint64_t au_counter_freq(void) {
	return _x64_tsc_hz;
}
/* like wfi: sleep until an interrupt, without taking it when masked */
static inline void au_wait_event(void) {
	_wfi();
}
static inline void au_send_event(void) {}

#endif
