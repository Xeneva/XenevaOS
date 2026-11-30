/**
* @file x86_64_irq.c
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
 * x86_64 interrupts: the local APIC (EOI, IPIs, the scheduler timer), the
 * I/O APICs (ISA and PCI INTx lines), MSI vectors, and the kernel's
 * interrupt API on top of them (see BaseHdr/Hal/x86_64/x86_64_irq.h).
 *
 * X64IrqDispatch is the x86_64 irq_el1_handler (Hal/vector.c): the same
 * scheduler tick, IPI and device interrupt handling, and the same rule that
 * interrupt work runs under the BKL or is deferred to its owner core.
 */

#include <Hal/x86_64/x86_64_irq.h>
#include <Hal/x86_64/x86_64_acpi.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Hal/x86_64/x86_64_smp.h>
#include <Hal/x86_64/x86_64_sched.h>
#include <Mm/vmmngr.h>
#include <Sync/bkl.h>
#include <Sync/spinlock.h>
#include <Drivers/uart.h>
#include <timer.h>
#include <aucon.h>
#include <string.h>
#include <_null.h>

/* local APIC registers */
#define LAPIC_ID		 0x020
#define LAPIC_VERSION	 0x030
#define LAPIC_TPR		 0x080
#define LAPIC_EOI		 0x0B0
#define LAPIC_LDR		 0x0D0
#define LAPIC_DFR		 0x0E0
#define LAPIC_SVR		 0x0F0
#define LAPIC_ESR		 0x280
#define LAPIC_ICR_LO	 0x300
#define LAPIC_ICR_HI	 0x310
#define LAPIC_LVT_TIMER	 0x320
#define LAPIC_LVT_LINT0	 0x350
#define LAPIC_LVT_LINT1	 0x360
#define LAPIC_LVT_ERROR	 0x370
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR	 0x390
#define LAPIC_TIMER_DIV	 0x3E0

#define LAPIC_LVT_MASKED   (1u << 16)
#define LAPIC_TIMER_PERIOD (1u << 17)
#define LAPIC_ICR_PENDING  (1u << 12)

/* I/O APIC */
#define IOAPIC_REGSEL 0x00
#define IOAPIC_WINDOW 0x10
#define IOAPIC_VER	  0x01
#define IOAPIC_REDTBL 0x10
#define IOAPIC_MASKED (1u << 16)
#define IOAPIC_LEVEL  (1u << 15)
#define IOAPIC_LOW	  (1u << 13)

typedef void (*irq_callback)(int spi);

static volatile uint8_t* _lapic;
static struct {
	volatile uint32_t* mmio;
	uint32_t gsi_base;
	uint32_t pins;
} _ioapic[X64_ACPI_MAX_IOAPIC];
static uint32_t _ioapic_count;

/* per vector: handler, and the I/O APIC pin it is routed from (-1: MSI) */
static void* _irq_handler[256];
static int32_t _irq_gsi[256];
static uint64_t _vector_used[4];
static Spinlock _vector_lock __attribute__((aligned(8)));

static inline uint32_t lapicRead(uint32_t reg) {
	return *(volatile uint32_t*)(_lapic + reg);
}

static inline void lapicWrite(uint32_t reg, uint32_t v) {
	*(volatile uint32_t*)(_lapic + reg) = v;
}

static uint32_t ioapicRead(int idx, uint32_t reg) {
	_ioapic[idx].mmio[IOAPIC_REGSEL / 4] = reg;
	return _ioapic[idx].mmio[IOAPIC_WINDOW / 4];
}

static void ioapicWrite(int idx, uint32_t reg, uint32_t v) {
	_ioapic[idx].mmio[IOAPIC_REGSEL / 4] = reg;
	_ioapic[idx].mmio[IOAPIC_WINDOW / 4] = v;
}

