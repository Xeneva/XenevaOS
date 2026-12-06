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
 * Linux memory semantics for PROCESS_TYPE_LINUX guests.
 *
 * A guest's anonymous mappings are regions ("areas": start, end, Linux
 * protection) kept sorted per process; a page exists only once touched.
 * The first access faults (translation fault, EL0 or the kernel copying
 * into the guest during a syscall); AuLinuxMmFault finds the area and, when
 * its protection allows the access, maps a zeroed page with exactly that
 * protection. PROT_NONE areas reserve address space without memory.
 * mprotect changes areas and the pages already there, munmap and madvise
 * (DONTNEED / FREE) give pages back.
 *
 * Placement: MAP_FIXED replaces whatever was there; a hint is taken when
 * the range is free (no area, no page: the low 4 GiB ART asks for holds
 * the ELF image); otherwise the highest gap between 16 TiB and
 * LNX_MMAP_TOP, away from XenevaOS's own regions (image, 0xC00000000
 * mmap, 0x3000000000 brk, 0xA000000000 stacks).
 *
 * File mappings (AuLinuxMmapFile) are private copies made when mapped:
 * the bytes come through the caller's reader, the pages are the layer's
 * own (freed with the mapping). That is what MAP_PRIVATE means; a
 * MAP_SHARED file mapping gets the same copy (no write-back yet). The
 * dynamic linker maps every library segment this way.
 *
 * Everything runs under the big kernel lock (syscalls and faults from EL0
 * take it), which serialises a process's threads here.
 */

#include <aurora.h>
#include <string.h>
#include <process.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <Hal/AA64/sched.h>
#include <Hal/linux_mm.h>
#include <Fs/initrd.h>

#define LNX_PROT_READ  1
#define LNX_PROT_WRITE 2
#define LNX_PROT_EXEC  4

#define LNX_MAP_FIXED			0x10
#define LNX_MAP_ANON			0x20
#define LNX_MAP_POPULATE		0x8000
#define LNX_MAP_FIXED_NOREPLACE 0x100000

#define LNX_EINVAL 22
#define LNX_ENOMEM 12
#define LNX_EEXIST 17
#define LNX_EFAULT 14

#define LNX_MADV_DONTNEED 4
#define LNX_MADV_FREE	  8

#define LNX_MMAP_BOTTOM 0x0000100000000000ULL /* 16 TiB */
#define LNX_MMAP_TOP	0x00007F0000000000ULL
#define LNX_USER_LIMIT	0x0000800000000000ULL

#define AREA_ANON 1 /* pages are this layer's: freed when unmapped */
#define AREA_FILE 2 /* pages may be shared: unmapped only */
/* AREA_SHARED (Hal/linux_mm.h): an object's pages (memfd, binder's area),
 * unmapped only, the object told how many */

typedef struct {
	uint64_t start, end;
	uint8_t prot;
	uint8_t kind;
	LnxPagesObj* obj; /* AREA_SHARED: whose pages */
} LnxArea;

typedef struct {
	LnxArea* a;
	int n, cap;
	/* the path each descriptor was opened with (/proc/self/fd/N) */
	char* fd_path[FILE_DESC_PER_PROCESS];
	bool cloexec[FILE_DESC_PER_PROCESS];
	bool nonblock[FILE_DESC_PER_PROCESS];
} LnxMm;

static bool mm_reserve(LnxMm* mm, int extra);

static LnxMm* mm_of(AuProcess* proc, bool create) {
	if (!proc)
		return NULL;
	LnxMm* mm = (LnxMm*)proc->linux_mm;
	if (mm || !create)
		return mm;
	mm = (LnxMm*)kmalloc(sizeof(LnxMm));
	if (!mm)
		return NULL;
	memset(mm, 0, sizeof(LnxMm));
	mm->cap = 64;
	mm->n = 0;
	mm->a = (LnxArea*)kmalloc(sizeof(LnxArea) * mm->cap);
	if (!mm->a) {
		kfree(mm);
		return NULL;
	}
	proc->linux_mm = mm;
	return mm;
}

void AuLinuxMmFree(AuProcess* proc) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm)
		return;
	for (int i = 0; i < FILE_DESC_PER_PROCESS; i++)
		if (mm->fd_path[i])
			kfree(mm->fd_path[i]);
	kfree(mm->a);
	kfree(mm);
	proc->linux_mm = NULL;
}

