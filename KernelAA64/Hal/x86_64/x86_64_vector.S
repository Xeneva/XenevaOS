/**
* @file x86_64_vector.S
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
 * x86_64 kernel entry and exit, and the context switch primitives of the
 * shared scheduler (Hal/sched.c through Hal/x86_64/x86_64_sched_arch.h).
 *
 * Every interrupt, exception and SYSCALL builds one X64Registers frame
 * (BaseHdr/Hal/x86_64/x86_64_cpu.h) on the kernel stack and saves the FPU
 * (FXSAVE) directly below it before any C runs -- the same contract the
 * AArch64 vectors keep with AA64Registers and AA64FpFrame, so the shared
 * scheduler can treat a frame pointer as the resume point of a thread.
 *
 * GS: the kernel GS base points at this core's X64PerCPU. Entries from
 * user mode swapgs (user GS lives in KERNEL_GS_BASE), exits to user mode
 * swapgs back.
 */

.intel_syntax noprefix

/* X64PerCPU offsets, BaseHdr/Hal/x86_64/x86_64_percpu.h */
#define PCPU_SWITCH_RELEASE 32
#define PCPU_SYSCALL_KSTACK 40
#define PCPU_USER_RSP		48

/* X64Thread offsets, BaseHdr/Hal/x86_64/x86_64_sched.h (asserted in
 * Hal/x86_64/x86_64_sched_arch.h) */
#define THR_RBX			 0
#define THR_RBP			 8
#define THR_R12			 16
#define THR_R13			 24
#define THR_R14			 32
#define THR_R15			 40
#define THR_RDI			 48
#define THR_RSI			 56
#define THR_SP			 64
#define THR_RIP			 72
#define THR_RFLAGS		 80
#define THR_RCX			 88
#define THR_ORIGINAL_KSP 176

#define USER_CS 0x23
#define USER_SS 0x1B

#define VECTOR_SYSCALL 0x100

/* drop the claim this core holds on the thread it just left: the switch
 * is off that thread's stack now (see sched_finish_switch, aa64switch.s).
 * Clobbers rax. */
.macro SWITCH_RELEASE
	mov rax, qword ptr gs:[PCPU_SWITCH_RELEASE]
	test rax, rax
	jz 9f
	mov qword ptr gs:[PCPU_SWITCH_RELEASE], 0
	mov dword ptr [rax], 0
9:
.endm

.macro PUSH_GPRS
	push rax
	push rbx
	push rcx
	push rdx
	push rsi
	push rdi
	push rbp
	push r8
	push r9
	push r10
	push r11
	push r12
	push r13
	push r14
	push r15
.endm

.macro POP_GPRS
	pop r15
	pop r14
	pop r13
	pop r12
	pop r11
	pop r10
	pop r9
	pop r8
	pop rbp
	pop rdi
	pop rsi
	pop rdx
	pop rcx
	pop rbx
	pop rax
.endm

.text

/* ------------------------------------------------------------------
 * IDT stubs: push a dummy error code where the CPU does not, then the
 * vector, then join the common path
 * ------------------------------------------------------------------ */
.macro ISR_NOERR n
	.balign 16
x64_isr_\n:
	push 0
	push \n
	jmp x64_interrupt_common
.endm

.macro ISR_ERR n
	.balign 16
x64_isr_\n:
	push \n
	jmp x64_interrupt_common
.endm

.altmacro
.macro ISR_ONE n
	.if (\n == 8) || (\n == 10) || (\n == 11) || (\n == 12) || (\n == 13) || (\n == 14) || (\n == 17) || (\n == 21) || (\n == 29) || (\n == 30)
		ISR_ERR %n
	.else
		ISR_NOERR %n
	.endif
.endm

.set i, 0
.rept 256
	ISR_ONE %i
	.set i, i + 1
.endr

/* ------------------------------------------------------------------
 * common interrupt/exception path
 * stack on entry: vector, error, rip, cs, rflags, rsp, ss
 * ------------------------------------------------------------------ */
x64_interrupt_common:
	test byte ptr [rsp + 24], 3
	jz 1f
	swapgs
1:
	PUSH_GPRS
	mov rbx, rsp			/* rbx: the frame, callee saved across the call */
	sub rsp, 512
	fxsave64 [rsp]
	cld
	mov rcx, rbx
	sub rsp, 32
	call x64_interrupt_dispatch
	add rsp, 32
	fxrstor64 [rsp]
	add rsp, 512
	jmp x64_exit_frame

/* rsp = an X64Registers frame: pop it and return to what it interrupted */
x64_exit_frame:
	POP_GPRS
	add rsp, 16				/* vector, error */
	test byte ptr [rsp + 8], 3
	jz 2f
	swapgs
2:
	iretq

/* ------------------------------------------------------------------
 * SYSCALL entry (IA32_LSTAR). rcx = user rip, r11 = user rflags,
 * interrupts masked by IA32_SFMASK. Builds the same frame as an
 * interrupt from user mode, on this thread's kernel stack.
 * ------------------------------------------------------------------ */
