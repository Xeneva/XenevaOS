/**
* @file initrd.h
* 
* BSD 2-Clause License
*
* Copyright (c) 2022-2023, Manas Kamal Choudhury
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

#ifndef __INITRD_H__
#define __INITRD_H__

#include <stdint.h>
#include <aurora.h>
#include <Fs/vdisk.h>

/**
 * @brief AuInitrdInitialize -- initialize ramdisk
 * @param info -- Pointer to Kernel Boot information
 */
extern void AuInitrdInitialize(KERNEL_BOOT_INFO* info);

/*
 * AuRamdiskSectorPhys -- the physical address of a sector of the ramdisk,
 * 0 when disk is not the ramdisk. Files on it are in memory already: their
 * pages can be mapped where they are (Hal/linux_mm.c).
 */
extern uint64_t AuRamdiskSectorPhys(AuVDisk* disk, uint64_t lba);

/* AuRamdiskContains -- is phys one of the ramdisk's pages */
extern bool AuRamdiskContains(uint64_t phys);

#endif