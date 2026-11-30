/**
* @file x86_64_percpu.c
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

#include <Hal/x86_64/x86_64_percpu.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <string.h>
#include <aucon.h>
#include <_null.h>

#ifndef offsetof
#define offsetof(type, member) __builtin_offsetof(type, member)
#endif

X64PerCPU _x64_percpu[AU_MAX_CPUS];

_Static_assert(offsetof(X64PerCPU, self) == X64_PCPU_SELF, "percpu layout");
_Static_assert(offsetof(X64PerCPU, cpu_num) == X64_PCPU_CPU_NUM, "percpu layout");
_Static_assert(offsetof(X64PerCPU, currentThread) == X64_PCPU_CURRENT_THREAD, "percpu layout");
_Static_assert(offsetof(X64PerCPU, switchRelease) == X64_PCPU_SWITCH_RELEASE, "percpu layout");
_Static_assert(offsetof(X64PerCPU, syscall_kstack) == X64_PCPU_SYSCALL_KSTACK, "percpu layout");
_Static_assert(offsetof(X64PerCPU, user_rsp) == X64_PCPU_USER_RSP, "percpu layout");

/* what the GS base points at before a core has its block: every field
 * reads 0, so AuGetPerCPU() is NULL and the switch release is a no-op */
static uint64_t _x64_null_percpu[16] __attribute__((aligned(64)));

/**
 * @brief X64PerCPUEarlyInitialize -- make AuGetPerCPU() read NULL
 */
void X64PerCPUEarlyInitialize() {
	x64_write_msr(IA32_GS_BASE, (uint64_t)_x64_null_percpu);
	x64_write_msr(IA32_KERNEL_GS_BASE, 0);
}

/**
 * @brief X64PerCPUInitialize -- install the per cpu block of a core. The
 * GDT/TSS part of the block belongs to x86_64_cpu.c and is left alone.
 * @param cpu_num -- logical cpu number
 * @param apic_id -- the core's local APIC id
 * @param exception_stack -- top of the core's exception stack
 */
void X64PerCPUInitialize(uint32_t cpu_num, uint32_t apic_id, uint64_t exception_stack) {
	X64PerCPU* p = &_x64_percpu[cpu_num];
	p->self = p;
	p->cpu_num = cpu_num;
	p->currentThread = NULL;
	p->switchRelease = NULL;
	p->mpidr = apic_id;
	p->apic_id = apic_id;
	p->exceptionStackTop = exception_stack;
	p->is_boot = (cpu_num == 0);
	p->timer_freq = get_cntfrq_el0();
	p->state = AU_CPU_STATE_BOOTING;
	p->magic = AU_PERCPU_MAGIC;
	x64_write_msr(IA32_GS_BASE, (uint64_t)p);
	/* user GS, swapped in on the way to user mode */
	x64_write_msr(IA32_KERNEL_GS_BASE, 0);
	AuTextOut("[aurora]: per cpu data structure for cpu : %d initialized \r\n", cpu_num);
}

/**
 * @brief AA64PerCPUBootInitialize -- set up logical cpu 0 (the boot core).
 * Before this AuGetPerCPU() returns NULL.
 */
void AA64PerCPUBootInitialize() {
	uint32_t ebx = 0;
	x64_cpuid(1, 0, NULL, &ebx, NULL, NULL);
	X64PerCPUInitialize(0, ebx >> 24, _x64_percpu[0].tss.ist[0]);
	AuGetPerCPU()->state = AU_CPU_STATE_ONLINE;
}
