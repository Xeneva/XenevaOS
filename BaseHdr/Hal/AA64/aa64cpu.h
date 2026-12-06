/**
* @file aa64cpu.h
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

#ifndef __AA64_CPU_H__
#define __AA64_CPU_H__

#include <stdint.h>
#include <aurora.h>
#include <time.h>

#define CPU_IMPLEMENTER_ARM			  0x41
#define CPU_IMPLEMENTER_BROADCOM	  0x42
#define CPU_IMPLEMENTER_CAVIUM		  0x43
#define CPU_IMPLEMENTER_FUJITSU		  0x46
#define CPU_IMPLEMENTER_INTEL		  0x49
#define CPU_IMPLEMENTER_APPLIED_MICRO 0x50
#define CPU_IMPLEMENTER_QUALCOMM	  0x51
#define CPU_IMPLEMENTER_MARVELL		  0x56
#define CPU_IMPLEMENTER_APPLE		  0x61

//#pragma pack(push,1)
typedef struct _aa64_regs_ {
	int64_t elr;
	int64_t spsr;
	int64_t x30;   //0
	int64_t EL0SP; //8
	int64_t x28;   //16
	int64_t x29;   //24
	int64_t x26;   //32
	int64_t x27;   //40
	int64_t x24;   //48
	int64_t x25;   //56
	int64_t x22;   //64
	int64_t x23;   //72
	int64_t x20;   //80
	int64_t x21;   //88
	int64_t x18;   //96
	int64_t x19;   //104
	int64_t x16;   //112
	int64_t x17;   //120
	int64_t x14;   //128
	int64_t x15;   //136
	int64_t x12;   //144
	int64_t x13;   //152
	int64_t x10;   //160
	int64_t x11;   //168
	int64_t x8;	   //176
	int64_t x9;	   //184
	int64_t x6;	   //192
	int64_t x7;	   //200
	int64_t x4;	   //208
	int64_t x5;	   //216
	int64_t x2;	   //224
	int64_t x3;	   //232
	int64_t x0;	   //240
	int64_t x1;	   //248
} AA64Registers;
//#pragma pack(pop)

/* Saved immediately on exception entry, before any C code can use NEON/FP.
 * The assembly wrappers place this frame directly below AA64Registers. */
typedef struct AU_ALIGN(16) _aa64_fp_frame_ {
	uint8_t q[32][16];
	uint64_t fpcr;
	uint64_t fpsr;
} AA64FpFrame;

#if defined(__cplusplus)
static_assert(sizeof(AA64Registers) == 272, "AA64 register frame layout changed");
static_assert(sizeof(AA64FpFrame) == 528, "AA64 FP frame layout changed");
#else
_Static_assert(sizeof(AA64Registers) == 272, "AA64 register frame layout changed");
_Static_assert(sizeof(AA64FpFrame) == 528, "AA64 FP frame layout changed");
#endif

static inline AA64FpFrame* AA64ExceptionFpFrame(AA64Registers* regs) {
	return (AA64FpFrame*)((uint8_t*)regs - sizeof(AA64FpFrame));
}

/* the architecture neutral names the shared kernel code uses */
typedef AA64Registers AuRegisters;
typedef AA64FpFrame AuFpFrame;

/*
 * Xeneva AArch64 system call ABI: x16 = number, x0..x5 = arguments,
 * result in x0 and x6 (the user stubs return x6).
 */
#define AU_REGS_SYSCALL_NUM(r) ((r)->x16)
#define AU_REGS_ARG0(r)		   ((r)->x0)
#define AU_REGS_ARG1(r)		   ((r)->x1)
#define AU_REGS_ARG2(r)		   ((r)->x2)
#define AU_REGS_ARG3(r)		   ((r)->x3)
#define AU_REGS_ARG4(r)		   ((r)->x4)
#define AU_REGS_ARG5(r)		   ((r)->x5)
#define AU_REGS_SET_RETURN(r, v)                                                                   \
	do {                                                                                           \
		(r)->x0 = (int64_t)(v);                                                                    \
		(r)->x6 = (int64_t)(v);                                                                    \
	} while (0)

/* Linux AArch64 ABI (PROCESS_TYPE_LINUX): x8 = number, x0..x5, result x0 */
#define AU_REGS_LINUX_NUM(r)		   ((r)->x8)
#define AU_REGS_LINUX_ARG0(r)		   ((r)->x0)
#define AU_REGS_LINUX_ARG1(r)		   ((r)->x1)
#define AU_REGS_LINUX_ARG2(r)		   ((r)->x2)
#define AU_REGS_LINUX_ARG3(r)		   ((r)->x3)
#define AU_REGS_LINUX_ARG4(r)		   ((r)->x4)
#define AU_REGS_LINUX_ARG5(r)		   ((r)->x5)
/* x0 only: a Linux syscall leaves every other register as it was (x6
 * included -- rt_sigreturn restores all of them, and compiled code keeps
 * live values in x6 across a signal) */
#define AU_REGS_LINUX_SET_RETURN(r, v)                                                             \
	do {                                                                                           \
		(r)->x0 = (int64_t)(v);                                                                    \
	} while (0)
/* a saved frame's syscall result, by the ABI of the thread it belongs to */
#define AU_REGS_SET_RETURN_ABI(r, v, linux_abi)                                                    \
	do {                                                                                           \
		if (linux_abi)                                                                             \
			AU_REGS_LINUX_SET_RETURN(r, v);                                                        \
		else                                                                                       \
			AU_REGS_SET_RETURN(r, v);                                                              \
	} while (0)

/* the shared syscall dispatcher (Hal/systable.c) under its AArch64 names */
#define AuAA64SyscallHandler AuSyscallHandler
#define AuAA64SyscallFast	 AuSyscallFast

/**
 * @brief AA64CpuInitialize -- initialize aa64 cpu
 */
extern void AA64CpuInitialize();

/**
 * @brief AA64CPUPostInitialize -- initilaize post cpu requirements
 * @param info -- Pointer to KERNEL BOOT INFORMATIONs
 */
extern void AA64CPUPostInitialize(KERNEL_BOOT_INFO* info);

/**
 * @brief AA64SleepUS -- sleep for sometimes
 * @param us -- microseconds to sleep
 */
AU_EXTERN AU_EXPORT void AA64SleepUS(uint32_t us);

/**
 * @brief AA64SleepMS -- sleep for sometimes
 * @param ms -- milliseconds to sleep
 */
AU_EXTERN AU_EXPORT void AA64SleepMS(uint32_t ms);

/**
 * @brief AuAA64SyscalHandler -- common system call handler for aarch64
 * @param regs -- Register information passed by sync_exception
 */
extern void AuAA64SyscallHandler(AA64Registers* regs);

/**
 * @brief aa64_calculate_ticks -- calculate the number of ticks from given milliseconds
 * @param seconds -- amount of seconds
 * @param out_milliseconds -- where to store the number of ticks
 */
extern void aa64_calculate_ticks(uint64_t seconds,
								 uint64_t subsec,
								 uint64_t* out_seconds,
								 uint64_t* out_subsec);

extern uint64_t AA64CPUGetFreqencyHz();
#endif
