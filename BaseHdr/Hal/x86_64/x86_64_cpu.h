/**
* @file x86_64_cpu.h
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

#ifndef __X86_64_CPU_H__
#define __X86_64_CPU_H__

#include <stdint.h>
#if defined(__GNUC__) || defined(__clang__)
#ifndef __cplusplus
#include <stdbool.h>
#endif
#endif
#include <aurora.h>
#include <time.h>

/* segment selectors, see Hal/x86_64/x86_64_gdt.c. The order (kernel code,
 * kernel data, user data, user code) is the one SYSCALL/SYSRET needs */
#define X64_KERNEL_CS 0x08
#define X64_KERNEL_SS 0x10
#define X64_USER_SS	  (0x18 | 3)
#define X64_USER_CS	  (0x20 | 3)
#define X64_TSS_SEL	  0x28

/*
 * X64Registers -- the register frame every interrupt, exception and
 * syscall builds on the kernel stack (Hal/x86_64/x86_64_vector.S). The
 * lowest address is r15; the hardware IRET frame sits on top. 176 bytes,
 * so it starts 16 byte aligned and the FXSAVE frame (X64FpFrame) is put
 * directly below it, exactly like AA64FpFrame below AA64Registers.
 */
typedef struct _x64_regs_ {
	uint64_t r15; //0
	uint64_t r14; //8
	uint64_t r13; //16
	uint64_t r12; //24
	uint64_t r11; //32
	uint64_t r10; //40
	uint64_t r9;  //48
	uint64_t r8;  //56
	uint64_t rbp; //64
	uint64_t rdi; //72
	uint64_t rsi; //80
	uint64_t rdx; //88
	uint64_t rcx; //96
	uint64_t rbx; //104
	uint64_t rax; //112
	uint64_t vector; //120 -- interrupt vector, X64_VECTOR_SYSCALL for syscall
	uint64_t error;	 //128 -- error code, 0 when the vector has none
	/* hardware IRET frame */
	uint64_t rip;	 //136
	uint64_t cs;	 //144
	uint64_t rflags; //152
	uint64_t rsp;	 //160
	uint64_t ss;	 //168
} X64Registers;

/* vector number recorded in frames built by the SYSCALL entry */
#define X64_VECTOR_SYSCALL 0x100

typedef struct AU_ALIGN(16) _x64_fp_frame_ {
	uint8_t fxsave[512];
} X64FpFrame;

#if defined(__cplusplus)
static_assert(sizeof(X64Registers) == 176, "x86_64 register frame layout changed");
static_assert(sizeof(X64FpFrame) == 512, "x86_64 FP frame layout changed");
#else
_Static_assert(sizeof(X64Registers) == 176, "x86_64 register frame layout changed");
_Static_assert(sizeof(X64FpFrame) == 512, "x86_64 FP frame layout changed");
#endif

/* the architecture neutral names the shared kernel code uses */
typedef X64Registers AuRegisters;
typedef X64FpFrame AuFpFrame;

static inline X64FpFrame* X64ExceptionFpFrame(X64Registers* regs) {
	return (X64FpFrame*)((uint8_t*)regs - sizeof(X64FpFrame));
}

/* did the frame interrupt user mode? */
static inline int X64FrameFromUser(X64Registers* regs) {
	return (regs->cs & 3) == 3;
}

/*
 * Xeneva x86_64 system call ABI (user stubs in Libs/XEClib/_callbase_x86_64.S):
 *   rax = number, r10 = arg0, rdx = arg1, r8 = arg2, r9 = arg3,
 *   r12 = arg4, r13 = arg5; result in rax. The kernel preserves every
 *   register but rax, rcx and r11 (SYSCALL clobbers those two).
 */
#define AU_REGS_SYSCALL_NUM(r) ((r)->rax)
#define AU_REGS_ARG0(r)		   ((r)->r10)
#define AU_REGS_ARG1(r)		   ((r)->rdx)
#define AU_REGS_ARG2(r)		   ((r)->r8)
#define AU_REGS_ARG3(r)		   ((r)->r9)
#define AU_REGS_ARG4(r)		   ((r)->r12)
#define AU_REGS_ARG5(r)		   ((r)->r13)
#define AU_REGS_SET_RETURN(r, v)                                                                   \
	do {                                                                                           \
		(r)->rax = (uint64_t)(v);                                                                  \
	} while (0)

/* Linux x86_64 ABI (PROCESS_TYPE_LINUX): rax = number, rdi, rsi, rdx, r10,
 * r8, r9; result in rax */
#define AU_REGS_LINUX_NUM(r)		   ((r)->rax)
#define AU_REGS_LINUX_ARG0(r)		   ((r)->rdi)
#define AU_REGS_LINUX_ARG1(r)		   ((r)->rsi)
#define AU_REGS_LINUX_ARG2(r)		   ((r)->rdx)
#define AU_REGS_LINUX_ARG3(r)		   ((r)->r10)
#define AU_REGS_LINUX_ARG4(r)		   ((r)->r8)
#define AU_REGS_LINUX_ARG5(r)		   ((r)->r9)
#define AU_REGS_LINUX_SET_RETURN(r, v) AU_REGS_SET_RETURN(r, v)

/*
 * CPU bring up, under the HAL entry names init.c calls on every
 * architecture (Hal/x86_64/x86_64_cpu.c):
 */

/**
 * @brief AA64CpuInitialize -- boot core: GDT, TSS, IDT, FPU/SSE, PAT, NX
 */
extern void AA64CpuInitialize();

/**
 * @brief AA64CPUPostInitialize -- ACPI tables, local APIC, I/O APICs, the
 * time base (TSC) and the SYSCALL entry (needs the heap)
 */
extern void AA64CPUPostInitialize(KERNEL_BOOT_INFO* info);

/**
 * @brief X64CpuInitializeAP -- per core setup of a secondary core
 */
extern void X64CpuInitializeAP(uint32_t cpu_num);

/* load the shared IDT and enable SSE on the calling core */
extern void X64CpuLoadIDT();
extern void X64CpuEnableFeatures();

/**
 * @brief AA64SleepUS -- busy wait on the time base
 * @param us -- microseconds to sleep
 */
AU_EXTERN AU_EXPORT void AA64SleepUS(uint32_t us);

/**
 * @brief AA64SleepMS -- busy wait on the time base
 * @param ms -- milliseconds to sleep
 */
AU_EXTERN AU_EXPORT void AA64SleepMS(uint32_t ms);

/**
 * @brief AuSyscallHandler / AuSyscallFast -- the shared system call
 * dispatcher (Hal/systable.c); AuSyscallFast handles the BKL free calls
 */
extern void AuSyscallHandler(X64Registers* regs);
extern bool AuSyscallFast(X64Registers* regs);

/**
 * @brief AA64CPUGetFreqencyHz -- time base frequency (TSC)
 */
extern uint64_t AA64CPUGetFreqencyHz();

/* the time base (TSC) frequency in Hz, set by x86_64_timer.c */
extern uint64_t _x64_tsc_hz;

/* syscall/exception frame that a user thread runs its current syscall on */
extern X64Registers* AA64GetCurrentRegCtx();

#endif
