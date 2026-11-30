/**
* @file x86_64_smp.c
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
 * x86_64 secondary cores, the counterpart of Hal/aa64smp.c with the same
 * protocol: every core of the MADT is started (INIT, STARTUP, STARTUP),
 * sets itself up, reports online and waits with interrupts masked until
 * AA64SMPStartSchedulers hands it an idle thread; AuSchedEnterAPIdle then
 * puts it into the shared scheduler. Device interrupts stay on core 0.
 */

#include <Hal/x86_64/x86_64_smp.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Hal/x86_64/x86_64_cpu.h>
#include <Hal/x86_64/x86_64_irq.h>
#include <Hal/x86_64/x86_64_acpi.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_sched.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <aucon.h>
#include <string.h>

#define X64_SMP_TRAMPOLINE		  0x8000
#define X64_SMP_PARAM_CR3		  0xF00
#define X64_SMP_PARAM_STACK		  0xF08
#define X64_SMP_PARAM_ENTRY		  0xF10
#define X64_SMP_PARAM_CPU		  0xF18
#define X64_SMP_ONLINE_TIMEOUT_MS 1000

extern char x64_smp_trampoline[];
extern char x64_smp_trampoline_end[];
extern uint64_t* _RootPagingKe;

static uint32_t _smp_cpu_count = 1;
static uint32_t _smp_next_slot = 1;
static volatile uint32_t _smp_ap_online;

/* the boot root of the APs: identity map of the low 2 MiB (the trampoline)
 * and the shared kernel half; below 4 GiB, a 32 bit CR3 load reads it */
static uint64_t x64SmpBuildRoot(void) {
	uint64_t root = AuPmmngrAllocPages(1, 1, 0xFFFFFFFFULL, AURORA_PAGE_KERNEL);
	uint64_t pdpt = AuPmmngrAllocPage(AURORA_PAGE_KERNEL);
	uint64_t pd = AuPmmngrAllocPage(AURORA_PAGE_KERNEL);
	if (root == PMM_INVALID_PHYS || pdpt == PMM_INVALID_PHYS || pd == PMM_INVALID_PHYS)
		return PMM_INVALID_PHYS;
	uint64_t* r = (uint64_t*)P2V(root);
	uint64_t* k = (uint64_t*)P2V((uint64_t)_RootPagingKe);
	memset(r, 0, PAGE_SIZE);
	memset((void*)P2V(pdpt), 0, PAGE_SIZE);
	memset((void*)P2V(pd), 0, PAGE_SIZE);
	for (int i = 256; i < 512; i++)
		r[i] = k[i];
	((uint64_t*)P2V(pd))[0] = 0 | X64_PTE_PRESENT | X64_PTE_WRITABLE | X64_PTE_HUGE;
	((uint64_t*)P2V(pdpt))[0] = pd | X64_PTE_PRESENT | X64_PTE_WRITABLE;
	r[0] = pdpt | X64_PTE_PRESENT | X64_PTE_WRITABLE;
	return root;
}

/**
 * @brief X64SMPAPEntry -- C entry of a secondary core (the trampoline
 * jumps here on the core's boot stack, still on the AP root)
 * @param cpu_num -- logical cpu number
 */
void X64SMPAPEntry(uint64_t cpu_num) {
	/* AuGetPerCPU() must read NULL before anything prints */
	X64PerCPUEarlyInitialize();
	x64_write_cr3((uint64_t)_RootPagingKe);
	X64CpuInitializeAP((uint32_t)cpu_num);
	X64LAPICInitializeLocal();
	X64PerCPU* self = &_x64_percpu[cpu_num];
	X64PerCPUInitialize((uint32_t)cpu_num, X64LAPICGetID(), self->tss.ist[0]);
	self->lapic_timer_count = _x64_percpu[0].lapic_timer_count;
	self->state = AU_CPU_STATE_ONLINE;
	UARTDebugOut("From core : %d apic id : %x \r\n", (uint32_t)cpu_num, self->apic_id);

	/* report in, the boot core is spinning on this */
	__atomic_store_n(&_smp_ap_online, 1, __ATOMIC_RELEASE);

	/* interrupts stay masked until AA64SMPStartSchedulers hands us an idle
	 * thread */
	while (!__atomic_load_n(&self->sched_release, __ATOMIC_ACQUIRE))
		x64_pause();
	AuSchedEnterAPIdle();
}

