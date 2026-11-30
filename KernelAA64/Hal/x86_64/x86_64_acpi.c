/**
* @file x86_64_acpi.c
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
 * ACPI on x86_64: the AuACPI* interface of Hal/basicacpi.h (MCFG for PCIe)
 * plus what the local/I/O APICs, SMP and power control need from the MADT
 * and FADT. Firmware tables are physical addresses: every table is reached
 * through the direct map (P2V), the low identity map is gone after boot.
 */

#include <Hal/basicacpi.h>
#include <Hal/x86_64/x86_64_acpi.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Mm/pmmngr.h>
#include <Mm/kmalloc.h>
#include <Drivers/uart.h>
#include <aucon.h>
#include <string.h>
#include <_null.h>

#define X64_ACPI_MAX_CPUS 64

typedef struct {
	acpiSysDescHeader header;
	uint32_t event_timer_block_id;
	acpiGenAddr base;
	uint8_t hpet_number;
	uint16_t minimum_tick;
	uint8_t page_protection;
} __attribute__((packed)) X64AcpiHpet;

static AuroraBasicACPI _acpi;
static bool _pcie_supported;
static void* _rsdp;
static uint64_t _lapic_base = 0xFEE00000ULL;
static uint32_t _cpu_count;
static uint8_t _lapic_ids[X64_ACPI_MAX_CPUS];
static X64IOApicInfo _ioapics[X64_ACPI_MAX_IOAPIC];
static uint32_t _ioapic_count;
static struct {
	uint8_t isa;
	uint32_t gsi;
	uint16_t flags;
} _iso[X64_ACPI_MAX_ISO];
static uint32_t _iso_count;
static uint64_t _hpet_base;

static inline void* acpiPtr(uint64_t phys) {
	return phys ? (void*)P2V(phys) : NULL;
}

static bool acpiSig(acpiSysDescHeader* h, const char* sig) {
	return h && h->signature[0] == sig[0] && h->signature[1] == sig[1] &&
		   h->signature[2] == sig[2] && h->signature[3] == sig[3];
}

static void acpiParseMADT(acpiMadt* madt) {
	_lapic_base = madt->localApicAddr;
	uint8_t* p = (uint8_t*)madt + sizeof(acpiMadt);
	uint8_t* end = (uint8_t*)madt + madt->header.length;
	while (p + sizeof(acpiApicHeader) <= end) {
		acpiApicHeader* h = (acpiApicHeader*)p;
		if (h->length < 2)
			break;
		switch (h->type) {
		case ACPI_APICTYPE_LAPIC: {
			acpiLocalApic* l = (acpiLocalApic*)h;
			/* enabled, or online capable */
			if ((l->flags & 3) && _cpu_count < X64_ACPI_MAX_CPUS)
				_lapic_ids[_cpu_count++] = l->lapicId;
			break;
		}
		case ACPI_APICTYPE_IOAPIC: {
			acpiIoApic* io = (acpiIoApic*)h;
			if (_ioapic_count < X64_ACPI_MAX_IOAPIC) {
				_ioapics[_ioapic_count].id = io->ioApicId;
				_ioapics[_ioapic_count].address = io->ioApicAddr;
				_ioapics[_ioapic_count].gsi_base = io->gsiBase;
				_ioapic_count++;
			}
			break;
		}
		case ACPI_APICTYPE_ISOVER: {
			apic_interrupt_override* o = (apic_interrupt_override*)h;
			if (_iso_count < X64_ACPI_MAX_ISO) {
				_iso[_iso_count].isa = o->source;
				_iso[_iso_count].gsi = o->interrupt;
				_iso[_iso_count].flags = o->flags;
				_iso_count++;
			}
			break;
		}
		case ACPI_APICTYPE_LAPIC_AOS: {
			/* 64 bit local APIC address override */
			uint64_t addr = *(uint64_t*)(p + 4);
			_lapic_base = addr;
			break;
		}
		default:
			break;
		}
		p += h->length;
	}
	_acpi.num_cpu = (uint8_t)_cpu_count;
	UARTDebugOut("[acpi]: %d cpus, %d I/O APICs, %d overrides, LAPIC %x \r\n", _cpu_count,
				 _ioapic_count, _iso_count, _lapic_base);
}

