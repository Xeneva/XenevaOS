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
 * x86_64 counterparts of the AArch64 assembly the user programs carry in
 * their own directories (crt_arm64.s & co, _fastcpy_arm64.s): on x86_64
 * Libs/arch.mk drops those from a program's sources and these come from
 * XEClib instead.
 */

.intel_syntax noprefix
.text

/* program entry (-entry:_aumain): the kernel leaves argc at [rsp] and argv
 * at [rsp + 8], rsp 16 byte aligned (KernelAA64/loader.c) */
.global _aumain
_aumain:
	mov rcx, qword ptr [rsp]
	mov rdx, qword ptr [rsp + 8]
	sub rsp, 32
	call main
	mov rcx, rax
	call _KeProcessExit
1:
	jmp 1b

/* void _fastcpy(void* dst, const void* src, size_t n) */
.global _fastcpy
_fastcpy:
	push rdi
	push rsi
	mov rdi, rcx
	mov rsi, rdx
	mov rcx, r8
	rep movsb
	pop rsi
	pop rdi
	ret

/* _AuConOut (Process/Deodhai/_fastcpy_arm64.s): system call 45 */
.global _AuConOut
_AuConOut:
	mov r10, rcx
	mov eax, 45
	syscall
	ret