static int ioapicForGsi(uint32_t gsi, uint32_t* pin) {
	for (uint32_t i = 0; i < _ioapic_count; i++) {
		if (gsi >= _ioapic[i].gsi_base && gsi < _ioapic[i].gsi_base + _ioapic[i].pins) {
			*pin = gsi - _ioapic[i].gsi_base;
			return (int)i;
		}
	}
	return -1;
}

static void ioapicSetMask(uint32_t gsi, bool masked) {
	uint32_t pin;
	int idx = ioapicForGsi(gsi, &pin);
	if (idx < 0)
		return;
	uint32_t lo = ioapicRead(idx, IOAPIC_REDTBL + 2 * pin);
	if (masked)
		lo |= IOAPIC_MASKED;
	else
		lo &= ~IOAPIC_MASKED;
	ioapicWrite(idx, IOAPIC_REDTBL + 2 * pin, lo);
}

/* ---------------------------------------------------------------------
 * local APIC
 * --------------------------------------------------------------------- */

uint32_t X64LAPICGetID() {
	if (!_lapic)
		return 0;
	return lapicRead(LAPIC_ID) >> 24;
}

void X64LAPICEOI() {
	lapicWrite(LAPIC_EOI, 0);
}

/**
 * @brief X64LAPICInitializeLocal -- enable the calling core's local APIC:
 * flat model, accept every priority, spurious vector, LINTs and the timer
 * masked (the 8259s are off, NMIs come in on LINT1 still)
 */
void X64LAPICInitializeLocal() {
	uint64_t base = x64_read_msr(IA32_APIC_BASE_MSR);
	base |= (1ULL << 11); /* global enable */
	x64_write_msr(IA32_APIC_BASE_MSR, base);
	lapicWrite(LAPIC_DFR, 0xFFFFFFFF);
	lapicWrite(LAPIC_LDR, (lapicRead(LAPIC_LDR) & 0x00FFFFFF) | (1u << 24));
	lapicWrite(LAPIC_LVT_TIMER, LAPIC_LVT_MASKED);
	lapicWrite(LAPIC_LVT_LINT0, LAPIC_LVT_MASKED);
	lapicWrite(LAPIC_LVT_LINT1, (4u << 8)); /* NMI */
	lapicWrite(LAPIC_LVT_ERROR, LAPIC_LVT_MASKED);
	lapicWrite(LAPIC_ESR, 0);
	lapicWrite(LAPIC_ESR, 0);
	lapicWrite(LAPIC_TPR, 0);
	lapicWrite(LAPIC_SVR, 0x100 | X64_VECTOR_SPURIOUS);
	lapicWrite(LAPIC_EOI, 0);
}

static void lapicWaitIcr() {
	for (int i = 0; i < 1000000 && (lapicRead(LAPIC_ICR_LO) & LAPIC_ICR_PENDING); i++)
		x64_pause();
}

void X64LAPICSendIPI(uint32_t apic_id, uint8_t vector) {
	uint64_t f = read_daif();
	mask_irqs();
	lapicWaitIcr();
	lapicWrite(LAPIC_ICR_HI, apic_id << 24);
	lapicWrite(LAPIC_ICR_LO, vector | (1u << 14)); /* fixed, assert */
	lapicWaitIcr();
	restore_daif(f);
}

void X64LAPICSendInit(uint32_t apic_id) {
	lapicWaitIcr();
	lapicWrite(LAPIC_ICR_HI, apic_id << 24);
	lapicWrite(LAPIC_ICR_LO, (5u << 8) | (1u << 14) | (1u << 15)); /* INIT, assert, level */
	lapicWaitIcr();
	lapicWrite(LAPIC_ICR_HI, apic_id << 24);
	lapicWrite(LAPIC_ICR_LO, (5u << 8) | (1u << 15)); /* INIT de-assert */
	lapicWaitIcr();
}

void X64LAPICSendStartup(uint32_t apic_id, uint8_t page) {
	lapicWaitIcr();
	lapicWrite(LAPIC_ICR_HI, apic_id << 24);
	lapicWrite(LAPIC_ICR_LO, (6u << 8) | page); /* STARTUP */
	lapicWaitIcr();
}