/* \_S5 package: SLP_TYPa/b for the soft off state */
static void acpiParseS5(acpiDsdt* dsdt) {
	uint8_t* p = (uint8_t*)dsdt + sizeof(acpiSysDescHeader);
	uint8_t* end = (uint8_t*)dsdt + dsdt->header.length;
	for (; p + 4 < end; p++) {
		if (memcmp(p, "_S5_", 4) != 0)
			continue;
		/* NameOp (0x08), optionally preceded by a root '\' */
		if (!(p[-1] == 0x08 || (p[-2] == 0x08 && p[-1] == '\\')))
			continue;
		uint8_t* q = p + 4;
		if (*q != 0x12) /* PackageOp */
			continue;
		q++;
		q += ((*q & 0xC0) >> 6) + 1; /* PkgLength */
		q++;						 /* NumElements */
		if (*q == 0x0A)				 /* BytePrefix */
			q++;
		_acpi.slp_typa = (uint16_t)(*q) << 10;
		q++;
		if (*q == 0x0A)
			q++;
		_acpi.slp_typb = (uint16_t)(*q) << 10;
		return;
	}
}

/**
 * @brief AuACPIInitialise -- find the tables the kernel uses
 * @param acpi_base -- physical address of the RSDP (from the loader)
 */
void AuACPIInitialise(void* acpi_base) {
	memset(&_acpi, 0, sizeof(_acpi));
	_pcie_supported = false;
	if (!acpi_base) {
		AuTextOut("[acpi]: no RSDP, running without ACPI \r\n");
		return;
	}
	_rsdp = acpi_base;
	acpiRsdp* rsdp = (acpiRsdp*)acpiPtr((uint64_t)acpi_base);
	acpiXsdt* xsdt = (rsdp->revision >= 2) ? (acpiXsdt*)acpiPtr(rsdp->xsdtAddr) : NULL;
	acpiRsdt* rsdt = (acpiRsdt*)acpiPtr(rsdp->rsdtAddr);
	int entries = 0;
	if (xsdt)
		entries = (xsdt->header.length - sizeof(acpiSysDescHeader)) / 8;
	else if (rsdt)
		entries = (rsdt->header.length - sizeof(acpiSysDescHeader)) / 4;
	_acpi.revision = rsdp->revision;

	for (int i = 0; i < entries; i++) {
		uint64_t phys = xsdt ? xsdt->entry[i] : rsdt->entry[i];
		acpiSysDescHeader* h = (acpiSysDescHeader*)acpiPtr(phys);
		if (!h)
			continue;
		if (acpiSig(h, ACPI_SIG_FADT))
			_acpi.fadt = (acpiFadt*)h;
		else if (acpiSig(h, ACPI_SIG_APIC))
			_acpi.madt = (acpiMadt*)h;
		else if (acpiSig(h, ACPI_SIG_MCFG)) {
			_acpi.mcfg = (acpiMcfg*)h;
			_pcie_supported = true;
		} else if (acpiSig(h, ACPI_SIG_HPET)) {
			X64AcpiHpet* hp = (X64AcpiHpet*)h;
			_hpet_base = hp->base.address;
		}
	}

	if (_acpi.fadt) {
		acpiFadt* f = _acpi.fadt;
		uint64_t dsdt = (f->header.length > 148 && f->xDsdtAddr) ? f->xDsdtAddr : f->dsdtAddr;
		_acpi.dsdt = (acpiDsdt*)acpiPtr(dsdt);
		if (f->facsAddr)
			_acpi.facs = (acpiFacs*)acpiPtr(f->facsAddr);
		if (_acpi.dsdt)
			acpiParseS5(_acpi.dsdt);
	}
	if (_acpi.madt)
		acpiParseMADT(_acpi.madt);
	if (_cpu_count == 0) {
		/* no MADT: just this core */
		uint32_t ebx = 0;
		x64_cpuid(1, 0, NULL, &ebx, NULL, NULL);
		_lapic_ids[0] = (uint8_t)(ebx >> 24);
		_cpu_count = 1;
	}
	UARTDebugOut("[acpi]: rev %d, FADT %x MADT %x MCFG %x HPET %x \r\n", _acpi.revision,
				 _acpi.fadt, _acpi.madt, _acpi.mcfg, _hpet_base);
}

