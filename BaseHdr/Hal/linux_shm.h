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

#ifndef __LINUX_SHM_H__
#define __LINUX_SHM_H__

/*
 * Shared memory objects for Linux guests (Hal/linux_shm.c): the pages
 * behind memfd_create descriptors and binder's receive areas. An object
 * lives while a holder (a descriptor's node, a binder process) keeps it or
 * any address space maps one of its pages (Hal/linux_mm.c AREA_SHARED).
 */

#include <stdint.h>
#include <stddef.h>
#include <process.h>
#include <Hal/linux_mm.h>

typedef struct _lnx_shm_ LnxShm;

LnxShm* AuLinuxShmCreate(const char* name, uint64_t size);
/* one more holder (a descriptor of a shared object) */
void AuLinuxShmGet(LnxShm* s);
/* a holder lets go */
void AuLinuxShmPut(LnxShm* s);
/* grow (zeroed pages) or shrink; false: out of memory */
bool AuLinuxShmResize(LnxShm* s, uint64_t size);
uint64_t AuLinuxShmSize(LnxShm* s);
const char* AuLinuxShmName(LnxShm* s);
/* bytes at off, through the kernel's view of the pages */
size_t AuLinuxShmIO(LnxShm* s, uint64_t off, void* buf, size_t len, bool write);
/* mmap of the object at off: MAP_SHARED shows its pages, MAP_PRIVATE copies */
int64_t AuLinuxShmMap(LnxShm* s, AuProcess* proc, uint64_t addr, size_t len, int prot, int flags,
					  uint64_t off);
uint32_t* AuLinuxShmSeals(LnxShm* s);

#endif