/* ---- descriptor paths ---- */

void AuLinuxFdPathSet(AuProcess* proc, int fd, const char* path) {
	LnxMm* mm = mm_of(proc, path != NULL);
	if (!mm || fd < 0 || fd >= FILE_DESC_PER_PROCESS)
		return;
	if (mm->fd_path[fd]) {
		kfree(mm->fd_path[fd]);
		mm->fd_path[fd] = NULL;
	}
	if (!path)
		return;
	size_t n = strlen(path) + 1;
	mm->fd_path[fd] = (char*)kmalloc(n);
	if (mm->fd_path[fd])
		memcpy(mm->fd_path[fd], path, n);
}

void AuLinuxSetCloexec(AuProcess* proc, int fd, bool on) {
	LnxMm* mm = mm_of(proc, on);
	if (mm && fd >= 0 && fd < FILE_DESC_PER_PROCESS)
		mm->cloexec[fd] = on;
}

void AuLinuxSetNonblock(AuProcess* proc, int fd, bool on) {
	LnxMm* mm = mm_of(proc, on);
	if (mm && fd >= 0 && fd < FILE_DESC_PER_PROCESS)
		mm->nonblock[fd] = on;
}

bool AuLinuxGetNonblock(AuProcess* proc, int fd) {
	LnxMm* mm = mm_of(proc, false);
	return mm && fd >= 0 && fd < FILE_DESC_PER_PROCESS && mm->nonblock[fd];
}

bool AuLinuxGetCloexec(AuProcess* proc, int fd) {
	LnxMm* mm = mm_of(proc, false);
	return mm && fd >= 0 && fd < FILE_DESC_PER_PROCESS && mm->cloexec[fd];
}

/* /proc/<pid>/maps: the i-th area, in address order */
bool AuLinuxMmArea(AuProcess* proc, int i, uint64_t* start, uint64_t* end, int* prot, int* kind) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm || i < 0 || i >= mm->n)
		return false;
	*start = mm->a[i].start;
	*end = mm->a[i].end;
	*prot = mm->a[i].prot;
	*kind = mm->a[i].kind;
	return true;
}

/* fork: the child gets the parent's areas, descriptor paths and flags (its
 * pages are copied by the caller) */
bool AuLinuxMmFork(AuProcess* parent, AuProcess* child) {
	LnxMm* pm = mm_of(parent, false);
	if (!pm)
		return true;
	LnxMm* cm = mm_of(child, true);
	if (!cm || !mm_reserve(cm, pm->n))
		return false;
	memcpy(cm->a, pm->a, sizeof(LnxArea) * pm->n);
	cm->n = pm->n;
	for (int i = 0; i < FILE_DESC_PER_PROCESS; i++) {
		cm->cloexec[i] = pm->cloexec[i];
		cm->nonblock[i] = pm->nonblock[i];
		if (pm->fd_path[i])
			AuLinuxFdPathSet(child, i, pm->fd_path[i]);
	}
	return true;
}

/* execve: the old program's areas go (its address space is replaced);
 * descriptors, their paths and flags stay */
void AuLinuxMmExecReset(AuProcess* proc, uint64_t* old_root) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm)
		return;
	AuLinuxMmDetachShared(proc, old_root);
	mm->n = 0;
}

const char* AuLinuxFdPath(AuProcess* proc, int fd) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm || fd < 0 || fd >= FILE_DESC_PER_PROCESS)
		return NULL;
	return mm->fd_path[fd];
}

static bool mm_reserve(LnxMm* mm, int extra) {
	if (mm->n + extra <= mm->cap)
		return true;
	int cap = mm->cap * 2;
	while (cap < mm->n + extra)
		cap *= 2;
	LnxArea* a = (LnxArea*)kmalloc(sizeof(LnxArea) * cap);
	if (!a)
		return false;
	memcpy(a, mm->a, sizeof(LnxArea) * mm->n);
	kfree(mm->a);
	mm->a = a;
	mm->cap = cap;
	return true;
}

/* the area holding va, -1 when none */
static int mm_find(LnxMm* mm, uint64_t va) {
	int lo = 0, hi = mm->n - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (va < mm->a[mid].start)
			hi = mid - 1;
		else if (va >= mm->a[mid].end)
			lo = mid + 1;
		else
			return mid;
	}
	return -1;
}

