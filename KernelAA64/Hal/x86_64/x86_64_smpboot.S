/**
* @file x86_64_smpboot.S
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
 * Secondary core start (Hal/x86_64/x86_64_smp.c copies this to physical
 * X64_SMP_TRAMPOLINE and points the STARTUP IPI at it): real mode ->
 * protected mode -> long mode on a temporary root that identity maps the
 * trampoline and shares the kernel half, then into the kernel at the
 * entry of the parameter block with its stack and logical cpu number.
 */

.intel_syntax noprefix

#define TRAMP_BASE 0x8000
/* parameter block, filled per core by x86_64_smp.c */
#define PARAM_CR3	0xF00
#define PARAM_STACK 0xF08
#define PARAM_ENTRY 0xF10
#define PARAM_CPU	0xF18

#define REL(x) (TRAMP_BASE + ((x) - x64_smp_trampoline))

.text
.balign 16
.global x64_smp_trampoline
x64_smp_trampoline:
.code16
	cli
	cld
	xor ax, ax
	mov ds, ax
	mov es, ax
	mov ss, ax
	.byte 0x0F, 0x01, 0x16			/* lgdt [disp16] */
	.word REL(tramp_gdt_ptr)
	mov eax, cr0
	or eax, 1
	mov cr0, eax
	.byte 0x66, 0xEA			/* ljmpl 0x08:pm32 */
	.long REL(tramp_pm32)
	.word 0x08

.code32
tramp_pm32:
	mov ax, 0x10
	mov ds, ax
	mov es, ax
	mov ss, ax
	mov eax, cr4
	or eax, (1 << 5) | (1 << 7)	/* PAE, PGE */
	mov cr4, eax
	mov eax, dword ptr [TRAMP_BASE + PARAM_CR3]
	mov cr3, eax
	mov ecx, 0xC0000080			/* EFER: LME, NXE, SCE */
	rdmsr
	or eax, (1 << 8) | (1 << 11) | 1
	wrmsr
	mov eax, cr0
	or eax, 0x80010001			/* PG, WP, PE */
	mov cr0, eax
	.byte 0xEA					/* ljmp 0x18:lm64 */
	.long REL(tramp_lm64)
	.word 0x18

.code64
tramp_lm64:
	mov ax, 0x10
	mov ds, ax
	mov es, ax
	mov ss, ax
	mov rsp, qword ptr [TRAMP_BASE + PARAM_STACK]
	mov rcx, qword ptr [TRAMP_BASE + PARAM_CPU]
	mov rax, qword ptr [TRAMP_BASE + PARAM_ENTRY]
	push 0
	jmp rax

.balign 8
tramp_gdt:
	.quad 0
	.quad 0x00CF9A000000FFFF		/* 0x08 32 bit code */
	.quad 0x00CF92000000FFFF		/* 0x10 data */
	.quad 0x00AF9A000000FFFF		/* 0x18 64 bit code */
tramp_gdt_end:
tramp_gdt_ptr:
	.word tramp_gdt_end - tramp_gdt - 1
	.long REL(tramp_gdt)

.global x64_smp_trampoline_end
x64_smp_trampoline_end:
