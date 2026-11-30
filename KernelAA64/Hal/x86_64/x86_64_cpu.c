/**
* @file x86_64_cpu.c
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
 * x86_64 CPU bring up: descriptor tables (GDT, TSS, IDT), FPU/SSE, PAT,
 * NX and the SYSCALL entry, then (post heap) ACPI, interrupt controllers,
 * the time base and PCIe. The AArch64 counterpart is Hal/aa64cpu.c.
 */

#include <Hal/x86_64/x86_64_cpu.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Hal/x86_64/x86_64_irq.h>
#include <Hal/basicacpi.h>
#include <Drivers/uart.h>
#include <kernelAA64.h>
#include <aucon.h>
#include <_null.h>
#include <string.h>

extern void x64_load_gdt(void* gdtr, uint16_t tss_sel);
extern void x64_load_idt(void* idtr);
extern void x64_syscall_entry();
extern uint64_t x64_isr_table[256];
extern void X64TimerInitialize();

#pragma pack(push, 1)
typedef struct {
	uint16_t limit;
	uint64_t base;
} X64DescPtr;

typedef struct {
	uint16_t offset_lo;
	uint16_t selector;
	uint8_t ist;
	uint8_t type_attr;
	uint16_t offset_mid;
	uint32_t offset_hi;
	uint32_t zero;
} X64IdtGate;
#pragma pack(pop)

static X64IdtGate _x64_idt[256] __attribute__((aligned(16)));
static bool _x64_idt_built;

/* exception stacks of the boot core: #DF, NMI, #MC run on their own stack
 * (IST) so a broken kernel stack still gets a report out */
#define X64_IST_STACK_SIZE (4 * 4096)
static uint8_t _x64_boot_ist[3][X64_IST_STACK_SIZE] __attribute__((aligned(16)));

/* the TSC frequency; a sane default until x86_64_timer.c measured it */
uint64_t _x64_tsc_hz = 2000000000ULL;

static void x64BuildIDT() {
	for (int v = 0; v < 256; v++) {
		uint64_t off = x64_isr_table[v];
		X64IdtGate* g = &_x64_idt[v];
		g->offset_lo = (uint16_t)off;
		g->selector = X64_KERNEL_CS;
		g->ist = 0;
		g->type_attr = 0x8E; /* present, DPL 0, 64 bit interrupt gate */
		g->offset_mid = (uint16_t)(off >> 16);
		g->offset_hi = (uint32_t)(off >> 32);
		g->zero = 0;
	}
	_x64_idt[8].ist = 1;  /* double fault */
	_x64_idt[2].ist = 2;  /* NMI */
	_x64_idt[18].ist = 3; /* machine check */
	_x64_idt_built = true;
}

/**
 * @brief X64CpuLoadIDT -- load the shared IDT on the calling core
 */
void X64CpuLoadIDT() {
	X64DescPtr idtr;
	idtr.limit = sizeof(_x64_idt) - 1;
	idtr.base = (uint64_t)_x64_idt;
	x64_load_idt(&idtr);
}

/*
 * one core's GDT: null, kernel code, kernel data, user data, user code
 * (the order SYSCALL/SYSRET need), then the 16 byte TSS descriptor
 */
static void x64BuildGDT(X64PerCPU* p) {
	p->gdt[0] = 0;
	p->gdt[1] = 0x00AF9A000000FFFFULL; /* 0x08 kernel code, long mode */
	p->gdt[2] = 0x00CF92000000FFFFULL; /* 0x10 kernel data */
	p->gdt[3] = 0x00CFF2000000FFFFULL; /* 0x18 user data, DPL 3 */
	p->gdt[4] = 0x00AFFA000000FFFFULL; /* 0x20 user code, DPL 3, long mode */
	uint64_t base = (uint64_t)&p->tss;
	uint64_t limit = sizeof(X64TSS) - 1;
	p->gdt[5] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x89ULL << 40) |
				(((limit >> 16) & 0xF) << 48) | (((base >> 24) & 0xFF) << 56);
	p->gdt[6] = base >> 32;
	p->gdt[7] = 0;
	p->tss.iomap_base = sizeof(X64TSS);
}

static void x64LoadGDT(X64PerCPU* p) {
	X64DescPtr gdtr;
	gdtr.limit = 7 * 8 - 1;
	gdtr.base = (uint64_t)p->gdt;
	x64_load_gdt(&gdtr, X64_TSS_SEL);
}

/**
 * @brief X64CpuEnableFeatures -- FPU/SSE, write protect, global pages,
 * NX, PAT and the SYSCALL MSRs of the calling core
 */
