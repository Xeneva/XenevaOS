/**
* @file x86_64_sched_arch.h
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

#ifndef __X86_64_SCHED_ARCH_H__
#define __X86_64_SCHED_ARCH_H__

/*
 * x86_64 steps of the shared scheduler (Hal/sched.c); the AArch64
 * counterpart is Hal/aa64sched_arch.h. Kernel private.
 *
 * Context model, the same as AArch64:
 *  - a preempted thread (interrupt or syscall) resumes from its exception
 *    frame, thread->sp = the X64Registers frame (x64_resume_frame);
 *  - AuScheduleNext parks a thread inside the kernel: callee saved
 *    registers on its own stack (x64_schedule_init / x64_restore_sp);
 *  - a new thread starts at thread->rip on thread->sp (x64_first_run).
 * The FPU state of a stored thread lives in thread->fp_regs (FXSAVE).
 */

#include <stddef.h>
#include <string.h>
#include <Hal/x86_64/x86_64_cpu.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_irq.h>
#include <Hal/x86_64/x86_64_sched.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Hal/x86_64/x86_64_smp.h>

extern void x64_resume_frame(X64Registers* frame) __attribute__((noreturn));
extern void x64_first_run(X64Thread* t) __attribute__((noreturn));
extern void x64_schedule_init(X64Thread* store, X64Thread* idle);
extern void x64_restore_sp(X64Thread* t) __attribute__((noreturn));

#define X64_OFFSETOF(t, m) __builtin_offsetof(t, m)

/* the switch code hard codes these */
_Static_assert(X64_OFFSETOF(X64Thread, rbx) == X64_THR_RBX, "X64Thread layout");
_Static_assert(X64_OFFSETOF(X64Thread, sp) == X64_THR_SP, "X64Thread layout");
_Static_assert(X64_OFFSETOF(X64Thread, rip) == X64_THR_RIP, "X64Thread layout");
_Static_assert(X64_OFFSETOF(X64Thread, rflags) == X64_THR_RFLAGS, "X64Thread layout");
_Static_assert(X64_OFFSETOF(X64Thread, rcx) == X64_THR_RCX, "X64Thread layout");
_Static_assert(X64_OFFSETOF(X64Thread, kstack_top) == X64_THR_KSTACK_TOP, "X64Thread layout");
_Static_assert(X64_OFFSETOF(X64Thread, originalKSp) == 176, "x86_64_vector.S THR_ORIGINAL_KSP");
_Static_assert(X64_OFFSETOF(X64PerCPU, switchRelease) == X64_PCPU_SWITCH_RELEASE, "X64PerCPU layout");
_Static_assert(X64_OFFSETOF(X64PerCPU, syscall_kstack) == X64_PCPU_SYSCALL_KSTACK, "X64PerCPU layout");
_Static_assert(X64_OFFSETOF(X64PerCPU, user_rsp) == X64_PCPU_USER_RSP, "X64PerCPU layout");
_Static_assert((X64_OFFSETOF(X64Thread, fp_regs) & 15) == 0, "FXSAVE area alignment");

/* the scheduler tick */
#define SCHED_ARCH_TIMER_IRQ AU_IRQ_TIMER

#define X64_RFLAGS_RESERVED 0x2

static inline void schedArchFxsave(uint8_t* area) {
	__asm__ volatile("fxsave64 (%0)" ::"r"(area) : "memory");
}

static inline void schedArchFxrstor(const uint8_t* area) {
	__asm__ volatile("fxrstor64 (%0)" ::"r"(area) : "memory");
}

/* a clean FPU image: x87 control word 0x37F, MXCSR 0x1F80 (all SSE
 * exceptions masked, round to nearest) */
static inline void schedArchInitFpu(AuThread* t) {
	memset(t->fp_regs, 0, sizeof(t->fp_regs));
	*(uint16_t*)&t->fp_regs[0] = 0x037F;
	*(uint32_t*)&t->fp_regs[24] = 0x1F80;
	*(uint32_t*)&t->fp_regs[28] = 0xFFFF; /* MXCSR_MASK */
}

/* does resuming a stored (justStored) context continue kernel code? */
static inline bool schedArchResumesInKernel(AuThread* t) {
	X64Registers* frame = (X64Registers*)t->sp;
	return (frame->cs & 3) == 0;
}

/* first run state of a kernel thread: interrupts enabled */
static inline void schedArchInitKthread(AuThread* t, void (*entry)(uint64_t)) {
	t->rip = (uint64_t)entry;
	t->rflags = X64_RFLAGS_RESERVED | X86_RFLAGS_IF;
	schedArchInitFpu(t);
}

/* first run state of a sub thread (AuProcessEntSubThread): interrupts
 * masked until it is in user mode */
static inline void schedArchInitSubKthread(AuThread* t, void (*entry)(uint64_t)) {
	t->rip = (uint64_t)entry;
	t->rflags = X64_RFLAGS_RESERVED;
	schedArchInitFpu(t);
}

/* the kernel stack is set up: user mode of this thread enters at its top */
static inline void schedArchInitStack(AuThread* t) {
	t->kstack_top = t->originalKSp & ~0xFULL;
}

/* store the context an exception frame interrupted: the frame holds every
 * register already, keep the FPU frame the entry saved below it and the
 * user FS base */
static inline void schedArchSaveInterrupted(AuThread* runThr, AuRegisters* regs) {
	runThr->justStored = true;
	memcpy(runThr->fp_regs, X64ExceptionFpFrame(regs)->fxsave, sizeof(runThr->fp_regs));
	if (runThr->threadType & THREAD_LEVEL_USER)
		runThr->linux_tls = x64_read_msr(IA32_FS_BASE);
}

static inline void schedArchRestoreFp(AuThread* t) {
	schedArchFxrstor(t->fp_regs);
}

/* the next thread's FPU, its TLS and the kernel stack its user mode
 * enters on (TSS.RSP0 for interrupts, the SYSCALL stack) */
static inline void schedArchRestoreState(AuThread* next) {
	schedArchFxrstor(next->fp_regs);
	X64PerCPU* p = AuGetPerCPU();
	p->tss.rsp0 = next->kstack_top;
	p->syscall_kstack = next->kstack_top;
	if (next->threadType & THREAD_LEVEL_USER)
		x64_write_msr(IA32_FS_BASE, next->linux_tls);
}

static inline void schedArchResumeParked(AuThread* next) {
	x64_restore_sp(next);
}

static inline void schedArchFirstRun(AuThread* t) {
	x64_first_run(t);
}

static inline void schedArchResumeFrame(AuThread* next, AuRegisters* frame) {
	(void)next;
	x64_resume_frame(frame);
}

/* AuScheduleNext: save the parked thread's FPU and TLS, then reschedule
 * this core right after the switch to idle (a self IPI, taken as soon as
 * the idle loop unmasks interrupts) */
static inline void schedArchParkSave(AuThread* storeThr) {
	schedArchFxsave(storeThr->fp_regs);
	if (storeThr->threadType & THREAD_LEVEL_USER)
		storeThr->linux_tls = x64_read_msr(IA32_FS_BASE);
	AuSendIPI(AuGetCPUNum(), AU_IPI_RESCHED);
}

static inline void schedArchParkSwitch(AuThread* storeThr, AuThread* idle) {
	x64_schedule_init(storeThr, idle);
}

static inline void schedArchStartPrepare(void) {
	x64_flush_tlb_local_all();
}

/* the local APIC timer needs no routing */
static inline void schedArchTimerEnableLocal(void) {}

static inline void schedArchCpuRelax(void) {
	x64_pause();
}

#endif
