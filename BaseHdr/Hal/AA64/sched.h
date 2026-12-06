/**
* @file sched.h
* 
* BSD 2-Clause License
*
* Copyright (c) 2022-2025, Manas Kamal Choudhury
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

#ifndef __AA64_SCHED_H__
#define __AA64_SCHED_H__

#include <stdint.h>
#include <Hal/AA64/aa64cpu.h>
/* Pointer only. The full <list.h> declares list_add(list_t*, void*), which
 * cannot share a file with mainline list_add(list_head*, list_head*).
 * DCL/linux_irq_shim.c includes this header and then <linux/kernel.h>. */
typedef struct _list_ list_t;

#ifdef ARCH_ARM64

#include <Hal/sched_types.h>

typedef struct _gp_context_ {
	uint64_t x[31];
	uint64_t sp_el0;
	uint64_t elr_el1;
	uint64_t spsr_el1;
} _gp_context_t;

typedef struct _signal_frame_ {
	AA64Registers regs;
	uint64_t elr_el1;
	uint64_t sigret_address;
} _signal_frame_t;

//#pragma pack(push,1)
typedef struct _aa64_task_ {
	uint64_t x19;		  //0
	uint64_t x20;		  //8
	uint64_t x21;		  //16
	uint64_t x22;		  //24
	uint64_t x23;		  //32
	uint64_t x24;		  //40
	uint64_t x25;		  //48
	uint64_t x26;		  //56
	uint64_t x27;		  //64
	uint64_t x28;		  //72
	uint64_t x29;		  //80
	uint64_t x30;		  //88
	uint64_t sp;		  //96
	uint64_t elr_el1;	  //104
	uint64_t spsr_el1;	  //112
	uint64_t x0;		  //120
	uint64_t x1;		  //128
	uint64_t x2;		  //136
	uint64_t x3;		  //144
	uint64_t x4;		  //152
	uint64_t x5;		  //160
	uint64_t x6;		  //168
	uint64_t x7;		  //176
	uint64_t x8;		  //184
	uint8_t state;		  //192
	uint8_t threadType;	  //193
	uint64_t pml;		  //186
	char name[8];		  //130
	void* procSlot;		  //138
	AuUserEntry* uentry;  //146
	bool first_run;		  //206
	uint64_t thread_id;	  //207
	uint64_t sleepQuanta; //215
	uint64_t originalKSp; //223
	bool returnFromSyscall;
	bool justStored;
	void* data;
	AU_ALIGN(16) uint8_t fp_regs[512];
	uint64_t fpcr;
	uint64_t fpsr;
	uint32_t syscallNum;
	uint64_t sig_pending;
	_signal_frame_t signal;
	uint64_t start_time_us;
	uint64_t* sigs[32];
	struct _aa64_task_* next;
	struct _aa64_task_* prev;
	/* EDF real-time class (implicit-deadline periodic model). Zeroed by
	 * default: thread is best-effort round-robin. See Hal/sched_edf.c. */
	uint8_t edf_enabled;
	uint8_t edf_waiting;
	uint64_t edf_period_us;
	uint64_t edf_wcet_us;
	uint64_t edf_deadline_us;
	uint64_t edf_release_us;
	uint64_t edf_misses;
	/** waitlist */
	list_t* waitlist;
	uint16_t wait_ref_count;
	/* Linux ELF pthread. Saved across switches because EL0 writes TPIDR_EL0. */
	uint64_t linux_tls;
	uint64_t clear_child_tid;
	uint64_t futex_uaddr;
	uint32_t futex_bitset;
	uint8_t futex_waiting;
	/* Result to place in x0/x6 when a futex waiter is resumed.  This is
	 * needed because AuScheduleThread resumes at EL0 and never returns to
	 * the kernel wait path.  futex_active means the SVC frame has not been
	 * stored yet; futex_frame_valid means it has and may be patched. */
	int futex_result;
	uint8_t futex_active;
	uint8_t futex_frame_valid;
	uint8_t futex_linux; /* a Linux guest: the result goes to x0 only */
	/** absolute wake-up time (system us) of a sleeping thread; see AuSleepThread */
	uint64_t sleep_until_us;
	uint8_t blocked_on_poll;
	/* SMP: 1 while some core executes on this thread's context or kernel
	 * stack. A core claims it when it picks the thread and the switch
	 * path in aa64switch.s drops it only once that core is off the stack,
	 * so no two cores ever run on the same stack. Keep these two at the
	 * end: aa64switch.s hard codes the offsets of the fields above. */
	volatile uint32_t on_cpu;
	/* BKL depth the thread held when it was switched out (Sync/bkl.h) */
	uint32_t bkl_depth;
	/* exception frame of the syscall this thread is executing, see
	 * AA64GetCurrentRegCtx. Per thread: syscalls run on several cores */
	AA64Registers* syscall_regs;
	/* a wakeup arrived while the thread was not blocked; its next pause
	 * returns at once instead of losing it (AuThreadPark) */
	volatile uint32_t wake_pending;
	/* scheduler list the thread is linked on (sched.c SCHED_LIST_*),
	 * 0 when on none; guards against unlinking it from the wrong list */
	uint32_t sched_list;
	/* core the thread is bound to, + 1; 0 = may run on any general core.
	 * Bound threads are the only ones an isolated core runs */
	uint32_t cpu_bind;
} AA64Thread;


/* the architecture neutral names the shared kernel code uses */
typedef AA64Thread AuThread;
#define __SCHED_ARCH_THREAD_DEFINED__
#endif

#include <Hal/sched_common.h>

#endif