static bool mm_overlaps(LnxMm* mm, uint64_t start, uint64_t end) {
	for (int i = 0; i < mm->n; i++)
		if (mm->a[i].start < end && mm->a[i].end > start)
			return true;
	return false;
}

/* areas cover exactly [start, end) afterwards no more: split at the edges */
static bool mm_carve(LnxMm* mm, uint64_t start, uint64_t end) {
	if (!mm_reserve(mm, 1))
		return false;
	for (int i = 0; i < mm->n; i++) {
		LnxArea* x = &mm->a[i];
		if (x->end <= start || x->start >= end)
			continue;
		if (x->start < start && x->end > end) {
			/* the hole is inside: two pieces */
			memmove(&mm->a[i + 2], &mm->a[i + 1], sizeof(LnxArea) * (mm->n - i - 1));
			mm->a[i + 1] = *x;
			mm->a[i + 1].start = end;
			x->end = start;
			mm->n++;
			return true;
		}
		if (x->start < start) {
			x->end = start;
		} else if (x->end > end) {
			x->start = end;
		} else {
			memmove(&mm->a[i], &mm->a[i + 1], sizeof(LnxArea) * (mm->n - i - 1));
			mm->n--;
			i--;
		}
	}
	return true;
}

static bool mm_insert(LnxMm* mm, uint64_t start, uint64_t end, uint8_t prot, uint8_t kind,
					  LnxPagesObj* obj) {
	if (!mm_reserve(mm, 1))
		return false;
	int i = 0;
	while (i < mm->n && mm->a[i].start < start)
		i++;
	/* join a neighbour that continues it with the same rights */
	if (i > 0 && mm->a[i - 1].end == start && mm->a[i - 1].prot == prot && mm->a[i - 1].kind == kind &&
		mm->a[i - 1].obj == obj) {
		mm->a[i - 1].end = end;
		if (i < mm->n && mm->a[i].start == end && mm->a[i].prot == prot && mm->a[i].kind == kind &&
			mm->a[i].obj == obj) {
			mm->a[i - 1].end = mm->a[i].end;
			memmove(&mm->a[i], &mm->a[i + 1], sizeof(LnxArea) * (mm->n - i - 1));
			mm->n--;
		}
		return true;
	}
	if (i < mm->n && mm->a[i].start == end && mm->a[i].prot == prot && mm->a[i].kind == kind &&
		mm->a[i].obj == obj) {
		mm->a[i].start = start;
		return true;
	}
	memmove(&mm->a[i + 1], &mm->a[i], sizeof(LnxArea) * (mm->n - i));
	mm->a[i].start = start;
	mm->a[i].end = end;
	mm->a[i].prot = prot;
	mm->a[i].kind = kind;
	mm->a[i].obj = obj;
	mm->n++;
	return true;
}

/* ---- page table entries ---- */

static void tlb_flush_all() {
	__asm__ volatile("dsb ishst\n tlbi vmalle1is\n dsb ish\n isb" ::: "memory");
}

/* AP and UXN for a Linux protection: EL0 none / RO / RW, execute or not.
 * A ramdisk page (a file mapped where it is) is never writable: a write
 * makes the mapping's own copy first (AuLinuxMmFault) */
static void pte_set_prot(AuVPage* pg, int prot) {
	if ((prot & LNX_PROT_WRITE) && AuRamdiskContains((uint64_t)pg->bits.page << PAGE_SHIFT))
		prot &= ~LNX_PROT_WRITE;
	if (!(prot & (LNX_PROT_READ | LNX_PROT_WRITE | LNX_PROT_EXEC)))
		pg->bits.ap = 0; /* EL1 only: PROT_NONE keeps the page, EL0 cannot touch it */
	else if (prot & LNX_PROT_WRITE)
		pg->bits.ap = 1; /* EL0 + EL1 read / write */
	else
		pg->bits.ap = 3; /* EL0 + EL1 read only */
	pg->bits.uxn = (prot & LNX_PROT_EXEC) ? 0 : 1;
	pg->bits.pxn = 1;
}

static AuVPage* pte_of(uint64_t va) {
	AuVPage* pg = AuVmmngrGetPage(va, VIRT_GETPAGE_ONLY_RET, VIRT_GETPAGE_ONLY_RET);
	return (pg && pg->bits.present) ? pg : NULL;
}

