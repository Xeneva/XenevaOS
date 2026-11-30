/**
* @file x86_64_irq.h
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

#ifndef __X86_64_IRQ_H__
#define __X86_64_IRQ_H__

#include <stdint.h>
#if defined(__GNUC__) || defined(__clang__)
#ifndef __cplusplus
#include <stdbool.h>
#endif
#endif
#include <aurora.h>

/*
 * The kernel's interrupt controller interface on x86_64.
 *
 * Drivers and the shared kernel code use one interrupt API (first written
 * against the AArch64 GIC, hence the GIC/AuGIC names). On x86_64 an
 * interrupt id is the IDT vector it is delivered on:
 *
 *   AuGICAllocateSPI       a free device vector (MSI/MSI-X or I/O APIC)
 *   AuGICGetMSIAddress/Data  MSI message for that vector, aimed at the
 *                          boot core's local APIC (fixed, edge)
 *   GICRegisterSPIHandler  handler run for the vector
 *   GICEnableSPIIRQ / GICMaskIRQ / GICUnmaskIRQ
 *                          unmask/mask the I/O APIC pin routed to the vector
 *                          (MSI vectors have no pin: nothing to do)
 *   GICSendEOI             local APIC end of interrupt
 *   GICSendSGI(cpu, ipi)   inter processor interrupt AU_IPI_* to a core
 *
 * Implemented in KernelAA64/Hal/x86_64/x86_64_irq.c.
 */

/* IDT layout */
#define X64_VECTOR_EXC_LAST	   31
#define X64_VECTOR_LEGACY_BASE 0x20 /* 8259 PIC, remapped then masked */
#define X64_VECTOR_DEVICE_BASE 0x30 /* first vector handed to devices */
#define X64_VECTOR_DEVICE_LAST 0xDF
#define X64_VECTOR_TIMER	   0xE0 /* local APIC timer: the scheduler tick */
/* 0xF0..0xF7: IPIs (X64_IPI_VECTOR_BASE + AU_IPI_*) */
#define X64_VECTOR_SPURIOUS 0xFF

/* the scheduler tick's interrupt id (27 on AArch64: the virtual timer PPI) */
#define AU_IRQ_TIMER X64_VECTOR_TIMER

AU_EXTERN AU_EXPORT void GICEnableIRQ(uint32_t irq);
AU_EXTERN AU_EXPORT void GICEnableSPIIRQ(uint32_t irq);
AU_EXTERN AU_EXPORT void GICClearPendingIRQ(uint32_t irq);
extern void GICCheckPending(uint32_t irq);
extern void GICDumpSPI(uint32_t irq);
AU_EXTERN AU_EXPORT uint64_t AuGICGetMSIAddress(int interruptID);
AU_EXTERN AU_EXPORT uint32_t AuGICGetMSIData(int interruptID);
AU_EXTERN AU_EXPORT int AuGICAllocateSPI();
AU_EXTERN AU_EXPORT void AuGICDeallocateSPI(int spiID);
AU_EXTERN AU_EXPORT void GICSendEOI(uint32_t irqnum);
AU_EXTERN AU_EXPORT void GICSetTargetCPU(int spi);
AU_EXTERN AU_EXPORT void GICRegisterSPIHandler(void* fptr, int spi);
AU_EXTERN AU_EXPORT void* GICGetSPIHandler(int spi);
AU_EXTERN AU_EXPORT void GICClearSPIHandler(int spi);
extern void GICCallSPIHandler(int spi);
extern void GICSendSGI(uint32_t cpu, uint32_t sgi);
extern void GICMaskIRQ(uint32_t irq);
extern void GICUnmaskIRQ(uint32_t irq);
extern void GICEnablePPILocal(uint32_t irq);
extern void GICDisable();

/* ---------------------------------------------------------------------
 * x86_64 interrupt hardware
 * --------------------------------------------------------------------- */

/**
 * @brief X64IrqInitialize -- mask the 8259s, bring up the boot core's
 * local APIC and every I/O APIC listed in the MADT
 */
extern void X64IrqInitialize();

/**
 * @brief X64LAPICInitializeLocal -- enable the calling core's local APIC
 */
extern void X64LAPICInitializeLocal();

/** @brief X64LAPICGetID -- local APIC id of the calling core */
extern uint32_t X64LAPICGetID();

/** @brief X64LAPICEOI -- end of interrupt on the calling core */
extern void X64LAPICEOI();

/**
 * @brief X64LAPICSendIPI -- send `vector` to the local APIC `apic_id`
 */
extern void X64LAPICSendIPI(uint32_t apic_id, uint8_t vector);

/** @brief X64LAPICSendInit / X64LAPICSendStartup -- AP start sequence */
extern void X64LAPICSendInit(uint32_t apic_id);
extern void X64LAPICSendStartup(uint32_t apic_id, uint8_t page);

/** local APIC timer of the calling core */
extern void X64LAPICTimerCalibrate();
extern void X64LAPICTimerStart(uint32_t hz);
extern void X64LAPICTimerStop();

/**
 * @brief AuX64RouteLegacyIRQ -- route an ISA interrupt (after the MADT
 * interrupt source overrides) through the I/O APIC to a fresh vector,
 * masked; returns the interrupt id (vector) or -1
 */
AU_EXTERN AU_EXPORT int AuX64RouteLegacyIRQ(uint8_t isa_irq);

/**
 * @brief AuX64RouteGSI -- route a global system interrupt through the I/O
 * APIC, masked; level/low for PCI INTx, edge/high for ISA
 */
AU_EXTERN AU_EXPORT int AuX64RouteGSI(uint32_t gsi, bool level, bool active_low);

/**
 * @brief X64IrqDispatch -- C entry of every hardware interrupt
 */
extern void X64IrqDispatch(void* regs);

#endif