/* ---------------------------------------------------------------------
 * the local APIC timer: the scheduler tick (1 kHz, like the AArch64
 * virtual timer at CNTFRQ/1000)
 * --------------------------------------------------------------------- */
#define X64_TICK_HZ 1000

static uint32_t _lapic_ticks_per_tick;

/**
 * @brief X64LAPICTimerCalibrate -- count the timer (divide by 16) over
 * 10 ms of the time base
 */
void X64LAPICTimerCalibrate() {
	lapicWrite(LAPIC_TIMER_DIV, 0x3);
	lapicWrite(LAPIC_LVT_TIMER, LAPIC_LVT_MASKED);
	lapicWrite(LAPIC_TIMER_INIT, 0xFFFFFFFF);
	AA64SleepUS(10000);
	uint32_t cur = lapicRead(LAPIC_TIMER_CUR);
	lapicWrite(LAPIC_TIMER_INIT, 0);
	uint64_t per_10ms = 0xFFFFFFFFull - cur;
	_lapic_ticks_per_tick = (uint32_t)(per_10ms * 100 / X64_TICK_HZ);
	if (_lapic_ticks_per_tick == 0)
		_lapic_ticks_per_tick = 100000;
	UARTDebugOut("[irq]: local APIC timer %d counts per tick \r\n", _lapic_ticks_per_tick);
}

void X64LAPICTimerStart(uint32_t hz) {
	(void)hz;
	X64PerCPU* p = AuGetPerCPU();
	uint32_t count = (p && p->lapic_timer_count) ? p->lapic_timer_count : _lapic_ticks_per_tick;
	lapicWrite(LAPIC_TIMER_DIV, 0x3);
	lapicWrite(LAPIC_LVT_TIMER, X64_VECTOR_TIMER | LAPIC_TIMER_PERIOD);
	lapicWrite(LAPIC_TIMER_INIT, count);
}

void X64LAPICTimerStop() {
	lapicWrite(LAPIC_LVT_TIMER, LAPIC_LVT_MASKED);
	lapicWrite(LAPIC_TIMER_INIT, 0);
}

/* the scheduler timer interface the shared code calls */
void setupTimerIRQ() {
	X64LAPICTimerStart(X64_TICK_HZ);
}

void suspendTimer() {
	X64LAPICTimerStop();
}

/* periodic mode reloads itself */
void resetTimer() {}

uint64_t readTimerCtl() {
	return lapicRead(LAPIC_LVT_TIMER);
}

/* ---------------------------------------------------------------------
 * initialization
 * --------------------------------------------------------------------- */

/**
 * @brief X64IrqInitialize -- the boot core's local APIC and every I/O
 * APIC of the MADT, all pins masked
 */
void X64IrqInitialize() {
	for (int i = 0; i < 256; i++)
		_irq_gsi[i] = -1;
	memset(_vector_used, 0, sizeof(_vector_used));
	/* vectors below the device range and above it are reserved */
	for (int v = 0; v < X64_VECTOR_DEVICE_BASE; v++)
		_vector_used[v / 64] |= 1ULL << (v % 64);
	for (int v = X64_VECTOR_DEVICE_LAST + 1; v < 256; v++)
		_vector_used[v / 64] |= 1ULL << (v % 64);

	_lapic = (volatile uint8_t*)AuMapMMIO(X64AcpiGetLapicBase(), 1);
	X64LAPICInitializeLocal();

	_ioapic_count = 0;
	for (uint32_t i = 0; i < X64AcpiGetIOApicCount() && i < X64_ACPI_MAX_IOAPIC; i++) {
		X64IOApicInfo* info = X64AcpiGetIOApic(i);
		_ioapic[i].mmio = (volatile uint32_t*)AuMapMMIO(info->address, 1);
		_ioapic[i].gsi_base = info->gsi_base;
		_ioapic_count++;
		_ioapic[i].pins = ((ioapicRead(i, IOAPIC_VER) >> 16) & 0xFF) + 1;
		for (uint32_t pin = 0; pin < _ioapic[i].pins; pin++) {
			ioapicWrite(i, IOAPIC_REDTBL + 2 * pin, IOAPIC_MASKED);
			ioapicWrite(i, IOAPIC_REDTBL + 2 * pin + 1, 0);
		}
		UARTDebugOut("[irq]: I/O APIC %d at %x, GSI %d..%d \r\n", info->id, info->address,
					 _ioapic[i].gsi_base, _ioapic[i].gsi_base + _ioapic[i].pins - 1);
	}
	UARTDebugOut("[irq]: local APIC id %d version %x \r\n", X64LAPICGetID(),
				 lapicRead(LAPIC_VERSION) & 0xFF);
}