/* drop the pages of [start, end); free them when they are anonymous. The
 * number dropped */
static int64_t pages_drop(uint64_t start, uint64_t end, bool free_pages) {
	int64_t n = 0;
	bool any = false;
	for (uint64_t va = start; va < end; va += PAGE_SIZE) {
		AuVPage* pg = pte_of(va);
		if (!pg)
			continue;
		uint64_t phys = (uint64_t)pg->bits.page << PAGE_SHIFT;
		pg->raw = 0;
		any = true;
		n++;
		if (free_pages && phys)
			AuPmmngrReleasePage(phys);
	}
	if (any)
		tlb_flush_all();
	return n;
}

/* the pages of area x within [s, e) leave the (current) address space */
static void area_drop(LnxArea* x, uint64_t s, uint64_t e) {
	int64_t n = pages_drop(s, e, x->kind == AREA_ANON);
	if (x->kind == AREA_SHARED && x->obj && n)
		x->obj->mapped(x->obj, -n);
}

/* is any page of [start, end) mapped (outside the areas: the image,
 * XenevaOS's own regions)? checked page by page */
static bool pages_present(uint64_t start, uint64_t end) {
	for (uint64_t va = start; va < end; va += PAGE_SIZE)
		if (pte_of(va))
			return true;
	return false;
}

/* ---- the calls ---- */

/* the highest free stretch of len bytes in [LNX_MMAP_BOTTOM, LNX_MMAP_TOP) */
static uint64_t find_gap(LnxMm* mm, size_t len) {
	uint64_t top = LNX_MMAP_TOP;
	for (int i = mm->n - 1; i >= 0; i--) {
		LnxArea* x = &mm->a[i];
		if (x->start >= top)
			continue;
		uint64_t floor = x->end > LNX_MMAP_BOTTOM ? x->end : LNX_MMAP_BOTTOM;
		if (floor < top && top - floor >= len)
			return top - len;
		top = x->start;
		if (top <= LNX_MMAP_BOTTOM)
			return 0;
	}
	if (top > LNX_MMAP_BOTTOM && top - LNX_MMAP_BOTTOM >= len)
		return top - len;
	return 0;
}

static bool populate(AuProcess* proc, uint64_t start, uint64_t end, int prot);


/* where a mapping of len bytes goes (and what it replaces): 0 on failure
 * with *err set */
static uint64_t place(LnxMm* mm, uint64_t addr, size_t len, int flags, int64_t* err) {
	uint64_t start = 0;
	bool fixed = (flags & LNX_MAP_FIXED) != 0;
	bool noreplace = (flags & LNX_MAP_FIXED_NOREPLACE) != 0;
	*err = -LNX_ENOMEM;
	if (fixed || noreplace) {
		if ((addr & PAGE_MASK) || addr + len > LNX_USER_LIMIT || addr + len < addr) {
			*err = -LNX_EINVAL;
			return 0;
		}
		if (noreplace && (mm_overlaps(mm, addr, addr + len) || pages_present(addr, addr + len))) {
			*err = -LNX_EEXIST;
			return 0;
		}
		start = addr;
		if (fixed) {
			for (int i = 0; i < mm->n; i++) {
				LnxArea* x = &mm->a[i];
				if (x->end <= start || x->start >= start + len)
					continue;
				uint64_t s0 = x->start > start ? x->start : start;
				uint64_t e0 = x->end < start + len ? x->end : start + len;
				area_drop(x, s0, e0);
			}
			if (!mm_carve(mm, start, start + len))
				return 0;
			pages_drop(start, start + len, true);
		}
		return start;
	}
	if (addr && !(addr & PAGE_MASK) && addr + len <= LNX_USER_LIMIT && addr + len > addr &&
		!mm_overlaps(mm, addr, addr + len) && !pages_present(addr, addr + len))
		return addr;
	return find_gap(mm, len);
}

static bool page_in(AuProcess* proc, uint64_t va, int prot);

