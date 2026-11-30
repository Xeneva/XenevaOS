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

#ifndef __RPI5_HCODE_H__
#define __RPI5_HCODE_H__

/*
 * Raspberry Pi 5 hard coded addresses under the names the board neutral
 * KernelAA64 code uses (aa64hcode.h, same role as Hal/AA64/qemu.h and
 * Hal/AA64/rpi3.h). Unlike the Pi 3, the BCM2712 has a real GIC-400 and
 * a PL011 console, so the generic GICv2 and PL011 paths drive it.
 */

#ifdef __TARGET_BUILD_RPI5__

#include <Board/Rpi5/bcm2712.h>

/* GIC related informations */
#define GIC_DIST	BCM2712_GICD_BASE
#define GIC_CPU		BCM2712_GICC_BASE
#define GIC_HYP		BCM2712_GICH_BASE
#define GIC_VCPU	BCM2712_GICV_BASE
/* GICv2: no redistributor, no ITS, no v2m MSI frame */
#define GIC_REDIST	0
#define GIC_ITS		0
#define GIC_V2M		0

/* serial console: the debug UART, programmed by LittleBoot */
#define UART0		BCM2712_UART10_BASE
#define UART0_IRQ	BCM2712_UART10_IRQ

/* no PL031: the Pi 5 RTC lives in the PMIC and is read through the
 * firmware mailbox (AuRPI5GetRTCTime). Drivers/rtcmmio.c is compiled
 * on every board but never started on this one. */
#define RTC			0

#endif

#endif
