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

/*
 * Shared memory objects: an array of physical pages, zeroed when they are
 * added. memfd_create descriptors hold one (through their node), binder
 * holds one per receive area; mappings show its pages in place
 * (AREA_SHARED), so every process mapping it sees the same bytes, across
 * fork and binder descriptor passing too. The pages go when the last
 * holder has let go and no address space maps any of them.
 */

#include <aurora.h>
#include <_null.h>
#include <string.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Hal/linux_mm.h>
#include <Hal/linux_shm.h>

#define LNX_MAP_SHARED 0x01
#define LNX_EINVAL	   22
#define LNX_ENOMEM	   12

struct _lnx_shm_ {
	LnxPagesObj base; /* first: the mapping layer's view */
	uint64_t* pages;
	size_t npages, cap;
	uint64_t size;
	int holders;
	int64_t mapped;
	uint32_t seals;
	char name[64];
};

static void shm_maybe_free(LnxShm* s) {
	if (s->holders > 0 || s->mapped > 0)
		return;
	for (size_t i = 0; i < s->npages; i++)
		if (s->pages[i])
			AuPmmngrReleasePage(s->pages[i]);
	if (s->pages)
		kfree(s->pages);
	kfree(s);
}

static void shm_mapped(LnxPagesObj* o, int64_t pages) {
	LnxShm* s = (LnxShm*)o;
	s->mapped += pages;
	if (s->mapped < 0)
		s->mapped = 0;
	shm_maybe_free(s);
}

LnxShm* AuLinuxShmCreate(const char* name, uint64_t size) {
	LnxShm* s = (LnxShm*)kmalloc(sizeof(LnxShm));
	if (!s)
		return NULL;
	memset(s, 0, sizeof(LnxShm));
	s->base.mapped = shm_mapped;
	s->holders = 1;
	if (name)
		strncpy(s->name, name, sizeof(s->name) - 1);
	if (size && !AuLinuxShmResize(s, size)) {
		kfree(s);
		return NULL;
	}
	return s;
}

void AuLinuxShmGet(LnxShm* s) {
	if (s)
		s->holders++;
}

void AuLinuxShmPut(LnxShm* s) {
	if (!s)
		return;
	s->holders--;
	shm_maybe_free(s);
}

bool AuLinuxShmResize(LnxShm* s, uint64_t size) {
	size_t need = (size_t)((size + PAGE_SIZE - 1) / PAGE_SIZE);
	if (need > s->cap) {
		size_t cap = s->cap ? s->cap : 16;
		while (cap < need)
			cap *= 2;
		uint64_t* p = (uint64_t*)kmalloc(sizeof(uint64_t) * cap);
		if (!p)
			return false;
		memset(p, 0, sizeof(uint64_t) * cap);
		if (s->pages) {
			memcpy(p, s->pages, sizeof(uint64_t) * s->npages);
			kfree(s->pages);
		}
		s->pages = p;
		s->cap = cap;
	}
	while (s->npages < need) {
		uint64_t ph = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
		if (!ph || ph == PMM_INVALID_PHYS)
			return false;
		memset((void*)P2V(ph), 0, PAGE_SIZE);
		s->pages[s->npages++] = ph;
	}
	/* shrinking keeps the pages (a mapping may show them): the bytes past
	 * the new end read as zeros when it grows again */
	if (size < s->size) {
		uint64_t from = size;
		uint64_t to = s->size < s->npages * PAGE_SIZE ? s->size : s->npages * PAGE_SIZE;
		while (from < to) {
			size_t pg = from / PAGE_SIZE, po = from % PAGE_SIZE;
			size_t n = PAGE_SIZE - po < to - from ? PAGE_SIZE - po : to - from;
			memset((uint8_t*)P2V(s->pages[pg]) + po, 0, n);
			from += n;
		}
	}
	s->size = size;
	return true;
}

uint64_t AuLinuxShmSize(LnxShm* s) {
	return s ? s->size : 0;
}

const char* AuLinuxShmName(LnxShm* s) {
	return s ? s->name : "";
}

uint32_t* AuLinuxShmSeals(LnxShm* s) {
	return &s->seals;
}

size_t AuLinuxShmIO(LnxShm* s, uint64_t off, void* buf, size_t len, bool write) {
	if (!s || off >= s->size)
		return 0;
	if (len > s->size - off)
		len = (size_t)(s->size - off);
	uint8_t* b = (uint8_t*)buf;
	size_t done = 0;
	while (done < len) {
		size_t pg = (off + done) / PAGE_SIZE, po = (off + done) % PAGE_SIZE;
		size_t n = PAGE_SIZE - po < len - done ? PAGE_SIZE - po : len - done;
		uint8_t* k = (uint8_t*)P2V(s->pages[pg]) + po;
		if (write)
			memcpy(k, b + done, n);
		else
			memcpy(b + done, k, n);
		done += n;
	}
	return done;
}

/* MAP_PRIVATE: the bytes copied, page by page */
static void shm_reader(void* ctx, uint64_t off, void* dst, size_t len) {
	memset(dst, 0, len);
	AuLinuxShmIO((LnxShm*)ctx, off, dst, len, false);
}

int64_t AuLinuxShmMap(LnxShm* s, AuProcess* proc, uint64_t addr, size_t len, int prot, int flags,
					  uint64_t off) {
	if (!s || !len || (off & (PAGE_SIZE - 1)))
		return -LNX_EINVAL;
	if (!(flags & LNX_MAP_SHARED))
		return AuLinuxMmapFile(proc, addr, len, prot, flags, off, shm_reader, NULL, s);
	size_t first = (size_t)(off / PAGE_SIZE);
	size_t avail = first < s->npages ? s->npages - first : 0;
	return AuLinuxMmapShared(proc, addr, len, prot, flags, s->pages + first, avail, &s->base);
}