int64_t AuLinuxMmapFile(AuProcess* proc, uint64_t addr, size_t len, int prot, int flags,
						uint64_t off, LnxFileReader read, LnxFilePagePhys phys_of, void* ctx) {
	LnxMm* mm = mm_of(proc, true);
	if (!mm)
		return -LNX_ENOMEM;
	if (!len || (off & PAGE_MASK))
		return -LNX_EINVAL;
	len = (len + PAGE_MASK) & ~(size_t)PAGE_MASK;
	int64_t err;
	uint64_t start = place(mm, addr, len, flags, &err);
	if (!start)
		return err;
	/* Pages the file has in memory already (the ramdisk) are mapped where
	 * they are: no copy, one page for every process that maps it (copy on
	 * write for a writable private mapping). The rest -- the partial last
	 * page among them, whose tail must read zeros -- is read into fresh
	 * pages (writable while filled, then the mapping's own rights). */
	for (uint64_t va = start; va < start + len; va += PAGE_SIZE) {
		uint64_t shared = phys_of ? phys_of(ctx, off + (va - start)) : 0;
		if (shared) {
			if (!AuMapPage(shared, va, (uint8_t)(PTE_NORMAL_MEM | PTE_AP_RW_USER)))
				return -LNX_ENOMEM;
			AuVPage* spg = pte_of(va);
			if (spg)
				pte_set_prot(spg, prot);
			continue;
		}
		if (!page_in(proc, va, LNX_PROT_READ | LNX_PROT_WRITE))
			return -LNX_ENOMEM;
		AuVPage* pg = pte_of(va);
		uint8_t* dst = (uint8_t*)P2V((uint64_t)pg->bits.page << PAGE_SHIFT);
		read(ctx, off + (va - start), dst, PAGE_SIZE);
		pte_set_prot(pg, prot);
	}
	if (prot & LNX_PROT_EXEC)
		__asm__ volatile("dsb ish\n ic ialluis\n dsb ish\n isb" ::: "memory");
	tlb_flush_all();
	if (!mm_insert(mm, start, start + len, (uint8_t)(prot & 7), AREA_ANON, NULL))
		return -LNX_ENOMEM;
	return (int64_t)start;
}

int64_t AuLinuxMmapShared(AuProcess* proc, uint64_t addr, size_t len, int prot, int flags,
						  const uint64_t* phys, size_t npages, LnxPagesObj* obj) {
	LnxMm* mm = mm_of(proc, true);
	if (!mm)
		return -LNX_ENOMEM;
	if (!len)
		return -LNX_EINVAL;
	len = (len + PAGE_MASK) & ~(size_t)PAGE_MASK;
	int64_t err;
	uint64_t start = place(mm, addr, len, flags, &err);
	if (!start)
		return err;
	/* the object's pages as they are; past its end nothing (a touch there
	 * is a fault, as Linux's SIGBUS) */
	int64_t n = 0;
	for (size_t i = 0; i < len / PAGE_SIZE && i < npages; i++) {
		uint64_t va = start + i * PAGE_SIZE;
		if (!phys[i] || !AuMapPage(phys[i], va, (uint8_t)(PTE_NORMAL_MEM | PTE_AP_RW_USER)))
			continue;
		AuVPage* pg = pte_of(va);
		if (pg)
			pte_set_prot(pg, prot);
		n++;
	}
	tlb_flush_all();
	if (obj && n)
		obj->mapped(obj, n);
	if (!mm_insert(mm, start, start + len, (uint8_t)(prot & 7), AREA_SHARED, obj))
		return -LNX_ENOMEM;
	return (int64_t)start;
}

bool AuLinuxMmSharedAt(AuProcess* proc, uint64_t va, LnxPagesObj** obj) {
	LnxMm* mm = mm_of(proc, false);
	int i = mm ? mm_find(mm, va) : -1;
	if (i < 0 || mm->a[i].kind != AREA_SHARED)
		return false;
	*obj = mm->a[i].obj;
	return true;
}

/* the shared areas' pages leave root (an address space about to be
 * destroyed): their objects keep them */
