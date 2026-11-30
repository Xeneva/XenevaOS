/**
* @file x86_64_sched.h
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

#ifndef __X86_64_SCHED_H__
#define __X86_64_SCHED_H__

#include <stdint.h>
#include <Hal/x86_64/x86_64_cpu.h>
/* Pointer only, see the note in Hal/AA64/sched.h */
typedef struct _list_ list_t;

#ifdef ARCH_X64

#include <Hal/sched_types.h>

typedef struct _signal_frame_ {
	X64Registers regs;
	/* kept for the shared signal code: the interrupted rip */
	uint64_t elr_el1;
	uint64_t sigret_address;
} _signal_frame_t;

/*
 * X64Thread -- a thread. The leading register block belongs to the x86_64
 * switch code (Hal/x86_64/x86_64_switch.S, offsets X64_THR_*); everything
 * after it carries the same names and meaning as AA64Thread, because the
 * shared scheduler, process and syscall code uses them on both.
 */
typedef struct _x64_task_ {
	uint64_t rbx;		 //0   first run: initial callee saved state
	uint64_t rbp;		 //8
	uint64_t r12;		 //16
	uint64_t r13;		 //24
	uint64_t r14;		 //32
	uint64_t r15;		 //40
	uint64_t rdi;		 //48
	uint64_t rsi;		 //56
	uint64_t sp;		 //64  kernel stack: first run stack, parked context, or exception frame
	uint64_t rip;		 //72  first run entry point
	uint64_t rflags;	 //80  first run RFLAGS
	uint64_t rcx;		 //88  first run argument (MS x64 ABI arg0)
	uint64_t kstack_top; //96  TSS.RSP0 and SYSCALL stack while the thread runs user code
	uint64_t fs_base;	 //104 user FS base (Linux TLS)
	uint8_t state;		 //112
	uint8_t threadType;	 //113
	uint64_t pml;
	char name[8];
	void* procSlot;
	AuUserEntry* uentry;
	bool first_run;
	uint64_t thread_id;
	uint64_t sleepQuanta;
	uint64_t originalKSp; /* stable kernel stack top of the first run */
	bool returnFromSyscall;
	bool justStored;
	void* data;
	AU_ALIGN(16) uint8_t fp_regs[512]; /* FXSAVE image */
	uint64_t fpcr;						/* unused on x86_64 (MXCSR is in fp_regs) */
	uint64_t fpsr;
	uint32_t syscallNum;
	uint64_t sig_pending;
	_signal_frame_t signal;
	uint64_t start_time_us;
	uint64_t* sigs[32];
	struct _x64_task_* next;
	struct _x64_task_* prev;
	/* EDF real-time class, see Hal/sched_edf.c */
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
	/* Linux ELF pthread TLS pointer (FS base) */
	uint64_t linux_tls;
	uint64_t clear_child_tid;
	uint64_t futex_uaddr;
	uint32_t futex_bitset;
	uint8_t futex_waiting;
	/* see AA64Thread: result of a resumed futex waiter */
	int futex_result;
	uint8_t futex_active;
	uint8_t futex_frame_valid;
	/** absolute wake-up time (system us) of a sleeping thread */
	uint64_t sleep_until_us;
	uint8_t blocked_on_poll;
	/* SMP: 1 while some core executes on this thread's context or kernel
	 * stack, see AA64Thread::on_cpu */
	volatile uint32_t on_cpu;
	/* BKL depth the thread held when it was switched out (Sync/bkl.h) */
	uint32_t bkl_depth;
	/* exception frame of the syscall this thread is executing */
	X64Registers* syscall_regs;
	volatile uint32_t wake_pending;
	uint32_t sched_list;
	uint32_t cpu_bind;
} X64Thread;

/* offsets the switch code uses, checked in Hal/x86_64/x86_64_sched_arch.h */
#define X64_THR_RBX		   0
#define X64_THR_RBP		   8
#define X64_THR_R12		   16
#define X64_THR_R13		   24
#define X64_THR_R14		   32
#define X64_THR_R15		   40
#define X64_THR_RDI		   48
#define X64_THR_RSI		   56
#define X64_THR_SP		   64
#define X64_THR_RIP		   72
#define X64_THR_RFLAGS	   80
#define X64_THR_RCX		   88
#define X64_THR_KSTACK_TOP 96

/* the architecture neutral names the shared kernel code uses */
typedef X64Thread AuThread;
#define __SCHED_ARCH_THREAD_DEFINED__
#endif

#include <Hal/sched_common.h>

#endif