/* ---------------------------------------------------------------------
 * the kernel interrupt API (GIC names, see x86_64_irq.h)
 * --------------------------------------------------------------------- */

int AuGICAllocateSPI() {
	uint64_t f = AuAcquireSpinlockIrqSave(&_vector_lock);
	int found = -1;
	for (int v = X64_VECTOR_DEVICE_BASE; v <= X64_VECTOR_DEVICE_LAST; v++) {
		if (!(_vector_used[v / 64] & (1ULL << (v % 64)))) {
			_vector_used[v / 64] |= 1ULL << (v % 64);
			found = v;
			break;
		}
	}
	AuReleaseSpinlockIrqRestore(&_vector_lock, f);
	return found;
}

void AuGICDeallocateSPI(int spi) {
	if (spi < X64_VECTOR_DEVICE_BASE || spi > X64_VECTOR_DEVICE_LAST)
		return;
	uint64_t f = AuAcquireSpinlockIrqSave(&_vector_lock);
	if (_irq_gsi[spi] >= 0) {
		ioapicSetMask((uint32_t)_irq_gsi[spi], true);
		_irq_gsi[spi] = -1;
	}
	_irq_handler[spi] = NULL;
	_vector_used[spi / 64] &= ~(1ULL << (spi % 64));
	AuReleaseSpinlockIrqRestore(&_vector_lock, f);
}

/* MSI: fixed delivery, edge, physical destination = the boot core */
uint64_t AuGICGetMSIAddress(int interruptID) {
	(void)interruptID;
	uint32_t dest = _x64_percpu[0].apic_id;
	return 0xFEE00000ULL | ((uint64_t)dest << 12);
}

uint32_t AuGICGetMSIData(int interruptID) {
	return (uint32_t)interruptID & 0xFF;
}

int AuX64RouteGSI(uint32_t gsi, bool level, bool active_low) {
	uint32_t pin;
	int idx = ioapicForGsi(gsi, &pin);
	if (idx < 0)
		return -1;
	/* already routed: reuse */
	for (int v = X64_VECTOR_DEVICE_BASE; v <= X64_VECTOR_DEVICE_LAST; v++)
		if (_irq_gsi[v] == (int32_t)gsi)
			return v;
	int vec = AuGICAllocateSPI();
	if (vec < 0)
		return -1;
	uint32_t lo = (uint32_t)vec | IOAPIC_MASKED;
	if (level)
		lo |= IOAPIC_LEVEL;
	if (active_low)
		lo |= IOAPIC_LOW;
	ioapicWrite(idx, IOAPIC_REDTBL + 2 * pin + 1, _x64_percpu[0].apic_id << 24);
	ioapicWrite(idx, IOAPIC_REDTBL + 2 * pin, lo);
	_irq_gsi[vec] = (int32_t)gsi;
	return vec;
}

int AuX64RouteLegacyIRQ(uint8_t isa_irq) {
	uint16_t flags = 0;
	uint32_t gsi = X64AcpiIsaToGsi(isa_irq, &flags);
	bool level = (flags & X64_MPS_TRIGGER_MASK) == X64_MPS_TRIGGER_LEVEL;
	bool low = (flags & X64_MPS_POLARITY_MASK) == X64_MPS_POLARITY_LOW;
	return AuX64RouteGSI(gsi, level, low);
}