void AuLinuxMmDetachShared(AuProcess* proc, uint64_t* root) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm || !root)
		return;
	bool any = false;
	for (int i = 0; i < mm->n; i++) {
		LnxArea* x = &mm->a[i];
		if (x->kind != AREA_SHARED)
			continue;
		int64_t n = 0;
		for (uint64_t va = x->start; va < x->end; va += PAGE_SIZE) {
			uint64_t d = root[(va >> 39) & 0x1FF];
			if ((d & 3) != 3)
				continue;
			uint64_t* t = (uint64_t*)P2V(d & 0x0000FFFFFFFFF000ULL);
			d = t[(va >> 30) & 0x1FF];
			if ((d & 3) != 3)
				continue;
			t = (uint64_t*)P2V(d & 0x0000FFFFFFFFF000ULL);
			d = t[(va >> 21) & 0x1FF];
			if ((d & 3) != 3)
				continue;
			t = (uint64_t*)P2V(d & 0x0000FFFFFFFFF000ULL);
			uint64_t* pte = &t[(va >> 12) & 0x1FF];
			if ((*pte & 3) == 3) {
				*pte = 0;
				n++;
			}
		}
		if (n) {
			any = true;
			if (x->obj)
				x->obj->mapped(x->obj, -n);
		}
		x->kind = AREA_FILE; /* detached: nothing more to give back */
	}
	if (any)
		tlb_flush_all();
}

int64_t AuLinuxMmap(AuProcess* proc, uint64_t addr, size_t len, int prot, int flags) {
	LnxMm* mm = mm_of(proc, true);
	if (!mm)
		return -LNX_ENOMEM;
	if (!len)
		return -LNX_EINVAL;
	len = (len + PAGE_MASK) & ~(size_t)PAGE_MASK;
	if (len >= LNX_USER_LIMIT)
		return -LNX_ENOMEM;
	int64_t err;
	uint64_t start = place(mm, addr, len, flags, &err);
	if (!start)
		return err;
	if (!mm_insert(mm, start, start + len, (uint8_t)(prot & 7), AREA_ANON, NULL))
		return -LNX_ENOMEM;
	if ((flags & LNX_MAP_POPULATE) && (prot & 7))
		populate(proc, start, start + len, prot);
	return (int64_t)start;
}

void AuLinuxMmRecordFile(AuProcess* proc, uint64_t addr, size_t len, int prot) {
	LnxMm* mm = mm_of(proc, true);
	if (!mm || !len)
		return;
	len = (len + PAGE_MASK) & ~(size_t)PAGE_MASK;
	mm_carve(mm, addr, addr + len);
	mm_insert(mm, addr, addr + len, (uint8_t)(prot & 7), AREA_FILE, NULL);
}

int AuLinuxMunmap(AuProcess* proc, uint64_t addr, size_t len) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm || !len || (addr & PAGE_MASK))
		return 0;
	uint64_t end = addr + ((len + PAGE_MASK) & ~(size_t)PAGE_MASK);
	if (!mm_overlaps(mm, addr, end))
		return 0;
	for (int i = 0; i < mm->n; i++) {
		LnxArea* x = &mm->a[i];
		if (x->end <= addr || x->start >= end)
			continue;
		uint64_t s = x->start > addr ? x->start : addr;
		uint64_t e = x->end < end ? x->end : end;
		area_drop(x, s, e);
	}
	mm_carve(mm, addr, end);
	return 1;
}

/*
 * mremap of anonymous memory: shrink in place, grow in place when the
 * space after it is free, else (MREMAP_MAYMOVE) move: the pages themselves
 * change address, nothing is copied.
 */
