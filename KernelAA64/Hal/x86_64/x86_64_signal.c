/**
* @file x86_64_signal.c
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

/*
 * x86_64 signal frames (signal.c / Serv/thrserv.c keep the AArch64 ones).
 *
 * Delivery: the interrupted user frame is saved whole in thread->signal,
 * the frame resumes at the handler with the signal number in rcx (MS x64
 * ABI arg0) on a stack laid out as if the handler had been called from the
 * signal trampoline (0xD0000000: mov eax, SYS_SIGNAL_RETURN; syscall).
 * Return: SYS_SIGNAL_RETURN puts the saved frame back over its own
 * syscall frame, so the syscall exit resumes the interrupted code.
 */

#include <Hal/x86_64/x86_64_cpu.h>
#include <Hal/x86_64/x86_64_sched.h>
#include <fixup.h>
#include <string.h>

bool X64SignalSetupFrame(AuThread* t, int signo) {
	if (!t->justStored || !t->sp)
		return false;
	X64Registers* f = (X64Registers*)t->sp;
	if (!X64FrameFromUser(f))
		return false;
	memcpy(&t->signal.regs, f, sizeof(X64Registers));
	t->signal.elr_el1 = f->rip;
	/* below what the interrupted code had on its stack, 16 byte aligned;
	 * then home space and the return address: rsp % 16 == 8 at entry */
	uint64_t top = (f->rsp - 64) & ~0xFULL;
	uint64_t rsp = top - 32 - 8;
	uint64_t ret = t->signal.sigret_address;
	if (__bordoisila_copy_to_user((void*)rsp, &ret, sizeof(ret)) != 0)
		return false;
	f->rsp = rsp;
	f->rip = (uint64_t)t->sigs[signo];
	f->rcx = (uint64_t)signo;
	return true;
}

/* the result is the interrupted rax: the syscall dispatcher stores it as
 * the return value, which leaves rax as it was */
uint64_t X64SignalReturn(AuThread* t) {
	X64Registers* regs = t ? t->syscall_regs : NULL;
	if (!regs)
		return 0;
	memcpy(regs, &t->signal.regs, sizeof(X64Registers));
	/* never return to anything but user mode */
	regs->cs = X64_USER_CS;
	regs->ss = X64_USER_SS;
	regs->rflags = (regs->rflags & 0xCD5) | 0x202;
	return regs->rax;
}