void GICRegisterSPIHandler(void* fptr, int spi) {
	if (spi < 0 || spi > 255)
		return;
	_irq_handler[spi] = fptr;
}

void* GICGetSPIHandler(int spi) {
	if (spi < 0 || spi > 255)
		return NULL;
	return _irq_handler[spi];
}

void GICClearSPIHandler(int spi) {
	if (spi < 0 || spi > 255)
		return;
	_irq_handler[spi] = NULL;
}

void GICCallSPIHandler(int spi) {
	if (spi < 0 || spi > 255)
		return;
	irq_callback cb = (irq_callback)_irq_handler[spi];
	if (cb)
		cb(spi);
}

void GICEnableSPIIRQ(uint32_t irq) {
	if (irq < 256 && _irq_gsi[irq] >= 0)
		ioapicSetMask((uint32_t)_irq_gsi[irq], false);
}

void GICEnableIRQ(uint32_t irq) {
	GICEnableSPIIRQ(irq);
}

void GICMaskIRQ(uint32_t irq) {
	if (irq < 256 && _irq_gsi[irq] >= 0)
		ioapicSetMask((uint32_t)_irq_gsi[irq], true);
}

void GICUnmaskIRQ(uint32_t irq) {
	GICEnableSPIIRQ(irq);
}

/* nothing is latched by software: the local APIC keeps its own IRR */
void GICClearPendingIRQ(uint32_t irq) {
	(void)irq;
}

void GICCheckPending(uint32_t irq) {
	(void)irq;
}

void GICDumpSPI(uint32_t irq) {
	UARTDebugOut("[irq]: vector %d handler %x gsi %d \r\n", irq, _irq_handler[irq & 0xFF],
				 _irq_gsi[irq & 0xFF]);
}

/* power down / reset: silence the timer and every I/O APIC pin */
void GICDisable() {
	X64LAPICTimerStop();
	for (uint32_t i = 0; i < _ioapic_count; i++)
		for (uint32_t pin = 0; pin < _ioapic[i].pins; pin++)
			ioapicWrite(i, IOAPIC_REDTBL + 2 * pin, IOAPIC_MASKED);
}

/* every vector is delivered to the boot core */
void GICSetTargetCPU(int spi) {
	(void)spi;
}

void GICEnablePPILocal(uint32_t irq) {
	(void)irq;
}

void GICSendEOI(uint32_t irqnum) {
	(void)irqnum;
	X64LAPICEOI();
}

/**
 * @brief GICSendSGI -- inter processor interrupt `sgi` (AU_IPI_*) to a core
 */
void GICSendSGI(uint32_t cpu, uint32_t sgi) {
	AuSendIPI(cpu, sgi);
}

void AuSendIPI(uint32_t cpu, uint32_t ipi) {
	if (cpu >= AU_MAX_CPUS || !_lapic)
		return;
	X64LAPICSendIPI(_x64_percpu[cpu].apic_id, (uint8_t)(X64_IPI_VECTOR_BASE + ipi));
}

/* ---------------------------------------------------------------------
 * Interrupt work and the BKL (see Hal/vector.c): interrupt work runs
 * under the BKL; if another core owns it the work is queued (an I/O APIC
 * pin is masked until then) and the owner gets an IPI to run it nested in
 * its own BKL hold.
 * --------------------------------------------------------------------- */
#define IRQ_DEFER_WORDS (256 / 64)
static volatile uint64_t s_irq_deferred[IRQ_DEFER_WORDS];

static void irqTickWork(void) {
	AuroraTimerRunExpired();
#ifdef __XENEVA_BYPASS_VIRTIO_INPUT__
	extern void virtio_poll_input_vqs(void);
	virtio_poll_input_vqs();
#endif
}

static void irqRunWork(uint32_t irq) {
	if (irq == X64_VECTOR_TIMER) {
		irqTickWork();
	} else if (irq >= X64_VECTOR_DEVICE_BASE && irq <= X64_VECTOR_DEVICE_LAST) {
		GICCallSPIHandler(irq);
		GICUnmaskIRQ(irq);
	}
}