/* put the hardware into ACPI mode (SCI_EN) if the firmware did not */
void AuACPIEnable() {
	acpiFadt* f = _acpi.fadt;
	if (!f || !f->sciCmdPort || !f->acpiEnable)
		return;
	if (x64_inportw((uint16_t)f->pm1aCtrlBlock) & ACPI_PMCTRL_SCI_EN)
		return;
	x64_outportb((uint16_t)f->sciCmdPort, f->acpiEnable);
	for (int i = 0; i < 300; i++) {
		if (x64_inportw((uint16_t)f->pm1aCtrlBlock) & ACPI_PMCTRL_SCI_EN)
			break;
		for (volatile int d = 0; d < 100000; d++)
			;
	}
}

acpiMcfg* AuACPIGetMCFG() {
	return _acpi.mcfg;
}

bool AuACPIPCIESupported() {
	return _pcie_supported;
}

void* AuACPIGetRSDP() {
	return _rsdp;
}

uint8_t AuGetCPUCount() {
	return (uint8_t)_cpu_count;
}

uint32_t X64AcpiGetCPUCount() {
	return _cpu_count;
}

uint32_t X64AcpiGetLapicId(uint32_t index) {
	return index < _cpu_count ? _lapic_ids[index] : 0xFF;
}

uint64_t X64AcpiGetLapicBase() {
	return _lapic_base;
}

uint32_t X64AcpiGetIOApicCount() {
	return _ioapic_count;
}

X64IOApicInfo* X64AcpiGetIOApic(uint32_t index) {
	return index < _ioapic_count ? &_ioapics[index] : NULL;
}

uint32_t X64AcpiIsaToGsi(uint8_t isa_irq, uint16_t* flags) {
	for (uint32_t i = 0; i < _iso_count; i++) {
		if (_iso[i].isa == isa_irq) {
			if (flags)
				*flags = _iso[i].flags;
			return _iso[i].gsi;
		}
	}
	if (flags)
		*flags = 0; /* ISA default: edge, active high */
	return isa_irq;
}

uint16_t X64AcpiGetPMTimerPort() {
	return _acpi.fadt ? (uint16_t)_acpi.fadt->pmTimerBlock : 0;
}

uint64_t X64AcpiGetHPETBase() {
	return _hpet_base;
}

/**
 * @brief X64AcpiShutdown -- enter S5 (soft off)
 */
void X64AcpiShutdown() {
	acpiFadt* f = _acpi.fadt;
	if (f && f->pm1aCtrlBlock) {
		AuACPIEnable();
		x64_outportw((uint16_t)f->pm1aCtrlBlock, _acpi.slp_typa | ACPI_PMCTRL_SLP_EN);
		if (f->pm1bCtrlBlock)
			x64_outportw((uint16_t)f->pm1bCtrlBlock, _acpi.slp_typb | ACPI_PMCTRL_SLP_EN);
	}
	/* QEMU without (working) ACPI: the isa-debug-exit and the Bochs ports */
	x64_outportw(0x604, 0x2000);
	x64_outportw(0xB004, 0x2000);
}

void AuACPIShutdown() {
	X64AcpiShutdown();
}

/**
 * @brief X64AcpiReset -- reset through the FADT reset register, then the
 * PCI reset control port, then the keyboard controller
 */
void X64AcpiReset() {
	acpiFadt* f = _acpi.fadt;
	if (f && f->header.length >= 129 && (f->flags & (1u << 10)) && f->resetReg.address) {
		if (f->resetReg.addrSpaceId == 1)
			x64_outportb((uint16_t)f->resetReg.address, f->resetValue);
		else if (f->resetReg.addrSpaceId == 0)
			*(volatile uint8_t*)P2V(f->resetReg.address) = f->resetValue;
	}
	x64_outportb(0xCF9, 0x06);
	for (volatile int d = 0; d < 1000000; d++)
		;
	x64_outportb(0x64, 0xFE);
}