void X64CpuEnableFeatures() {
	uint64_t cr0 = x64_read_cr0();
	cr0 |= (1ULL << 1) | (1ULL << 5) | (1ULL << 16); /* MP, NE, WP */
	cr0 &= ~((1ULL << 2) | (1ULL << 3));			  /* EM, TS */
	x64_write_cr0(cr0);
	uint64_t cr4 = x64_read_cr4();
	cr4 |= (1ULL << 9) | (1ULL << 10); /* OSFXSR, OSXMMEXCPT */
	cr4 |= (1ULL << 7);				   /* PGE: kernel mappings are global */
	x64_write_cr4(cr4);
	__asm__ volatile("fninit");
	uint32_t mxcsr = 0x1F80;
	__asm__ volatile("ldmxcsr %0" ::"m"(mxcsr));

	/* EFER: SYSCALL enable, no execute (when the CPU has it) */
	uint32_t edx = 0;
	x64_cpuid(0x80000001, 0, NULL, NULL, NULL, &edx);
	uint64_t efer = x64_read_msr(IA32_EFER);
	efer |= 1ULL;
	if (edx & (1u << 20))
		efer |= (1ULL << 11);
	x64_write_msr(IA32_EFER, efer);

	/* PAT: entry 1 (PWT) becomes write combining for frame buffers and
	 * DMA rings; 0 write back, 3 (PCD|PWT) uncached for MMIO */
	x64_write_msr(IA32_PAT, 0x0007040600070106ULL);

	/* SYSCALL: kernel CS 0x08 (SS 0x10); SYSRET: base 0x10, user SS 0x18|3,
	 * user CS 0x20|3. Mask IF, TF, DF, IOPL, NT, AC on entry */
	x64_write_msr(IA32_STAR, (0x10ULL << 48) | ((uint64_t)X64_KERNEL_CS << 32));
	x64_write_msr(IA32_LSTAR, (uint64_t)x64_syscall_entry);
	x64_write_msr(IA32_SFMASK, 0x47700ULL);
}

/* the 8259 PICs: remapped clear of the exception vectors, then masked
 * for good (the I/O APIC routes the legacy interrupts) */
static void x64DisablePIC() {
	x64_outportb(0x20, 0x11);
	x64_io_wait();
	x64_outportb(0xA0, 0x11);
	x64_io_wait();
	x64_outportb(0x21, X64_VECTOR_LEGACY_BASE);
	x64_io_wait();
	x64_outportb(0xA1, X64_VECTOR_LEGACY_BASE + 8);
	x64_io_wait();
	x64_outportb(0x21, 4);
	x64_io_wait();
	x64_outportb(0xA1, 2);
	x64_io_wait();
	x64_outportb(0x21, 1);
	x64_io_wait();
	x64_outportb(0xA1, 1);
	x64_io_wait();
	x64_outportb(0x21, 0xFF);
	x64_outportb(0xA1, 0xFF);
}

/**
 * @brief AA64CpuInitialize -- the boot core's descriptor tables and FPU.
 * Runs before the memory managers: everything here is static.
 */
void AA64CpuInitialize() {
	x64DisablePIC();
	if (!_x64_idt_built)
		x64BuildIDT();
	X64PerCPU* p = &_x64_percpu[0];
	x64BuildGDT(p);
	p->tss.ist[0] = (uint64_t)&_x64_boot_ist[0][X64_IST_STACK_SIZE];
	p->tss.ist[1] = (uint64_t)&_x64_boot_ist[1][X64_IST_STACK_SIZE];
	p->tss.ist[2] = (uint64_t)&_x64_boot_ist[2][X64_IST_STACK_SIZE];
	x64LoadGDT(p);
	X64CpuLoadIDT();
	X64CpuEnableFeatures();
}

/**
 * @brief X64CpuInitializeAP -- descriptor tables and features of a
 * secondary core, its IST stacks come from the caller (tss.ist)
 */
void X64CpuInitializeAP(uint32_t cpu_num) {
	X64PerCPU* p = &_x64_percpu[cpu_num];
	uint64_t ist0 = p->tss.ist[0], ist1 = p->tss.ist[1], ist2 = p->tss.ist[2];
	x64BuildGDT(p);
	p->tss.ist[0] = ist0;
	p->tss.ist[1] = ist1;
	p->tss.ist[2] = ist2;
	x64LoadGDT(p);
	X64CpuLoadIDT();
	X64CpuEnableFeatures();
}

/**
 * @brief AA64CPUPostInitialize -- ACPI tables, the serial console,
 * interrupt controllers, the time base and the scheduler tick, PCIe
 * @param info -- kernel boot information
 */
void AA64CPUPostInitialize(KERNEL_BOOT_INFO* info) {
	AuACPIInitialise(info->acpi_table_pointer);
	UARTInitialize();
	mask_irqs();
	X64IrqInitialize();
	X64TimerInitialize();
	suspendTimer();
	setupTimerIRQ();
	AA64PCIeInitialize();
	AuTextOut("[aurora]: cpu post initialized \r\n");
}

/**
 * @brief AA64SleepUS -- busy wait on the time base
 */
void AA64SleepUS(uint32_t us) {
	uint64_t start = get_cntpct_el0();
	uint64_t ticks = (_x64_tsc_hz / 1000000ULL) * us;
	while (get_cntpct_el0() - start < ticks)
		x64_pause();
}

/**
 * @brief AA64SleepMS -- busy wait on the time base
 */
void AA64SleepMS(uint32_t ms) {
	while (ms--)
		AA64SleepUS(1000);
}
