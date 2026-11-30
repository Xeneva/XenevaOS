/**
* @file x86_64_exception.c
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
 * x86_64 exceptions and the C side of the SYSCALL entry. The policy is the
 * one of the AArch64 sync_el1_handler (Hal/vector.c): entries from user
 * mode take the BKL; a fault in user mode kills the process; a kernel
 * fault on a user access recovers through the fixup table; anything else
 * is a kernel bug: dump and halt.
 */

#include <Hal/x86_64/x86_64_cpu.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_irq.h>
#include <Hal/x86_64/x86_64_sched.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Sync/bkl.h>
#include <Drivers/uart.h>
#include <Mm/vmarea.h>
#include <Mm/pmmngr.h>
#include <process.h>
#include <bootdiag.h>
#include <audrv.h>
#include <fixup.h>
#include <aucon.h>
#include <_null.h>

static const char* x64ExceptionName(uint64_t v) {
	static const char* names[32] = {"divide error",
									"debug",
									"NMI",
									"breakpoint",
									"overflow",
									"bound range",
									"invalid opcode",
									"device not available",
									"double fault",
									"coprocessor overrun",
									"invalid TSS",
									"segment not present",
									"stack fault",
									"general protection",
									"page fault",
									"reserved",
									"x87 floating point",
									"alignment check",
									"machine check",
									"SIMD floating point",
									"virtualization",
									"control protection",
									"reserved",
									"reserved",
									"reserved",
									"reserved",
									"reserved",
									"reserved",
									"hypervisor injection",
									"VMM communication",
									"security",
									"reserved"};
	return v < 32 ? names[v] : "?";
}

void AuDumpRegisters(AuThread* thr, AuRegisters* regs) {
	UARTDebugOut("===REGISTER DUMP===\r\n");
	UARTDebugOut("rax: %x rbx: %x rcx: %x rdx: %x \r\n", regs->rax, regs->rbx, regs->rcx, regs->rdx);
	UARTDebugOut("rsi: %x rdi: %x rbp: %x rsp: %x \r\n", regs->rsi, regs->rdi, regs->rbp, regs->rsp);
	UARTDebugOut("r8: %x r9: %x r10: %x r11: %x \r\n", regs->r8, regs->r9, regs->r10, regs->r11);
	UARTDebugOut("r12: %x r13: %x r14: %x r15: %x \r\n", regs->r12, regs->r13, regs->r14, regs->r15);
	UARTDebugOut("rip: %x cs: %x rflags: %x ss: %x \r\n", regs->rip, regs->cs, regs->rflags, regs->ss);
	(void)thr;
}

static void x64Halt(void) {
	for (;;) {
		mask_irqs();
		__asm__ volatile("hlt");
	}
}

static void x64ExceptionHandler(X64Registers* regs) {
	bool from_user = X64FrameFromUser(regs);
	uint64_t vec = regs->vector;

	/* a page fault on a user access from kernel code: the fixup table */
	if (!from_user && (vec == 14 || vec == 13)) {
		uint64_t fixup = __search_fixup_table(regs->rip);
		if (fixup) {
			regs->rip = fixup;
			return;
		}
	}

	if (from_user)
		AuBKLLock();

	AuBootDiagFail();
	uint64_t cr2 = x64_read_cr2();
	UARTDebugOut("=======Exception occured: %s (%d)========= \r\n", x64ExceptionName(vec),
				 (int)vec);
	UARTDebugOut("Fault Address (CR2): %x \r\n", cr2);
	UARTDebugOut("Fault Instruction (RIP): %x \r\n", regs->rip);
	UARTDebugOut("Error code : %x, from %s mode \r\n", regs->error, from_user ? "user" : "kernel");
	if (vec == 14) {
		UARTDebugOut("page fault: %s, %s, %s%s \r\n",
					 (regs->error & 1) ? "protection" : "not present",
					 (regs->error & 2) ? "write" : "read", (regs->error & 4) ? "user" : "kernel",
					 (regs->error & 16) ? ", instruction fetch" : "");
	}

	/** check if the fault occured on drivers **/
	AuDriver* drv = AuDrvManagerCheckFault(regs->rip);
	if (drv) {
		UARTDebugOut("======CRASH in Kernel Driver====== \r\n");
		AuDrvCatchFault(drv, regs->rip);
	}

	AuThread* currthr = AuGetCurrentThread();
	if (currthr) {
		UARTDebugOut("Current Thread: %s \r\n", currthr->name);
		AuDumpRegisters(currthr, regs);
	} else {
		AuDumpRegisters(NULL, regs);
	}

	AuProcess* proc = NULL;
	if (currthr) {
		proc = AuProcessFindThread(currthr);
		if (!proc)
			proc = AuProcessFindSubThread(currthr);
	}
	AuVMArea* vma = proc ? AuVMAreaGet(proc, regs->rip) : NULL;
	if (vma)
		UARTDebugOut("VMA Start -> %x, offset %x \r\n", vma->start, regs->rip - vma->start);

	if (from_user) {
		/* kill the process instead of hanging the whole machine */
		UARTDebugOut("[aurora]: user mode fault, killing the faulting process \r\n");
		if (currthr) {
			if (proc)
				AuProcessExit(proc, false);
			if (currthr->state != THREAD_STATE_KILLABLE)
				AuThreadMoveToTrash(currthr);
		}
		AuScheduleThread(regs);
		AuBKLUnlock();
		return;
	}

	UARTDebugOut("[aurora]: kernel failed to recover from the exception, halting \r\n");
	x64Halt();
}

/**
 * @brief x64_interrupt_dispatch -- C entry of every IDT vector
 * (x86_64_vector.S)
 */
void x64_interrupt_dispatch(X64Registers* regs) {
	if (regs->vector < 32) {
		x64ExceptionHandler(regs);
		return;
	}
	X64IrqDispatch(regs);
}

/**
 * @brief x64_syscall_dispatch -- C entry of SYSCALL (x86_64_vector.S),
 * interrupts masked. A handful of syscalls have their own locking and
 * skip the BKL, the rest run under it; a syscall that switches away hands
 * its BKL depth over in the scheduler.
 */
void x64_syscall_dispatch(X64Registers* regs) {
	if (AuSyscallFast(regs))
		return;
	AuBKLLock();
	AuSyscallHandler(regs);
	AuBKLUnlock();
}