static bool x64SmpStartCPU(uint32_t cpu_num, uint32_t apic_id, uint64_t ap_root) {
	uint64_t stack = AuPmmngrAllocPages(X64_SMP_AP_STACK_PAGES, 1, 0, AURORA_PAGE_KERNEL);
	uint64_t exc = AuPmmngrAllocPages(X64_SMP_EXC_STACK_PAGES * 3, 1, 0, AURORA_PAGE_KERNEL);
	if (stack == PMM_INVALID_PHYS || exc == PMM_INVALID_PHYS) {
		AuTextOut("[aurora]: smp: no stacks for cpu %d \r\n", cpu_num);
		return false;
	}
	X64PerCPU* p = &_x64_percpu[cpu_num];
	uint64_t exc_size = X64_SMP_EXC_STACK_PAGES * PAGE_SIZE;
	p->tss.ist[0] = P2V(exc) + exc_size;
	p->tss.ist[1] = P2V(exc) + 2 * exc_size;
	p->tss.ist[2] = P2V(exc) + 3 * exc_size;

	uint8_t* tramp = (uint8_t*)P2V(X64_SMP_TRAMPOLINE);
	*(uint64_t*)(tramp + X64_SMP_PARAM_CR3) = ap_root;
	*(uint64_t*)(tramp + X64_SMP_PARAM_STACK) =
		P2V(stack) + X64_SMP_AP_STACK_PAGES * PAGE_SIZE - 16;
	*(uint64_t*)(tramp + X64_SMP_PARAM_ENTRY) = (uint64_t)X64SMPAPEntry;
	*(uint64_t*)(tramp + X64_SMP_PARAM_CPU) = cpu_num;
	__atomic_store_n(&_smp_ap_online, 0, __ATOMIC_RELEASE);
	dsb_ish();

	X64LAPICSendInit(apic_id);
	AA64SleepUS(10000);
	for (int i = 0; i < 2 && !__atomic_load_n(&_smp_ap_online, __ATOMIC_ACQUIRE); i++) {
		X64LAPICSendStartup(apic_id, X64_SMP_TRAMPOLINE >> 12);
		AA64SleepUS(200);
	}
	uint64_t timeout = (get_cntfrq_el0() / 1000) * X64_SMP_ONLINE_TIMEOUT_MS;
	uint64_t start = get_cntpct_el0();
	while ((get_cntpct_el0() - start) < timeout) {
		if (__atomic_load_n(&_smp_ap_online, __ATOMIC_ACQUIRE))
			return true;
		x64_pause();
	}
	AuTextOut("[aurora]: smp: cpu %d (apic %d) did not come online \r\n", cpu_num, apic_id);
	return false;
}

/**
 * @brief AA64SMPInitialize -- start every core the MADT lists
 */
void AA64SMPInitialize() {
	uint32_t count = X64AcpiGetCPUCount();
	if (count <= 1) {
		AuTextOut("[aurora]: smp: 1 cpu online \r\n");
		return;
	}
	size_t size = (size_t)(x64_smp_trampoline_end - x64_smp_trampoline);
	if (size > X64_SMP_PARAM_CR3) {
		AuTextOut("[aurora]: smp: trampoline too big (%d bytes) \r\n", (int)size);
		return;
	}
	uint64_t ap_root = x64SmpBuildRoot();
	if (ap_root == PMM_INVALID_PHYS) {
		AuTextOut("[aurora]: smp: no memory for the AP root \r\n");
		return;
	}
	/* below 1 MiB: never handed out by the physical memory manager */
	memcpy((void*)P2V(X64_SMP_TRAMPOLINE), x64_smp_trampoline, size);

	uint32_t boot_apic = _x64_percpu[0].apic_id;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t apic = X64AcpiGetLapicId(i);
		if (apic == boot_apic)
			continue;
		if (_smp_next_slot >= AU_MAX_CPUS) {
			AuTextOut("[aurora]: smp: more than %d cpus, ignoring the rest \r\n", AU_MAX_CPUS);
			break;
		}
		/* a slot is never reused, even if its core failed */
		uint32_t slot = _smp_next_slot++;
		if (x64SmpStartCPU(slot, apic, ap_root))
			_smp_cpu_count++;
	}
	AuTextOut("[aurora]: smp: %d cpu(s) online \r\n", _smp_cpu_count);
}

/**
 * @brief AA64SMPStartSchedulers -- give every online secondary core its
 * idle thread and release it, called by AuSchedulerStart on the boot core
 */
void AA64SMPStartSchedulers() {
	for (uint32_t cpu = 1; cpu < _smp_next_slot; cpu++) {
		X64PerCPU* p = &_x64_percpu[cpu];
		if (p->magic != AU_PERCPU_MAGIC || p->state != AU_CPU_STATE_ONLINE)
			continue;
		p->idleThread = AuSchedCreateAPIdleThread(cpu);
		if (!p->idleThread) {
			AuTextOut("[aurora]: smp: no idle thread for cpu %d \r\n", cpu);
			continue;
		}
		__atomic_store_n(&p->sched_release, 1, __ATOMIC_RELEASE);
	}
}

/* the local APIC takes IPIs on every core without setup */
void AA64SMPIPILocalInit() {}

_Static_assert(sizeof(AuCPUStats) == 64, "AuCPUStats is user space ABI (XECpuStats)");

int AA64SMPGetCPUStats(AuCPUStats* out, int max) {
	int n = 0;
	for (uint32_t c = 0; c < AU_MAX_CPUS && n < max; c++) {
		X64PerCPU* p = &_x64_percpu[c];
		if (p->magic != AU_PERCPU_MAGIC)
			continue;
		AuCPUStats s;
		memset(&s, 0, sizeof(s));
		s.cpu = c;
		if ((p->state == AU_CPU_STATE_ONLINE) && (c == 0 || p->sched_release))
			s.online |= AU_CPU_STAT_ONLINE;
		if (p->isolated)
			s.online |= AU_CPU_STAT_ISOLATED;
		if (p->tick_stopped)
			s.online |= AU_CPU_STAT_NOTICK;
		s.mpidr = p->mpidr;
		s.busy_ticks = p->busy_cnt;
		s.idle_ticks = p->idle_cnt;
		uint64_t last = p->acct_last;
		uint64_t now = get_cntpct_el0();
		if (last && now > last) {
			AuThread* cur = p->currentThread;
			if (cur && cur == p->idleThread)
				s.idle_ticks += now - last;
			else
				s.busy_ticks += now - last;
		}
		s.context_switches = p->context_switches;
		s.timer_irqs = p->tick_count;
		s.counter_freq = p->timer_freq;
		memcpy(s.current, p->cur_name, sizeof(s.current));
		s.current[sizeof(s.current) - 1] = '\0';
		memcpy(&out[n++], &s, sizeof(s));
	}
	return n;
}

uint32_t AA64SMPGetCPUCount() {
	return _smp_cpu_count;
}
