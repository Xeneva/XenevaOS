/**
* @file sched_types.h
*
* BSD 2-Clause License
*
* Copyright (c) 2022-2025, Manas Kamal Choudhury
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

#ifndef __SCHED_TYPES_H__
#define __SCHED_TYPES_H__

/*
 * Architecture neutral scheduler types: thread states and levels and the
 * user entry block. The architecture thread headers include it before
 * they define their thread structure.
 */

#include <stdint.h>

#define THREAD_STATE_READY			1
#define THREAD_STATE_BLOCKED		3
#define THREAD_STATE_SLEEP			4
#define THREAD_STATE_KILLABLE		5
#define THREAD_STATE_LEFT_IN_KERNEL 6
#define THREAD_STATE_PENDING_SIGNAL 7
#define THREAD_STATE_RUNNING		8

//! Thread levels =========================================================
//! THREAD_LEVEL_KERNEL -- This bit is set when the thread given is kernel mode
//! THREAD_LEVEL_USER -- This bit is set when the thread given is user mode

#define THREAD_LEVEL_KERNEL		 (1 << 0)
#define THREAD_LEVEL_USER		 (1 << 1)
#define THREAD_LEVEL_SUBTHREAD	 (1 << 2)
#define THREAD_LEVEL_MAIN_THREAD (1 << 3)
//! THREAD_LEVEL_NOPROC -- user mode thread that belongs to no process
//! (kernel self tests); it may use the syscall fast path without one
#define THREAD_LEVEL_NOPROC		 (1 << 4)

//#pragma pack(push,1)
/* AuUserEntry structure */
typedef struct _uentry_ {
	uint64_t entrypoint;
	uint64_t rsp;
	uint64_t cs;
	uint64_t ss;
	int num_args;
	uint64_t argvaddr;	 /* user-space VA of argv[] page (for crt0 via stack) */
	uint64_t argvkernel; /* kernel-space VA of argv[] page (for EL1 writes) */
	char** argvs;
	uint64_t stackBase;
	/* PROCESS_TYPE_LINUX aux vector. Zero on a PE process. */
	uint64_t linux_phdr;
	uint16_t linux_phent;
	uint16_t linux_phnum;
	/* a dynamically linked program: it starts in its interpreter (at
	 * linux_base); linux_entry is the program's own entry (AT_ENTRY) */
	uint64_t linux_entry;
	uint64_t linux_base;
	char* linux_execfn; /* AT_EXECFN, kmalloc'd */
	int linux_envc;		/* environment strings, kmalloc'd */
	char** linux_envp;
} AuUserEntry;
//#pragma pack(pop)

#define MAX_SIGNAL_ENTRY 10

#endif
