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

#ifndef __LINUX_PROC_H__
#define __LINUX_PROC_H__

/*
 * Linux processes for PROCESS_TYPE_LINUX guests (Hal/linux_proc.c): fork
 * (clone without CLONE_VM, vfork), execve, wait4, exit status, and the
 * restartable wait every blocking syscall here uses.
 */

#include <stdint.h>
#include <process.h>
#include <Hal/AA64/aa64cpu.h>
#include <Hal/AA64/sched.h>

/* clone without a shared address space (or vfork): the new process's pid */
int64_t AuLinuxFork(AuProcess* parent, AA64Registers* regs, uint64_t flags, uint64_t newsp,
					uint64_t parent_tid, uint64_t tls, uint64_t child_tid);
/* execve: does not return to the caller when it works */
int64_t AuLinuxExecve(AuProcess* proc, const char* upath, char** uargv, char** uenvp);
int64_t AuLinuxWait4(AuProcess* proc, int pid, int* ustatus, int options, uint64_t keep_x0);
/* exit / exit_group(code) or a fatal signal: what wait4 will report */
void AuLinuxSetExitStatus(AuProcess* proc, int status);
/* AuProcessExit calls this for Linux guests: the parent may collect it */
void AuLinuxProcessGone(AuProcess* proc);

/*
 * Waiting without blocking the kernel: a syscall that has nothing yet
 * sleeps one slice and runs again (its svc re-executed), its deadline
 * kept per thread across the runs.
 *   if (ready)                         { AuLinuxWaitDone(); return n; }
 *   if (AuLinuxWaitExpired(nr, ms))    return 0;            (ms < 0: none)
 *   return AuLinuxWaitRestart(x0, slice);
 */
bool AuLinuxWaitExpired(uint64_t nr, int64_t timeout_ms);
void AuLinuxWaitDone(void);
int64_t AuLinuxWaitRestart(uint64_t keep_x0, uint64_t slice_ms);

/*
 * Thread ids as the guest sees them. A process's main thread has its pid
 * as tid (bionic takes getpid() from the main thread's gettid()); other
 * threads have the kernel thread id plus LNX_TID_BIAS, clear of pids.
 */
#define LNX_TID_BIAS 0x100000
uint64_t AuLinuxTid(AuProcess* proc, AA64Thread* t);
AA64Thread* AuLinuxThreadByTid(AuProcess* proc, uint64_t tid);

/* the calling thread ends its process (exit_group, a fatal signal) */
void AuLinuxExitCurrent(AuProcess* proc, AA64Registers* regs);

/* close-on-exec flags of descriptors */
void AuLinuxSetCloexec(AuProcess* proc, int fd, bool on);
bool AuLinuxGetCloexec(AuProcess* proc, int fd);

#endif
