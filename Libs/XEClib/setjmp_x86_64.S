/**
* BSD 2-Clause License
*
* Copyright (c) 2023-2025, Manas Kamal Choudhury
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
 * setjmp/longjmp, x86_64 (Microsoft x64 ABI): the callee saved state --
 * rbx, rbp, rdi, rsi, r12-r15, rsp, the return address, xmm6-xmm15, MXCSR
 * and the x87 control word. jmp_buf is 256 bytes on x86_64 (setjmp.h).
 */

.intel_syntax noprefix
.text

/* int setjmp(jmp_buf env) */
.global setjmp
setjmp:
	mov qword ptr [rcx + 0], rbx
	mov qword ptr [rcx + 8], rbp
	mov qword ptr [rcx + 16], rdi
	mov qword ptr [rcx + 24], rsi
	mov qword ptr [rcx + 32], r12
	mov qword ptr [rcx + 40], r13
	mov qword ptr [rcx + 48], r14
	mov qword ptr [rcx + 56], r15
	lea rdx, [rsp + 8]
	mov qword ptr [rcx + 64], rdx
	mov rdx, qword ptr [rsp]
	mov qword ptr [rcx + 72], rdx
	movdqu xmmword ptr [rcx + 80], xmm6
	movdqu xmmword ptr [rcx + 96], xmm7
	movdqu xmmword ptr [rcx + 112], xmm8
	movdqu xmmword ptr [rcx + 128], xmm9
	movdqu xmmword ptr [rcx + 144], xmm10
	movdqu xmmword ptr [rcx + 160], xmm11
	movdqu xmmword ptr [rcx + 176], xmm12
	movdqu xmmword ptr [rcx + 192], xmm13
	movdqu xmmword ptr [rcx + 208], xmm14
	movdqu xmmword ptr [rcx + 224], xmm15
	stmxcsr dword ptr [rcx + 240]
	fnstcw word ptr [rcx + 244]
	xor eax, eax
	ret

/* void longjmp(jmp_buf env, int val): setjmp returns val, 1 for 0 */
.global longjmp
longjmp:
	mov eax, edx
	test eax, eax
	jnz 1f
	mov eax, 1
1:
	mov rbx, qword ptr [rcx + 0]
	mov rbp, qword ptr [rcx + 8]
	mov rdi, qword ptr [rcx + 16]
	mov rsi, qword ptr [rcx + 24]
	mov r12, qword ptr [rcx + 32]
	mov r13, qword ptr [rcx + 40]
	mov r14, qword ptr [rcx + 48]
	mov r15, qword ptr [rcx + 56]
	movdqu xmm6, xmmword ptr [rcx + 80]
	movdqu xmm7, xmmword ptr [rcx + 96]
	movdqu xmm8, xmmword ptr [rcx + 112]
	movdqu xmm9, xmmword ptr [rcx + 128]
	movdqu xmm10, xmmword ptr [rcx + 144]
	movdqu xmm11, xmmword ptr [rcx + 160]
	movdqu xmm12, xmmword ptr [rcx + 176]
	movdqu xmm13, xmmword ptr [rcx + 192]
	movdqu xmm14, xmmword ptr [rcx + 208]
	movdqu xmm15, xmmword ptr [rcx + 224]
	ldmxcsr dword ptr [rcx + 240]
	fldcw word ptr [rcx + 244]
	mov rsp, qword ptr [rcx + 64]
	jmp qword ptr [rcx + 72]