int64_t AuLinuxMremap(AuProcess* proc, uint64_t old, size_t old_len, size_t new_len, int flags,
					  uint64_t new_addr) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm || (old & PAGE_MASK) || !new_len)
		return -LNX_EINVAL;
	old_len = (old_len + PAGE_MASK) & ~(size_t)PAGE_MASK;
	new_len = (new_len + PAGE_MASK) & ~(size_t)PAGE_MASK;
	int i = mm_find(mm, old);
	if (i < 0 || mm->a[i].end < old + old_len)
		return -LNX_EFAULT;
	LnxArea x = mm->a[i];
	if (x.kind != AREA_ANON)
		return -LNX_EINVAL;
	bool fixed = (flags & 2) != 0; /* MREMAP_FIXED: exactly at new_addr */
	if (fixed && (!(flags & 1) || (new_addr & PAGE_MASK) ||
				  (new_addr < old + old_len && old < new_addr + new_len)))
		return -LNX_EINVAL;
	if (!fixed && new_len <= old_len) {
		if (new_len < old_len)
			AuLinuxMunmap(proc, old + new_len, old_len - new_len);
		return (int64_t)old;
	}
	uint64_t tail = old + old_len, tail_end = old + new_len;
	if (!fixed && x.end == tail && tail_end <= LNX_USER_LIMIT && tail_end > tail &&
		!mm_overlaps(mm, tail, tail_end) && !pages_present(tail, tail_end)) {
		if (!mm_insert(mm, tail, tail_end, x.prot, AREA_ANON, NULL))
			return -LNX_ENOMEM;
		return (int64_t)old;
	}
	if (!(flags & 1)) /* MREMAP_MAYMOVE */
		return -LNX_ENOMEM;
	/* the new place (MREMAP_FIXED replaces what was there, as MAP_FIXED) */
	int64_t na = AuLinuxMmap(proc, fixed ? new_addr : 0, new_len, x.prot,
							 LNX_MAP_ANON | 0x02 | (fixed ? LNX_MAP_FIXED : 0));
	if (na < 0)
		return na;
	size_t move = old_len < new_len ? old_len : new_len;
	for (uint64_t va = old; va < old + old_len; va += PAGE_SIZE) {
		if (va >= old + move) {
			/* shrinking while moving: the rest goes */
			AuLinuxMunmap(proc, va, old + old_len - va);
			break;
		}
		AuVPage* pg = pte_of(va);
		if (!pg)
			continue;
		uint64_t phys = (uint64_t)pg->bits.page << PAGE_SHIFT;
		pg->raw = 0;
		uint64_t to = (uint64_t)na + (va - old);
		if (AuMapPage(phys, to, (uint8_t)(PTE_NORMAL_MEM | PTE_AP_RW_USER))) {
			AuVPage* np = pte_of(to);
			if (np)
				pte_set_prot(np, x.prot);
		} else {
			AuPmmngrReleasePage(phys);
		}
	}
	tlb_flush_all();
	mm_carve(mm, old, old + old_len);
	return na;
}

int64_t AuLinuxMprotect(AuProcess* proc, uint64_t addr, size_t len, int prot) {
	if (addr & PAGE_MASK)
		return -LNX_EINVAL;
	uint64_t end = addr + ((len + PAGE_MASK) & ~(size_t)PAGE_MASK);
	if (end <= addr)
		return 0;
	LnxMm* mm = mm_of(proc, false);
	/* the areas: the overlapping pieces take the new rights (split at the
	 * edges); collected first, the array changes while they are redone */
	if (mm && mm_overlaps(mm, addr, end)) {
		int n = 0;
		LnxArea* piece = (LnxArea*)kmalloc(sizeof(LnxArea) * (mm->n + 1));
		if (!piece)
			return -LNX_ENOMEM;
		for (int i = 0; i < mm->n; i++) {
			LnxArea* x = &mm->a[i];
			if (x->end <= addr || x->start >= end)
				continue;
			piece[n].start = x->start > addr ? x->start : addr;
			piece[n].end = x->end < end ? x->end : end;
			piece[n].kind = x->kind;
			piece[n].obj = x->obj;
			n++;
		}
		bool ok = true;
		for (int k = 0; k < n && ok; k++)
			ok = mm_carve(mm, piece[k].start, piece[k].end) &&
				 mm_insert(mm, piece[k].start, piece[k].end, (uint8_t)(prot & 7), piece[k].kind,
						   piece[k].obj);
		kfree(piece);
		if (!ok)
			return -LNX_ENOMEM;
	}
	/* the pages already there (inside areas or not: the ELF image too) */
	bool any = false;
	for (uint64_t va = addr; va < end; va += PAGE_SIZE) {
		AuVPage* pg = pte_of(va);
		if (!pg)
			continue;
		pte_set_prot(pg, prot);
		any = true;
	}
	if (any)
		tlb_flush_all();
	return 0;
}

int64_t AuLinuxMadvise(AuProcess* proc, uint64_t addr, size_t len, int advice) {
	if (advice != LNX_MADV_DONTNEED && advice != LNX_MADV_FREE)
		return 0;
	LnxMm* mm = mm_of(proc, false);
	if (!mm || (addr & PAGE_MASK))
		return 0;
	uint64_t end = addr + ((len + PAGE_MASK) & ~(size_t)PAGE_MASK);
	for (int i = 0; i < mm->n; i++) {
		LnxArea* x = &mm->a[i];
		if (x->end <= addr || x->start >= end || x->kind != AREA_ANON)
			continue;
		uint64_t s = x->start > addr ? x->start : addr;
		uint64_t e = x->end < end ? x->end : end;
		pages_drop(s, e, true); /* the next touch reads zeros */
	}
	return 0;
}

