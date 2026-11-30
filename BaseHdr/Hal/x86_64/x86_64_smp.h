/**
* @file x86_64_smp.h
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

#ifndef __X86_64_SMP_H__
#define __X86_64_SMP_H__

#include <stdint.h>
#include <aurora.h>

#define AU_MAX_CPUS 16

/* pages of the boot stack and of the exception (IST) stacks of a core */
#define X64_SMP_AP_STACK_PAGES	4
#define X64_SMP_EXC_STACK_PAGES 4

/* inter processor interrupts, sent through AuSendIPI / GICSendSGI */
#define AU_IPI_RESCHED		 0 /* a thread became runnable, reschedule */
#define AU_IPI_DEFERRED_IRQ	 1 /* run interrupt work deferred to the BKL owner */
#define AU_IPI_TLB_SHOOTDOWN 2 /* flush this core's TLB (x86_64 only) */

/* IPI ids map to these IDT vectors */
#define X64_IPI_VECTOR_BASE 0xF0

/* per core statistics, layout shared with user space (XECpuStats) */
typedef struct _au_cpu_stats_ {
	uint32_t cpu;
	uint32_t online;
	uint64_t mpidr; /* local APIC id */
	uint64_t busy_ticks;
	uint64_t idle_ticks;
	uint64_t context_switches;
	uint64_t timer_irqs;
	uint64_t counter_freq; /* TSC frequency */
	char current[8];
} AuCPUStats;

#define AU_CPU_STAT_ONLINE	 (1u << 0)
#define AU_CPU_STAT_ISOLATED (1u << 1)
#define AU_CPU_STAT_NOTICK	 (1u << 2)

/**
 * @brief AA64SMPInitialize -- start the secondary cores (INIT/SIPI), they
 * park until AA64SMPStartSchedulers releases them
 */
extern void AA64SMPInitialize();
extern void AA64SMPStartSchedulers();
/* per core IPI setup of the calling core */
extern void AA64SMPIPILocalInit();
extern int AA64SMPGetCPUStats(AuCPUStats* out, int max);
AU_EXTERN AU_EXPORT uint32_t AA64SMPGetCPUCount();

/**
 * @brief AuSendIPI -- send inter processor interrupt `ipi` (AU_IPI_*) to
 * logical core `cpu`
 */
extern void AuSendIPI(uint32_t cpu, uint32_t ipi);

#endif