.global x64_syscall_entry
x64_syscall_entry:
	swapgs
	mov qword ptr gs:[PCPU_USER_RSP], rsp
	mov rsp, qword ptr gs:[PCPU_SYSCALL_KSTACK]
	push USER_SS
	push qword ptr gs:[PCPU_USER_RSP]
	push r11
	push USER_CS
	push rcx
	push 0
	push VECTOR_SYSCALL
	PUSH_GPRS
	mov rbx, rsp
	sub rsp, 512
	fxsave64 [rsp]
	cld
	mov rcx, rbx
	sub rsp, 32
	call x64_syscall_dispatch
	add rsp, 32
	fxrstor64 [rsp]
	add rsp, 512
	jmp x64_exit_frame

/* ------------------------------------------------------------------
 * scheduler switch primitives
 * ------------------------------------------------------------------ */

/* void x64_resume_frame(X64Registers* frame): resume a thread stored from
 * an exception frame (its FPU state is already restored) */
.global x64_resume_frame
x64_resume_frame:
	mov rsp, rcx
	SWITCH_RELEASE
	jmp x64_exit_frame

/* void x64_first_run(X64Thread* t): first run of a thread, at t->rip on
 * t->sp, with t->rflags, argument t->rcx. The stack is set up as if the
 * entry had been called: a 0 return address, rsp % 16 == 8 */
.global x64_first_run
x64_first_run:
	mov rsp, qword ptr [rcx + THR_SP]
	SWITCH_RELEASE
	mov rbx, qword ptr [rcx + THR_RBX]
	mov rbp, qword ptr [rcx + THR_RBP]
	mov r12, qword ptr [rcx + THR_R12]
	mov r13, qword ptr [rcx + THR_R13]
	mov r14, qword ptr [rcx + THR_R14]
	mov r15, qword ptr [rcx + THR_R15]
	mov rdi, qword ptr [rcx + THR_RDI]
	mov rsi, qword ptr [rcx + THR_RSI]
	mov rdx, qword ptr [rcx + THR_RIP]
	mov rax, qword ptr [rcx + THR_RFLAGS]
	mov rcx, qword ptr [rcx + THR_RCX]
	push 0
	push rax
	popfq
	jmp rdx

/* void x64_schedule_init(X64Thread* store, X64Thread* idle): park the
 * caller (callee saved registers on its stack, the stack in store->sp)
 * and enter idle's loop fresh on its stable originalKSp, see
 * aa64_schedule_init. x64_restore_sp resumes the parked context. */
.global x64_schedule_init
x64_schedule_init:
	push rbp
	push rbx
	push rdi
	push rsi
	push r12
	push r13
	push r14
	push r15
	mov qword ptr [rcx + THR_SP], rsp
	mov rsp, qword ptr [rdx + THR_ORIGINAL_KSP]
	and rsp, -16
	SWITCH_RELEASE
	push 0					/* AuIdleLoop never returns */
	jmp AuIdleLoop

/* void x64_restore_sp(X64Thread* t): resume a context parked by
 * x64_schedule_init; returns from that call with interrupts masked */
.global x64_restore_sp
x64_restore_sp:
	mov rsp, qword ptr [rcx + THR_SP]
	SWITCH_RELEASE
	pop r15
	pop r14
	pop r13
	pop r12
	pop rsi
	pop rdi
	pop rbx
	pop rbp
	mov qword ptr [rcx + THR_SP], rsp
	ret

/* void aa64_enter_user(uint64_t stack, uint64_t entry, uint64_t arg):
 * leave the current kernel thread for user mode at entry on stack, arg in
 * rcx (MS x64 ABI arg0). The kernel stack user mode enters on was set by
 * the scheduler (TSS.RSP0 and the SYSCALL stack). */
.global aa64_enter_user
aa64_enter_user:
	cli
	push USER_SS
	push rcx
	push 0x202				/* IF set */
	push USER_CS
	push rdx
	mov rcx, r8
	xor eax, eax
	xor edx, edx
	xor ebx, ebx
	xor esi, esi
	xor edi, edi
	xor ebp, ebp
	xor r8d, r8d
	xor r9d, r9d
	xor r10d, r10d
	xor r11d, r11d
	xor r12d, r12d
	xor r13d, r13d
	xor r14d, r14d
	xor r15d, r15d
	swapgs
	iretq

/* ------------------------------------------------------------------
 * signal return trampoline, copied (one page) to every address space at
 * 0xD0000000 by AuSignalInitializeTrampoline: the return address of a
 * signal handler. Page sized and aligned so the copy never reads past it.
 * ------------------------------------------------------------------ */
.balign 4096
.global x64_signal_return
x64_signal_return:
	mov eax, 24				/* SYS_SIGNAL_RETURN */
	syscall
	ud2
.balign 4096

/* ------------------------------------------------------------------
 * the IDT stub table, read by Hal/x86_64/x86_64_cpu.c
 * ------------------------------------------------------------------ */
.section .rdata, "dr"
.balign 8
.global x64_isr_table
x64_isr_table:
.macro ISR_ADDR n
	.quad x64_isr_\n
.endm
.set i, 0
.rept 256
	ISR_ADDR %i
	.set i, i + 1
.endr
