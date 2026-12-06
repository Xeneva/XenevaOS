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

#ifndef __LINUX_MM_H__
#define __LINUX_MM_H__

/*
 * Linux memory semantics for PROCESS_TYPE_LINUX guests (Hal/linux_mm.c):
 * mappings are regions first and pages only when touched, as Linux does.
 * Android's runtime depends on it -- bionic's Scudo allocator and ART
 * reserve large PROT_NONE ranges and commit pieces of them later.
 */

#include <stdint.h>
#include <stddef.h>
#include <process.h>

/* mmap for anonymous mappings (a Linux errno, negated, on failure) */
/* an object whose pages a mapping shows (memfd, binder's area): told how
 * many of its pages are mapped (+) or unmapped (-), so it lives as long as
 * any mapping does */
typedef struct _lnx_pages_obj_ {
	void (*mapped)(struct _lnx_pages_obj_* obj, int64_t pages);
} LnxPagesObj;

#define AREA_SHARED 3

int64_t AuLinuxMmap(AuProcess* proc, uint64_t addr, size_t len, int prot, int flags);
/* a MAP_SHARED mapping of an object's pages (phys[0..npages)) */
int64_t AuLinuxMmapShared(AuProcess* proc, uint64_t addr, size_t len, int prot, int flags,
						  const uint64_t* phys, size_t npages, LnxPagesObj* obj);
/* is va in a shared mapping (fork shares the page instead of copying) */
bool AuLinuxMmSharedAt(AuProcess* proc, uint64_t va, LnxPagesObj** obj);
/* before an address space of proc is destroyed: shared pages leave it */
void AuLinuxMmDetachShared(AuProcess* proc, uint64_t* root);
/* reads len bytes of a file at off into dst (kernel address); the rest of
 * dst stays zero */
typedef void (*LnxFileReader)(void* ctx, uint64_t off, void* dst, size_t len);
/* where a whole page of the file already is in memory (the ramdisk), 0:
 * nowhere -- it is read into a page of its own */
typedef uint64_t (*LnxFilePagePhys)(void* ctx, uint64_t off);
/* mmap of a file: a private copy of its bytes */
int64_t AuLinuxMmapFile(AuProcess* proc, uint64_t addr, size_t len, int prot, int flags,
						uint64_t off, LnxFileReader read, LnxFilePagePhys phys_of, void* ctx);
/* a file mapping placed elsewhere, recorded so munmap / mprotect know it */
void AuLinuxMmRecordFile(AuProcess* proc, uint64_t addr, size_t len, int prot);
/* 1: the range was the layer's and is gone; 0: not ours (old path) */
int AuLinuxMunmap(AuProcess* proc, uint64_t addr, size_t len);
int64_t AuLinuxMprotect(AuProcess* proc, uint64_t addr, size_t len, int prot);
int64_t AuLinuxMremap(AuProcess* proc, uint64_t old, size_t old_len, size_t new_len, int flags,
					  uint64_t new_addr);
int64_t AuLinuxMadvise(AuProcess* proc, uint64_t addr, size_t len, int advice);
/* a translation fault at 'far' in a guest: a page is supplied when a
 * mapping allows the access; true: retry the instruction */
bool AuLinuxMmFault(uint64_t far, bool write, bool exec);
/* a read's destination: untouched pages of guest areas get theirs */
void AuLinuxMmTouch(AuProcess* proc, uint64_t addr, size_t len);
void AuLinuxMmFree(AuProcess* proc);
/* the path a descriptor was opened with (NULL clears) */
void AuLinuxFdPathSet(AuProcess* proc, int fd, const char* path);
const char* AuLinuxFdPath(AuProcess* proc, int fd);
/* O_NONBLOCK of descriptors */
void AuLinuxSetNonblock(AuProcess* proc, int fd, bool on);
bool AuLinuxGetNonblock(AuProcess* proc, int fd);
bool AuLinuxMmFork(AuProcess* parent, AuProcess* child);
void AuLinuxMmExecReset(AuProcess* proc, uint64_t* old_root);
/* the i-th area in address order (prot: PROT_* bits, kind 1 anonymous,
 * 2 file); false past the last */
bool AuLinuxMmArea(AuProcess* proc, int i, uint64_t* start, uint64_t* end, int* prot, int* kind);

#endif
