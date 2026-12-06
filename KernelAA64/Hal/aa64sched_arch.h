/**
* @file aa64sched_arch.h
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

#ifndef __AA64_SCHED_ARCH_H__
#define __AA64_SCHED_ARCH_H__

/*
 * AArch64 steps of the shared scheduler (Hal/sched.c). The x86_64
 * counterpart is Hal/x86_64/x86_64_sched_arch.h; both define the same
 * schedArch* hooks. Kernel private, included by Hal/sched.c only.
 */

#include <Hal/AA64/aa64cpu.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <Hal/AA64/gic.h>
#include <Hal/AA64/sched.h>
#include <Hal/linux_signal.h>

extern void aa64_store_context(AuThread* thr);
extern void store_syscall(AuThread* thr);
extern bool aa64_restore_context(AuThread* thr);
extern void aa64_restore_sp(AuThread* thr);
extern void aa64_schedule_init(AuThread* current, AuThread* init, uint64_t va);
extern void ret_from_syscall(AuThread* thr);
extern void aa64_resume_exception_frame(AuRegisters* regs, uint64_t elr_el1, uint64_t spsr_el1)
	__attribute__((noreturn));
extern void first_time_sex(AuThread* thr);
extern void first_time_sex2(AuThread* thr);

/* the scheduler tick: the virtual timer PPI */
#define SCHED_ARCH_TIMER_IRQ 27

/* does resuming a stored (justStored) context continue kernel code? */
static inline bool schedArchResumesInKernel(AuThread* t) {
	if (t->elr_el1 >= 0xFFFF000000000000ULL)
		return true;
	return (t->spsr_el1 & 0xC) != 0; /* SPSR.M[3:2] = EL */
}

/* first run state of a kernel thread */
static inline void schedArchInitKthread(AuThread* t, void (*entry)(uint64_t)) {
	t->elr_el1 = (uint64_t)entry;
	t->x30 = (uint64_t)entry;
	/* running kernel trampolines at EL1h on their own kernel SP. EL1t wouldve
	 * run on SP_EL0 and aa64_enter_user would yank that stack out from
	 * under it before eret --axiss */
	/* spsr 0x345: EL1h with IRQ unmasked (D/A/F still masked). Kthreads
	 * used to start fully masked (0x3C5), which froze the timer for any
	 * thread that spun before explicitly enabling IRQs; list locking now
	 * makes preemption safe --axiss */
	t->spsr_el1 = 0x345;
}

/* first run state of a sub thread (AuProcessEntSubThread) */
static inline void schedArchInitSubKthread(AuThread* t, void (*entry)(uint64_t)) {
	t->elr_el1 = (uint64_t)entry;
	t->x30 = (uint64_t)entry;
	/* EL1h, DAIF masked. This entry runs AuProcessEntSubThread and then
	 * aa64_enter_user, which installs the EL0 PSTATE. Leaving IRQs unmasked
	 * here (0x345) let the timer preempt a thread that had no exception
	 * frame yet. */
	t->spsr_el1 = 0x3C5;
}

/* the kernel stack of a new thread is set up (t->sp, t->originalKSp) */
static inline void schedArchInitStack(AuThread* t) {
	(void)t;
}

