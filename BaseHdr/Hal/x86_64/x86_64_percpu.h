/**
* @file x86_64_percpu.h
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

#ifndef __X86_64_PER_CPU_H__
#define __X86_64_PER_CPU_H__

#include <stdint.h>
#include <Hal/x86_64/x86_64_smp.h>
#include <Hal/x86_64/x86_64_sched.h>
#include <Hal/x86_64/x86_64_cpu.h>

#define AU_PERCPU_MAGIC 0x50455243505531ULL

#define AU_CPU_STATE_OFFLINE 0
#define AU_CPU_STATE_BOOTING 1
#define AU_CPU_STATE_ONLINE	 2

/* 64 bit TSS, one per core */
#pragma pack(push, 1)
typedef struct _x64_tss_ {
	uint32_t reserved0;
	uint64_t rsp0;
	uint64_t rsp1;
	uint64_t rsp2;
	uint64_t reserved1;
	uint64_t ist[7];
	uint64_t reserved2;
	uint16_t reserved3;
	uint16_t iomap_base;
} X64TSS;
#pragma pack(pop)

/*
 * X64PerCPU -- per core data, reached through the GS base while the core
 * runs kernel code (user GS lives in KERNEL_GS_BASE, swapped on every
 * entry from and exit to user mode). The first fields are used by the
 * assembly entry paths at the fixed X64_PCPU_* offsets; the rest carry
 * the AA64PerCPU names the shared scheduler uses.
 */
typedef struct __x64_per_cpu__ {
	struct __x64_per_cpu__* self;	  //0
	uint64_t cpu_num;				  //8
	AuThread* currentThread;		  //16
	uint64_t exceptionStackTop;		  //24
	volatile uint32_t* switchRelease; //32 &on_cpu of the thread being left, or NULL
	uint64_t syscall_kstack;		  //40 kernel stack the SYSCALL entry switches to
	uint64_t user_rsp;				  //48 SYSCALL entry scratch: the user rsp

	uint64_t mpidr; /* the local APIC id, named like the AArch64 field */
	uint64_t magic;
	uint32_t state;
	uint32_t is_boot;

	uint64_t timer_freq;
	uint64_t tick_count;
	uint64_t next_deadline;

	uint64_t gic_rdist_base; /* unused on x86_64 */
	uint64_t ipi_pending;

	uint64_t tlb_flush_va;
	uint64_t context_switches;
	uint64_t idle_tick;

	AuThread* idleThread;
	volatile uint32_t sched_release;
	uint32_t gic_target_mask; /* unused on x86_64 */
	volatile uint32_t sched_tick;
	uint32_t _pad0;

	/* CPU time accounting, in time base (TSC) ticks */
	uint64_t acct_last;
	volatile uint64_t busy_cnt;
	volatile uint64_t idle_cnt;
	char cur_name[8];

	volatile uint32_t isolated;
	volatile uint32_t tick_stopped;
	volatile uint64_t foreign_runs;
	volatile uint32_t load_x1000;
	uint64_t load_win_t, load_win_busy, load_win_idle;

	/* x86_64 only */
	uint32_t apic_id;
	uint32_t lapic_timer_count; /* initial count of one scheduler tick */
	uint64_t gdt[8];			/* null, kcode, kdata, udata, ucode, tss (2) */
	X64TSS tss;
	/* TLB shootdown handshake (Mm/x86_64/x86_64_tlb.c) */
	volatile uint64_t tlb_gen_done;
	/* physical root (CR3) this core runs on, 0 while unknown: a user page
	 * change is shot down only on cores running that address space */
	volatile uint64_t active_root;
} __attribute__((aligned(64))) X64PerCPU;

#define X64_PCPU_SELF			0
#define X64_PCPU_CPU_NUM		8
#define X64_PCPU_CURRENT_THREAD 16
#define X64_PCPU_SWITCH_RELEASE 32
#define X64_PCPU_SYSCALL_KSTACK 40
#define X64_PCPU_USER_RSP		48

extern X64PerCPU _x64_percpu[AU_MAX_CPUS];

/* NULL until the boot core's per cpu block is installed (the GS base then
 * points at a block whose self field is 0) */
static inline X64PerCPU* AuGetPerCPU() {
	X64PerCPU* p;
	__asm__ volatile("movq %%gs:0, %0" : "=r"(p));
	return p;
}

static inline uint32_t AuGetCPUNum() {
	X64PerCPU* p = AuGetPerCPU();
	return p ? (uint32_t)p->cpu_num : 0;
}

/* the architecture neutral names the shared kernel code uses */
typedef X64PerCPU AuPerCPU;
#define _au_percpu _x64_percpu

/**
 * @brief X64PerCPUEarlyInitialize -- make AuGetPerCPU() read NULL: called
 * first thing at kernel entry, before anything prints
 */
extern void X64PerCPUEarlyInitialize();

/**
 * @brief AA64PerCPUBootInitialize -- set up logical cpu 0 (the boot core)
 */
extern void AA64PerCPUBootInitialize();

/**
 * @brief X64PerCPUInitialize -- install the per cpu block of a core
 */
extern void X64PerCPUInitialize(uint32_t cpu_num, uint32_t apic_id, uint64_t exception_stack);

#endif
