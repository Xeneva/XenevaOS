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

#ifndef __LINUX_SIGNAL_H__
#define __LINUX_SIGNAL_H__

/*
 * Linux signals for PROCESS_TYPE_LINUX guests (Hal/linux_signal.c):
 * rt_sigaction, rt_sigprocmask, sigaltstack, kill / tkill / tgkill,
 * rt_sigreturn, and delivery through the arm64 rt_sigframe on the way back
 * to the guest: from a syscall, a fault, or an interrupt.
 */

#include <stdint.h>
#include <process.h>
#include <Hal/AA64/aa64cpu.h>

/* the Linux syscalls this file answers; -ENOSYS (negated) when nr is not one */
int64_t AuLinuxSignalSyscall(AuProcess* proc, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
							 uint64_t a3, AA64Registers* regs, bool* handled);
/* before returning to the guest: a pending, unblocked signal is delivered
 * (its handler entered, or the default action taken) */
void AuLinuxSignalDeliver(AuProcess* proc, AA64Registers* regs);
void AuLinuxSignalFree(AuProcess* proc);
void AuLinuxSignalFork(AuProcess* parent, AuProcess* child, uint64_t parent_tid, uint64_t child_tid);
void AuLinuxSignalExec(AuProcess* proc, uint64_t old_tid, uint64_t new_tid);
void AuLinuxSignalSend(AuProcess* proc, int sig);
void AuLinuxSignalThreadNew(AuProcess* proc, uint64_t parent_tid, uint64_t child_tid);
void AuLinuxSignalThreadGone(AuProcess* proc, uint64_t tid);

/* a fault of the current guest thread (vector.c, kernel lock held): sig
 * with si_code / si_addr, delivered at once. false: not a Linux guest */
bool AuLinuxSignalFault(AA64Registers* regs, int sig, int code, uint64_t addr);

/* the scheduler resuming thr at EL0 from its exception frame: a pending
 * signal is set up in the frame (true: thr->elr_el1 changed, the FP
 * registers have to be loaded again) */
bool AuLinuxSignalResume(AA64Thread* thr, AA64Registers* frame);

#endif
