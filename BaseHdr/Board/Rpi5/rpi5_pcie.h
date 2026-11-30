/**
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

#ifndef __RPI5_PCIE_H__
#define __RPI5_PCIE_H__

#ifdef __TARGET_BUILD_RPI5__

#include <stdint.h>
#include <stdbool.h>
#include <aurora.h>
#include <Board/Rpi5/bcm2712.h>

/*
 * BCM2712 PCIe root complex 2 and the RP1 behind it.
 *
 * The kernel's PCIe layer (pcie.c) is ECAM shaped: a device is a virtual
 * address and its config registers are read at address + reg. Here bus 0
 * is the root complex's own register block, and every device behind it
 * shares one 4 KiB data window selected by an index register. So
 * AuRPI5PCIeConfigAddress hands out the data window after selecting the
 * device, and pcie.c calls AuRPI5PCIeSelect before each access so a
 * device address kept from an earlier scan still reaches the right device.
 */

/*
 * AuRPI5PCIeInitialize -- bring the link to RP1 up, configure the root
 * port and enable RP1's memory BARs
 * @return true if RP1 answered
 */
extern bool AuRPI5PCIeInitialize();

/*
 * AuRPI5PCIeConfigAddress -- virtual address of the config space of
 * bus/dev/func, 0 if no such device can exist
 */
extern uint64_t AuRPI5PCIeConfigAddress(int bus, int dev, int func);

/*
 * AuRPI5PCIeSelect -- point the config data window at bus/dev/func
 * (no-op for the root complex on bus 0)
 */
extern void AuRPI5PCIeSelect(int bus, int dev, int func);

/*
 * AuRPI5PCIeReport -- one line about the link and RP1, for the console
 */
extern void AuRPI5PCIeReport();

/*
 * AuRPI5RP1Available -- the link is up and RP1's BARs are enabled: its
 * peripherals answer at RP1_PERIPH_BASE (CPU physical), which drivers map
 * with AuMapMMIO
 */
AU_EXTERN AU_EXPORT bool AuRPI5RP1Available();

#endif

#endif