/* one zeroed page at va with the area's rights */
static bool page_in(AuProcess* proc, uint64_t va, int prot) {
	uint64_t phys = AuPmmngrAllocPageForOwner(AURORA_PAGE_NORMAL, proc->proc_id);
	if (!phys || phys == PMM_INVALID_PHYS)
		return false;
	memset((void*)P2V(phys), 0, PAGE_SIZE);
	if (!AuMapPage(phys, va, (uint8_t)(PTE_NORMAL_MEM | PTE_AP_RW_USER))) {
		AuPmmngrReleasePage(phys);
		return false;
	}
	AuVPage* pg = pte_of(va);
	if (pg)
		pte_set_prot(pg, prot);
	__asm__ volatile("dsb ish\n isb" ::: "memory");
	return true;
}

static bool populate(AuProcess* proc, uint64_t start, uint64_t end, int prot) {
	for (uint64_t va = start; va < end; va += PAGE_SIZE)
		if (!pte_of(va) && !page_in(proc, va, prot))
			return false;
	return true;
}

/* the pages of [addr, addr + len) that a guest area promises but that
 * were never touched get their pages now (a read into fresh memory: the
 * file code checks the destination is mapped) */
void AuLinuxMmTouch(AuProcess* proc, uint64_t addr, size_t len) {
	LnxMm* mm = mm_of(proc, false);
	if (!mm || !len)
		return;
	for (uint64_t va = addr & ~(uint64_t)PAGE_MASK; va < addr + len; va += PAGE_SIZE) {
		if (pte_of(va))
			continue;
		int i = mm_find(mm, va);
		if (i < 0 || mm->a[i].kind != AREA_ANON || !(mm->a[i].prot & LNX_PROT_WRITE))
			continue;
		page_in(proc, va, mm->a[i].prot);
	}
}

bool AuLinuxMmFault(uint64_t far, bool write, bool exec) {
	if (far >= LNX_USER_LIMIT)
		return false;
	AA64Thread* thr = AuGetCurrentThread();
	if (!thr)
		return false;
	AuProcess* proc = (AuProcess*)thr->procSlot;
	if (!proc)
		proc = AuProcessFindThread(thr);
	if (!proc)
		proc = AuProcessFindSubThread(thr);
	if (!proc || !(proc->type_flags & PROCESS_TYPE_LINUX))
		return false;
	LnxMm* mm = mm_of(proc, false);
	if (!mm)
		return false;
	int i = mm_find(mm, far);
	if (i < 0 || mm->a[i].kind != AREA_ANON)
		return false;
	int prot = mm->a[i].prot;
	if (!(prot & (LNX_PROT_READ | LNX_PROT_WRITE | LNX_PROT_EXEC)))
		return false;
	if ((write && !(prot & LNX_PROT_WRITE)) || (exec && !(prot & LNX_PROT_EXEC)))
		return false;
	uint64_t va = far & ~(uint64_t)PAGE_MASK;
	AuVPage* pg = pte_of(va);
	if (pg && write && (prot & LNX_PROT_WRITE) && AuRamdiskContains((uint64_t)pg->bits.page << PAGE_SHIFT)) {
		/* copy on write: a file page shared from the ramdisk becomes
		 * this mapping's own */
		uint64_t src = (uint64_t)pg->bits.page << PAGE_SHIFT;
		uint64_t np = AuPmmngrAllocPageForOwner(AURORA_PAGE_NORMAL, proc->proc_id);
		if (!np || np == PMM_INVALID_PHYS)
			return false;
		memcpy((void*)P2V(np), (void*)P2V(src), PAGE_SIZE);
		pg->bits.page = np >> PAGE_SHIFT;
		pte_set_prot(pg, prot);
		tlb_flush_all();
		return true;
	}
	if (pg) {
		/* present already: another thread faulted the same page in while
		 * this fault waited for the lock (its walk saw no page). The
		 * access runs again when the page allows it; else it is a real
		 * permission fault */
		bool ok = exec ? pg->bits.uxn == 0 : write ? pg->bits.ap == 1 : (pg->bits.ap == 1 || pg->bits.ap == 3);
		if (ok)
			__asm__ volatile("dsb ish\n isb" ::: "memory");
		return ok;
	}
	return page_in(proc, va, prot);
}