static void irqDeferredKick(void) {
	int owner = AuBKLOwnerCPU();
	AuSendIPI(owner >= 0 ? (uint32_t)owner : AuGetCPUNum(), AU_IPI_DEFERRED_IRQ);
}

static void irqDefer(uint32_t irq) {
	GICMaskIRQ(irq);
	__atomic_fetch_or(&s_irq_deferred[irq / 64], 1ULL << (irq % 64), __ATOMIC_RELEASE);
	irqDeferredKick();
}

static void irqRunOrDefer(uint32_t irq) {
	if (AuBKLTryLock()) {
		irqRunWork(irq);
		AuBKLUnlock();
	} else {
		irqDefer(irq);
	}
}

static void AuDeferredIRQRun(void) {
	bool any = false;
	for (int w = 0; w < IRQ_DEFER_WORDS; w++)
		if (s_irq_deferred[w])
			any = true;
	if (!any)
		return;
	if (!AuBKLTryLock()) {
		irqDeferredKick();
		return;
	}
	for (int w = 0; w < IRQ_DEFER_WORDS; w++) {
		uint64_t bits = __atomic_exchange_n(&s_irq_deferred[w], 0, __ATOMIC_ACQ_REL);
		while (bits) {
			uint32_t bit = (uint32_t)__builtin_ctzll(bits);
			bits &= bits - 1;
			irqRunWork((uint32_t)w * 64 + bit);
		}
	}
	AuBKLUnlock();
}

extern void X64TlbShootdownHandle(void);

/**
 * @brief X64IrqDispatch -- every hardware interrupt (vector >= 32)
 * @param frame -- the interrupted register frame
 */
void X64IrqDispatch(void* frame) {
	X64Registers* regs = (X64Registers*)frame;
	uint32_t vec = (uint32_t)regs->vector;

	if (vec == X64_VECTOR_SPURIOUS)
		return; /* no EOI for the spurious vector */

	if (vec >= X64_VECTOR_LEGACY_BASE && vec < X64_VECTOR_LEGACY_BASE + 16)
		return; /* a spurious 8259 interrupt: the PICs are masked */

	if (vec == X64_IPI_VECTOR_BASE + AU_IPI_RESCHED) {
		X64LAPICEOI();
		X64PerCPU* c = AuGetPerCPU();
		if (c)
			__atomic_store_n(&c->ipi_pending, 0, __ATOMIC_RELEASE);
		AuDeferredIRQRun();
		AuScheduleThread(regs);
		return;
	}
	if (vec == X64_IPI_VECTOR_BASE + AU_IPI_DEFERRED_IRQ) {
		X64LAPICEOI();
		AuDeferredIRQRun();
		return;
	}
	if (vec == X64_IPI_VECTOR_BASE + AU_IPI_TLB_SHOOTDOWN) {
		X64TlbShootdownHandle();
		X64LAPICEOI();
		return;
	}

	if (vec == X64_VECTOR_TIMER) {
		X64LAPICEOI();
		X64PerCPU* cpu = AuGetPerCPU();
		if (cpu) {
			cpu->tick_count++;
			cpu->sched_tick = 1;
		}
		/* secondary cores only schedule on their tick: kernel timers and
		 * polling stay on the boot core */
		if (cpu && cpu->cpu_num != 0) {
			AuScheduleThread(regs);
			return;
		}
		AuroraTimerUpdateClock();
		irqRunOrDefer(X64_VECTOR_TIMER);
		AuDeferredIRQRun();
		AuScheduleThread(regs);
		return;
	}

	if (vec >= X64_VECTOR_DEVICE_BASE && vec <= X64_VECTOR_DEVICE_LAST) {
		/* masked at the I/O APIC first if deferred, then EOI */
		irqRunOrDefer(vec);
		X64LAPICEOI();
		return;
	}
	X64LAPICEOI();
}