/* store the context an exception frame interrupted into the thread */
static inline void schedArchSaveInterrupted(AuThread* runThr, AuRegisters* regs) {
	runThr->elr_el1 = read_elr_el1();
	runThr->spsr_el1 = read_spsr_el1();
	runThr->x0 = regs->x0;
	runThr->x1 = regs->x1;
	runThr->x2 = regs->x2;
	runThr->x3 = regs->x3;
	runThr->x4 = regs->x4;
	runThr->x5 = regs->x5;
	runThr->x6 = regs->x6;
	runThr->x7 = regs->x7;
	runThr->x8 = regs->x8;
	runThr->x19 = regs->x19;
	runThr->x20 = regs->x20;
	runThr->x21 = regs->x21;
	runThr->x22 = regs->x22;
	runThr->x23 = regs->x23;
	runThr->x24 = regs->x24;
	runThr->x25 = regs->x25;
	runThr->x26 = regs->x26;
	runThr->x27 = regs->x27;
	runThr->x28 = regs->x28;
	runThr->x29 = regs->x29;
	runThr->x30 = regs->x30;
	runThr->linux_tls = aa64_read_tpidr_el0();
	runThr->justStored = true;

	/* The wrapper captured this state before entering C. Saving live q
	 * registers here is too late: IRQ dispatch and timer bookkeeping are
	 * compiled with NEON enabled and may already have clobbered them. */
	AA64FpFrame* interrupted_fp = AA64ExceptionFpFrame(regs);
	memcpy(runThr->fp_regs, interrupted_fp->q, sizeof(runThr->fp_regs));
	runThr->fpcr = interrupted_fp->fpcr;
	runThr->fpsr = interrupted_fp->fpsr;
}

/* FPU state of the thread about to run */
static inline void schedArchRestoreFp(AuThread* t) {
	aa64_restore_fp(t->fp_regs, (uint64_t*)&t->fpcr, (uint64_t*)&t->fpsr);
}

/* everything but the registers the next thread needs before it resumes */
static inline void schedArchRestoreState(AuThread* next) {
	//tlb_flush_vmalle1is();
	aa64_restore_fp(next->fp_regs, (uint64_t*)&next->fpcr, (uint64_t*)&next->fpsr);
	dsb_sy_barrier();

	/* before either resume path: a thread parked in a syscall goes back to
	 * EL0 from there, and its TLS pointer must be its own */
	aa64_set_tpidr_el0(next->linux_tls);
}

/* resume a context parked by AuScheduleNext, never returns */
static inline void schedArchResumeParked(AuThread* next) {
	aa64_restore_sp(next);
}

/* first run of a thread, never returns */
static inline void schedArchFirstRun(AuThread* t) {
	first_time_sex(t);
}

/* resume a context stored from an exception frame, never returns */
static inline void schedArchResumeFrame(AuThread* next, AuRegisters* frame) {
	/* a Linux guest thread going back to EL0 takes its pending signal;
	 * the C that set it up may have used the FP registers */
	if (AuLinuxSignalResume(next, frame))
		schedArchRestoreFp(next);
	aa64_resume_exception_frame(frame, next->elr_el1, next->spsr_el1);
}

/* AuScheduleNext: the parked thread's FPU and TLS state, then make this
 * core reschedule right after the switch to idle */
static inline void schedArchParkSave(AuThread* storeThr) {
	aa64_store_fp(storeThr->fp_regs, &storeThr->fpcr, &storeThr->fpsr);
	/* EL0's thread pointer belongs to this thread too: the user code it
	 * returns to after the syscall reads TLS through it */
	storeThr->linux_tls = aa64_read_tpidr_el0();
	__asm__ volatile("msr cntv_tval_el0, %0\n isb" ::"r"(1ULL));
}

/* park storeThr and continue in idle's loop */
static inline void schedArchParkSwitch(AuThread* storeThr, AuThread* idle) {
	aa64_schedule_init(storeThr, idle, 0);
}

/* AuSchedulerStart, right before the first switch */
static inline void schedArchStartPrepare(void) {
	GICClearPendingIRQ(SCHED_ARCH_TIMER_IRQ);
	tlb_flush_vmalle1is();
}

/* the scheduler timer interrupt of a secondary core */
static inline void schedArchTimerEnableLocal(void) {
	/* the virtual timer and its PPI are banked per core (on the Pi 3 the
	 * GIC calls drive the bcm2836 local interrupt controller) */
	GICEnablePPILocal(SCHED_ARCH_TIMER_IRQ);
}

static inline void schedArchCpuRelax(void) {
	__asm__ volatile("yield");
}

#endif
