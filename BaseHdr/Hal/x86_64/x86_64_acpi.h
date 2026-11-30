/**
* @file x86_64_acpi.h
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

#ifndef __X86_64_ACPI_H__
#define __X86_64_ACPI_H__

#include <stdint.h>
#if defined(__GNUC__) || defined(__clang__)
#ifndef __cplusplus
#include <stdbool.h>
#endif
#endif
#include <aurora.h>

/*
 * What the x86_64 ACPI layer (Hal/x86_64/x86_64_acpi.c) extracts from the
 * firmware tables for the interrupt controllers, SMP and power control.
 * The AuACPI* interface of Hal/basicacpi.h is implemented there too.
 */

#define X64_ACPI_MAX_IOAPIC 8
#define X64_ACPI_MAX_ISO	16

typedef struct {
	uint8_t id;
	uint32_t address; /* physical MMIO base */
	uint32_t gsi_base;
} X64IOApicInfo;

/* ISA interrupt source override: polarity/trigger flags as in the MADT */
#define X64_MPS_POLARITY_MASK 0x3
#define X64_MPS_POLARITY_LOW  0x3
#define X64_MPS_TRIGGER_MASK  0xC
#define X64_MPS_TRIGGER_LEVEL 0xC

/* number of usable cores and their local APIC ids, in MADT order */
extern uint32_t X64AcpiGetCPUCount();
extern uint32_t X64AcpiGetLapicId(uint32_t index);
/* physical base of the local APICs */
extern uint64_t X64AcpiGetLapicBase();
extern uint32_t X64AcpiGetIOApicCount();
extern X64IOApicInfo* X64AcpiGetIOApic(uint32_t index);
/* the global system interrupt an ISA interrupt arrives on, its MPS flags */
extern uint32_t X64AcpiIsaToGsi(uint8_t isa_irq, uint16_t* flags);
/* the ACPI PM timer I/O port, 0 if none */
extern uint16_t X64AcpiGetPMTimerPort();
/* the HPET MMIO base, 0 if none */
extern uint64_t X64AcpiGetHPETBase();

/* power control */
extern void X64AcpiShutdown();
extern void X64AcpiReset();

#endif
