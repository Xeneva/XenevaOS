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

#ifndef __BOOT_DIAG_H__
#define __BOOT_DIAG_H__

#include <stdint.h>
#include <aurora.h>

/*
 * Boot progress on the HDMI screen, for boards without a serial console
 * at hand. LittleBoot paints blocks 1-4 along the top edge of the
 * framebuffer and hands the strip over (AuLittleBootProtocol.diagStrip);
 * the kernel continues with white blocks from 5 on, until its own console
 * draws over the screen. A fault paints the whole strip red.
 *
 * Layout must match LittleBoot/littleboot.c (LB_DIAG_*).
 */
#define AU_BOOT_DIAG_BLOCK_W	40
#define AU_BOOT_DIAG_GAP		6
#define AU_BOOT_DIAG_ROWS		16
/* blocks LittleBoot already painted */
#define AU_BOOT_DIAG_LB_STAGES	4

/* kernel stages, in _AuMain order */
#define AU_BOOT_DIAG_ENTRY		1	/* kernel entry reached */
#define AU_BOOT_DIAG_PMM		2	/* physical memory manager up */
#define AU_BOOT_DIAG_HEAP		3	/* virtual memory + kernel heap up */
#define AU_BOOT_DIAG_CPU		4	/* GIC + timer up (AA64CPUPostInitialize) */
#define AU_BOOT_DIAG_BOARD		5	/* board support up */
#define AU_BOOT_DIAG_SMP		6	/* secondary cores started */
#define AU_BOOT_DIAG_INITRD		7	/* root file system mounted */

/*
 * AuBootDiagInitialize -- pick up LittleBoot's progress strip, if any
 * @param info -- kernel boot information
 */
extern void AuBootDiagInitialize(KERNEL_BOOT_INFO* info);

/*
 * AuBootDiagStage -- paint the block of a kernel stage (AU_BOOT_DIAG_*)
 */
extern void AuBootDiagStage(int stage);

/*
 * AuBootDiagFail -- paint the whole strip red: the kernel faulted
 */
extern void AuBootDiagFail();

/*
 * AuBootDiagFinish -- stop using the strip, the console owns the screen
 */
extern void AuBootDiagFinish();

#endif
