/**
* @file x86_64_vmmngr.c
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

/*
 * The x86_64 virtual memory manager: the interface of Mm/vmmngr.h with the
 * semantics of the AArch64 one (Mm/vmmngr.c), on 4 level x86_64 tables.
 *
 * AArch64 splits user (TTBR0) and kernel (TTBR1) roots; x86_64 has one root
 * per address space (CR3). The kernel half, PML4 entries 256..511, is
 * shared: the boot root is the kernel master root, all 256 of its upper
 * PDPTs exist from AuVmmngrInitialize on, and AuCreateVirtualAddressSpace
 * copies those entries, so a kernel mapping made in any address space is
 * seen by all of them. The lower half of a root belongs to its process.
 *
 * Attributes: the shared code passes the one byte encoding of vmmngr.h
 * (PTE_AP_RW_USER, PTE_NORMAL_MEM, PTE_NORMAL_NON_CACHEABLE,
 * PTE_DEVICE_MEM); x86_64 turns it into U/S, PAT (write combining = PWT
 * with the PAT set up in x86_64_cpu.c) and PCD|PWT (uncached).
 */

#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Sync/spinlock.h>
#include <Drivers/uart.h>
#include <aucon.h>
#include <string.h>
#include <_null.h>

#define VMM_PHYS_MASK X64_PTE_ADDR_MASK
#define VMM_BLOCK_2M  (2ULL << 20)

/* the kernel master root (physical) and the boot root, the same table */
uint64_t* _RootPaging;
uint64_t* _RootPagingKe;
uint64_t* _MMIOBase;

static bool _x64_has_pcid;

extern void X64TlbCatchUp(void);
extern void X64TlbFlushRoot(uint64_t root);

static inline size_t pml4_index(uint64_t v) {
	return (v >> 39) & 0x1FF;
}
static inline size_t pdpt_index(uint64_t v) {
	return (v >> 30) & 0x1FF;
}
static inline size_t pd_index(uint64_t v) {
	return (v >> 21) & 0x1FF;
}
static inline size_t pt_index(uint64_t v) {
	return (v >> 12) & 0x1FF;
}

static inline bool isKernelVA(uint64_t va) {
	return va >= 0xFFFF800000000000ULL;
}

static inline uint64_t cr3Phys(void) {
	return x64_read_cr3() & VMM_PHYS_MASK;
}

/* the root a mapping of va goes into: kernel addresses always through the
 * master root (its upper tables are shared), user addresses through the
 * active address space */
static uint64_t* vmmRootFor(uint64_t va) {
	uint64_t phys = isKernelVA(va) ? (uint64_t)_RootPagingKe : cr3Phys();
	return (uint64_t*)P2V(phys);
}

/* the leaf bits for an attribute byte */
static uint64_t vmmLeafFlags(uint64_t va, uint8_t attrib) {
	uint64_t f = X64_PTE_PRESENT | X64_PTE_WRITABLE;
	if (attrib & PTE_AP_RW_USER)
		f |= X64_PTE_USER;
	switch (attrib & PTE_ATTR_MASK) {
	case PTE_DEVICE_MEM:
		f |= X64_PTE_CACHE_DISABLE | X64_PTE_WRITE_THROUGH; /* PAT 3: UC */
		break;
	case PTE_NORMAL_NON_CACHEABLE:
		f |= X64_PTE_WRITE_THROUGH; /* PAT 1: WC */
		break;
	default:
		break; /* PAT 0: WB */
	}
	if (isKernelVA(va))
		f |= X64_PTE_GLOBAL;
	return f;
}

/* the bits of a table entry: user half tables are user accessible, the
 * leaf decides */
static inline uint64_t vmmTableFlags(uint64_t va) {
	uint64_t f = X64_PTE_PRESENT | X64_PTE_WRITABLE;
	if (!isKernelVA(va))
		f |= X64_PTE_USER;
	return f;
}

static bool vmmNewTable(uint64_t* slot, uint64_t va) {
	uint64_t page = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (page == PMM_INVALID_PHYS)
		return false;
	memset((void*)P2V(page), 0, PAGE_SIZE);
	*slot = (page & VMM_PHYS_MASK) | vmmTableFlags(va);
	return true;
}

/* the next level table behind a present, non huge entry; NULL otherwise */
static inline uint64_t* vmmNext(uint64_t e) {
	if (!(e & X64_PTE_PRESENT) || (e & X64_PTE_HUGE))
		return NULL;
	return (uint64_t*)P2V(e & VMM_PHYS_MASK);
}

/* lookup only, never allocates; NULL on a hole or a huge mapping */
static uint64_t* vmm_get_leaf(uint64_t* root, uint64_t va) {
	if (!root)
		return NULL;
	uint64_t* pdpt = vmmNext(root[pml4_index(va)]);
	if (!pdpt)
		return NULL;
	uint64_t* pd = vmmNext(pdpt[pdpt_index(va)]);
	if (!pd)
		return NULL;
	uint64_t* pt = vmmNext(pd[pd_index(va)]);
	if (!pt)
		return NULL;
	return &pt[pt_index(va)];
}

/* the leaf slot for va in root, creating missing tables; NULL on a huge
 * mapping in the way or no memory */
static uint64_t* vmm_leaf_create(uint64_t* root, uint64_t va) {
	uint64_t* t = root;
	const size_t idx[3] = {pml4_index(va), pdpt_index(va), pd_index(va)};
	for (int level = 0; level < 3; level++) {
		uint64_t* slot = &t[idx[level]];
		if (!(*slot & X64_PTE_PRESENT)) {
			if (!vmmNewTable(slot, va))
				return NULL;
		} else if (*slot & X64_PTE_HUGE) {
			return NULL;
		} else if (!isKernelVA(va) && !(*slot & X64_PTE_USER)) {
			/* a table the firmware or a kernel mapping made: open it up,
			 * the leaves decide user access */
			*slot |= X64_PTE_USER | X64_PTE_WRITABLE;
		}
		t = (uint64_t*)P2V(*slot & VMM_PHYS_MASK);
	}
	return &t[pt_index(va)];
}

/* the page directory slot for va, creating the upper tables when create */
static uint64_t* vmm_pd_slot(uint64_t* root, uint64_t va, bool create) {
	uint64_t* t = root;
	const size_t idx[2] = {pml4_index(va), pdpt_index(va)};
	for (int level = 0; level < 2; level++) {
		uint64_t* slot = &t[idx[level]];
		if (!(*slot & X64_PTE_PRESENT)) {
			if (!create || !vmmNewTable(slot, va))
				return NULL;
		} else if (*slot & X64_PTE_HUGE) {
			return NULL;
		}
		t = (uint64_t*)P2V(*slot & VMM_PHYS_MASK);
	}
	return &t[pd_index(va)];
}

bool AuIsVirtualAddressSpaceActive(uint64_t* root) {
	return root && cr3Phys() == V2P((uint64_t)root);
}

/**
 * @brief AuVmmAsidInitialize -- x86_64: report PCID support. Address
 * spaces are not PCID tagged yet: a switch reloads CR3 and flushes the
 * non global (user) entries, kernel entries are global and survive.
 */
void AuVmmAsidInitialize(void) {
	uint32_t ecx = 0;
	x64_cpuid(1, 0, NULL, NULL, &ecx, NULL);
	_x64_has_pcid = (ecx & (1u << 17)) != 0;
	UARTDebugOut("[vmm]: PCID %s (not used), global kernel pages \r\n",
				 _x64_has_pcid ? "available" : "not available");
}

/**
 * @brief AuVmmActivate -- load an address space on the calling core
 * @param pml -- virtual address of the root table
 */
void AuVmmActivate(uint64_t pml) {
	uint64_t root = V2P(pml) & VMM_PHYS_MASK;
	X64TlbCatchUp();
	/* published before the CR3 load (serializing): a shootdown that misses
	 * this core finds it already walking the updated tables */
	X64PerCPU* p = AuGetPerCPU();
	if (p)
		p->active_root = root;
	if (cr3Phys() != root)
		x64_write_cr3(root);
}

/**
 * @brief AuVmmngrInitialize -- take over the boot root as the kernel master
 * root, give it every upper half PDPT and switch to the direct map
 */
void AuVmmngrInitialize() {
	AuTextOut("[aurora]: initializing virtual memory manager \r\n");
	uint64_t root_phys = cr3Phys();
	/* XNLDR installed the direct map at PHYSICAL_MEM_BASE */
	uint64_t* root = (uint64_t*)(PHYSICAL_MEM_BASE + root_phys);
	/* the kernel heap's slot belongs to the kernel alone */
	root[pml4_index(KERNEL_BASE_ADDRESS)] = 0;
	_RootPaging = (uint64_t*)root_phys;
	_RootPagingKe = (uint64_t*)root_phys;

	AuPmmngrMoveHigher();

	/* every upper half PML4 entry exists from now on: address spaces copy
	 * them once and still see kernel mappings made later */
	for (int i = 256; i < 512; i++) {
		if (root[i] & X64_PTE_PRESENT)
			continue;
		uint64_t page = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
		if (page == PMM_INVALID_PHYS) {
			AuTextOut("[vmm]: out of memory for the kernel tables \r\n");
			for (;;)
				;
		}
		memset((void*)P2V(page), 0, PAGE_SIZE);
		root[i] = (page & VMM_PHYS_MASK) | X64_PTE_PRESENT | X64_PTE_WRITABLE;
	}
	x64_flush_tlb_local_all();
	UARTDebugOut("[vmm]: direct map online\r\n");
	_MMIOBase = (uint64_t*)MMIO_BASE;
}

/**
 * @brief AuMapPage -- maps a virtual page to a physical frame
 * @return true on success, false if no memory or the page is mapped
 */
bool AuMapPage(uint64_t phys_addr, uint64_t virt_addr, uint8_t attrib) {
	uint64_t* leaf = vmm_leaf_create(vmmRootFor(virt_addr), virt_addr);
	if (!leaf) {
		UARTDebugOut("[vmm]: no table for va=%x\r\n", virt_addr);
		return false;
	}
	if (*leaf & X64_PTE_PRESENT) {
		UARTDebugOut("[aurora]: vmmngr page already present : virt=%x phys=%x \r\n", virt_addr,
					 (*leaf & VMM_PHYS_MASK));
		return false;
	}
	*leaf = (phys_addr & VMM_PHYS_MASK) | vmmLeafFlags(virt_addr, attrib);
	x64_invlpg(virt_addr & ~0xFFFULL);
	return true;
}

/**
 * @brief AuMapPageEx -- maps a virtual page in the given root
 */
bool AuMapPageEx(uint64_t* pml4i, uint64_t phys_addr, uint64_t virt_addr, uint8_t attrib) {
	uint64_t* leaf = vmm_leaf_create(pml4i, virt_addr);
	if (!leaf)
		return false;
	if (*leaf & X64_PTE_PRESENT) {
		UARTDebugOut("[aurora]: vmmngr page already present : virt=%x phys=%x \r\n", virt_addr,
					 (*leaf & VMM_PHYS_MASK));
		return false;
	}
	*leaf = (phys_addr & VMM_PHYS_MASK) | vmmLeafFlags(virt_addr, attrib);
	return true;
}

/**
 * @brief AuVmmngrGetPage -- the page table entry of a virtual address
 * @param _flags -- attributes of a page created with VIRT_GETPAGE_CREATE
 * @param mode -- VIRT_GETPAGE_ONLY_RET: lookup only; VIRT_GETPAGE_CREATE:
 * back a missing page with a zeroed frame
 */
AuVPage* AuVmmngrGetPage(uint64_t virt_addr, uint8_t _flags, uint8_t mode) {
	uint64_t* root = vmmRootFor(virt_addr);
	if (mode & VIRT_GETPAGE_ONLY_RET) {
		uint64_t* leaf = vmm_get_leaf(root, virt_addr);
		return leaf && (*leaf & X64_PTE_PRESENT) ? (AuVPage*)leaf : NULL;
	}
	uint64_t* leaf = vmm_leaf_create(root, virt_addr);
	if (!leaf)
		return NULL;
	if (*leaf & X64_PTE_PRESENT)
		return (AuVPage*)leaf;
	if (!(mode & VIRT_GETPAGE_CREATE))
		return NULL;
	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return NULL;
	memset((void*)P2V(phys), 0, PAGE_SIZE);
	*leaf = (phys & VMM_PHYS_MASK) | vmmLeafFlags(virt_addr, _flags);
	/* the entry was not present: x86 TLBs never cache a non-present
	 * translation, so there is nothing to flush */
	return (AuVPage*)leaf;
}

/**
 * @brief AuMapMMIO -- map device memory (uncached) into the MMIO window
 * @return the virtual address of the first page
 */
void* AuMapMMIO(uint64_t phys_addr, size_t page_count) {
	/* the page base, like the AArch64 version: callers add their offset */
	uint64_t out = (uint64_t)_MMIOBase;
	for (size_t i = 0; i < page_count; i++)
		AuMapPage(phys_addr + i * 4096, out + i * 4096, PTE_DEVICE_MEM);
	_MMIOBase = (uint64_t*)(out + page_count * 4096);
	return (void*)out;
}

/**
 * @brief AuGetFreePage -- first unmapped page at or above the start
 * @param user -- look in the user half (USER_BASE_ADDRESS), else the
 * kernel half (KERNEL_BASE_ADDRESS)
 * @param ptr -- start here instead
 */
uint64_t* AuGetFreePage(bool user, void* ptr) {
	uint64_t start;
	if (ptr)
		start = (uint64_t)ptr;
	else
		start = user ? USER_BASE_ADDRESS : KERNEL_BASE_ADDRESS;
	uint64_t* pml4 = vmmRootFor(start);
	for (;;) {
		uint64_t* pdpt = vmmNext(pml4[pml4_index(start)]);
		if (!pdpt)
			return (uint64_t*)start;
		uint64_t* pd = vmmNext(pdpt[pdpt_index(start)]);
		if (!pd)
			return (uint64_t*)start;
		uint64_t* pt = vmmNext(pd[pd_index(start)]);
		if (!pt)
			return (uint64_t*)start;
		if (!(pt[pt_index(start)] & X64_PTE_PRESENT))
			return (uint64_t*)start;
		start += 4096;
	}
}

/*
 * AuVmmMapUserRO -- map pages of kernel memory read only, never
 * executable, into the current user address space (Mm/weight_store.c)
 * @return 0, or -1 (nothing undone: the caller unmaps the range)
 */
#define VMM_USER_RO (X64_PTE_PRESENT | X64_PTE_USER | X64_PTE_NO_EXECUTE)

int AuVmmMapUserRO(uint64_t va, uint64_t phys, size_t pages) {
	if ((va | phys) & 0xFFF || va >> 47)
		return -1;
	uint64_t* root = vmmRootFor(va);
	int rc = 0;
	for (size_t i = 0; i < pages && !rc; i++, va += PAGE_SIZE, phys += PAGE_SIZE) {
		uint64_t* pd = vmm_pd_slot(root, va, true);
		if (pd && (*pd & X64_PTE_PRESENT) && (*pd & X64_PTE_HUGE)) {
			if ((*pd & VMM_PHYS_MASK & ~(VMM_BLOCK_2M - 1)) + (va & (VMM_BLOCK_2M - 1)) != phys)
				rc = -1;
			continue;
		}
		uint64_t* leaf = vmm_leaf_create(root, va);
		if (!leaf) {
			rc = -1;
			break;
		}
		if (*leaf & X64_PTE_PRESENT) {
			if ((*leaf & VMM_PHYS_MASK) != phys)
				rc = -1;
		} else {
			*leaf = phys | VMM_USER_RO;
		}
	}
	return rc;
}

/*
 * AuVmmMapUserBlock -- one 2 MiB read only page at va for phys
 * @return 0 mapped (or already the same), 1 the slot holds a page table,
 * -1 no memory or bad arguments
 */
int AuVmmMapUserBlock(uint64_t va, uint64_t phys) {
	if ((va | phys) & (VMM_BLOCK_2M - 1) || va >> 47)
		return -1;
	uint64_t* pd = vmm_pd_slot(vmmRootFor(va), va, true);
	if (!pd)
		return -1;
	if (*pd & X64_PTE_PRESENT)
		return ((*pd & X64_PTE_HUGE) && (*pd & VMM_PHYS_MASK) == phys) ? 0 : 1;
	*pd = phys | VMM_USER_RO | X64_PTE_HUGE;
	return 0;
}

/*
 * AuVmmUnmapRange -- clear the leaves of [va, va + pages) in root, free
 * nothing; the caller flushes the TLB once for the batch
 */
int AuVmmUnmapRange(uint64_t* root, uint64_t va, size_t pages) {
	uint64_t start = va, end = va + (uint64_t)pages * PAGE_SIZE;
	int rc = 0;
	while (va < end) {
		uint64_t* pd = vmm_pd_slot(root, va, false);
		if (pd && (*pd & X64_PTE_PRESENT) && (*pd & X64_PTE_HUGE)) {
			uint64_t base = va & ~(VMM_BLOCK_2M - 1);
			if (base < start || base + VMM_BLOCK_2M > end)
				rc |= VMM_UNMAP_PARTIAL_BLOCK;
			*pd = 0;
			rc |= VMM_UNMAP_DONE;
			va = base + VMM_BLOCK_2M;
			continue;
		}
		uint64_t* leaf = vmm_get_leaf(root, va);
		if (leaf && (*leaf & X64_PTE_PRESENT)) {
			*leaf = 0;
			rc |= VMM_UNMAP_DONE;
		}
		va += PAGE_SIZE;
	}
	return rc;
}

void AuVmmTlbFlushUser(uint64_t* root) {
	if (!root) {
		tlb_flush_vmalle1is();
		return;
	}
	X64TlbFlushRoot(V2P((uint64_t)root) & VMM_PHYS_MASK);
}

void AuVmmTlbFlushAll(void) {
	tlb_flush_vmalle1is();
}

void AuFreePages(uint64_t virt_addr, bool free_physical, size_t s) {
	AuFreePagesEx(vmmRootFor(virt_addr), virt_addr, free_physical, s);
}

void AuFreePagesEx(uint64_t* root, uint64_t virt_addr, bool free_physical, size_t size) {
	size_t num_pages = size / PAGE_SIZE + (size % PAGE_SIZE != 0);
	for (size_t i = 0; i < num_pages; ++i, virt_addr += PAGE_SIZE) {
		uint64_t* leaf = vmm_get_leaf(root, virt_addr);
		if (!leaf || !(*leaf & X64_PTE_PRESENT))
			continue;
		uint64_t phys = *leaf & VMM_PHYS_MASK;
		*leaf = 0;
		tlb_flush(virt_addr);
		if (free_physical && phys)
			AuPmmngrReleasePage(phys);
	}
}

/* the root is detached and the TLB flushed: no walker reaches these */
static void vmm_destroy_table(uint64_t phys, unsigned level) {
	uint64_t* table = (uint64_t*)P2V(phys);
	for (size_t i = 0; i < 512; ++i) {
		uint64_t desc = table[i];
		if (!(desc & X64_PTE_PRESENT))
			continue;
		if (level < 3 && (desc & X64_PTE_HUGE))
			continue; /* huge pages are borrowed (weight store), never freed */
		uint64_t child = desc & VMM_PHYS_MASK;
		if (level < 3)
			vmm_destroy_table(child, level + 1);
		else if (!(desc & X64_PTE_CACHE_DISABLE) && AuPmmngrGetBackingBlock(child) == -1)
			AuPmmngrReleasePage(child);
	}
	AuPmmngrReleasePage(phys);
}

bool AuDestroyVirtualAddressSpace(uint64_t* root) {
	if (!root || AuIsVirtualAddressSpaceActive(root))
		return false;
	/* entries 256..511 are the shared kernel half: only the lower half,
	 * its tables and the root belong to the process */
	uint64_t private_entries[256];
	memcpy(private_entries, root, sizeof(private_entries));
	memset(root, 0, sizeof(private_entries));
	tlb_flush_vmalle1is();
	for (size_t i = 0; i < 256; ++i) {
		uint64_t desc = private_entries[i];
		if ((desc & X64_PTE_PRESENT) && !(desc & X64_PTE_HUGE))
			vmm_destroy_table(desc & VMM_PHYS_MASK, 1);
	}
	AuPmmngrReleasePage(V2P((uint64_t)root));
	return true;
}

/**
 * @brief AuUpdatePageFlags -- replace the attributes of a mapped page
 * @param flags -- the attribute byte encoding of AuMapPage
 */
void AuUpdatePageFlags(uint64_t virt_addr, uint64_t flags) {
	uint64_t* leaf = vmm_get_leaf(vmmRootFor(virt_addr), virt_addr);
	if (!leaf || !(*leaf & X64_PTE_PRESENT))
		return;
	*leaf = (*leaf & VMM_PHYS_MASK) | vmmLeafFlags(virt_addr, (uint8_t)flags);
	tlb_flush(virt_addr);
}

static void* vmmTranslate(uint64_t* root, uint64_t va) {
	uint64_t e = root[pml4_index(va)];
	if (!(e & X64_PTE_PRESENT))
		return NULL;
	uint64_t* pdpt = (uint64_t*)P2V(e & VMM_PHYS_MASK);
	e = pdpt[pdpt_index(va)];
	if (!(e & X64_PTE_PRESENT))
		return NULL;
	if (e & X64_PTE_HUGE)
		return (void*)((e & VMM_PHYS_MASK & ~((1ULL << 30) - 1)) + (va & ((1ULL << 30) - 1)));
	uint64_t* pd = (uint64_t*)P2V(e & VMM_PHYS_MASK);
	e = pd[pd_index(va)];
	if (!(e & X64_PTE_PRESENT))
		return NULL;
	if (e & X64_PTE_HUGE)
		return (void*)((e & VMM_PHYS_MASK & ~(VMM_BLOCK_2M - 1)) + (va & (VMM_BLOCK_2M - 1)));
	uint64_t* pt = (uint64_t*)P2V(e & VMM_PHYS_MASK);
	e = pt[pt_index(va)];
	if (!(e & X64_PTE_PRESENT))
		return NULL;
	return (void*)(e & VMM_PHYS_MASK);
}

/**
 * @brief AuGetPhysicalAddress -- the physical page of a virtual address
 * (page aligned, like the AArch64 version)
 */
void* AuGetPhysicalAddress(uint64_t virt_addr) {
	return vmmTranslate(vmmRootFor(virt_addr), virt_addr);
}

void* AuGetPhysicalAddressEx(uint64_t* pml4_, uint64_t virt_addr) {
	return vmmTranslate(pml4_, virt_addr);
}

/**
 * @brief AuCreateVirtualAddressSpace -- a new address space: empty lower
 * half, the shared kernel half
 * @return its root (direct mapped)
 */
uint64_t* AuCreateVirtualAddressSpace() {
	uint64_t* root_pml = (uint64_t*)P2V((uint64_t)_RootPagingKe);
	uint64_t page = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (page == PMM_INVALID_PHYS)
		return NULL;
	uint64_t* new_pml = (uint64_t*)P2V(page);
	memset(new_pml, 0, PAGE_SIZE);
	for (int i = 256; i < 512; i++)
		new_pml[i] = root_pml[i];
	return new_pml;
}

uint64_t* AuGetRootPageTable() {
	return (uint64_t*)P2V((uint64_t)_RootPaging);
}

/**
 * @brief AuVmmngrBootFree -- drop the loader's identity map (the lower
 * half of the boot root)
 */
void AuVmmngrBootFree() {
	uint64_t* root = (uint64_t*)P2V((uint64_t)_RootPaging);
	for (int i = 0; i < 256; i++)
		root[i] = 0;
	if (cr3Phys() == (uint64_t)_RootPaging)
		x64_write_cr3((uint64_t)_RootPaging);
	tlb_flush_vmalle1is();
}

/**
 * @brief AuVmmngrUserWalk -- is va mapped user accessible (writable)?
 * @param span -- bytes from va to the end of the mapping that covers it
 */
bool AuVmmngrUserWalk(uint64_t va, bool write, uint64_t* span) {
	if (va >> 47)
		return false;
	uint64_t* tbl = (uint64_t*)P2V(cr3Phys());
	for (int level = 0; level <= 3; level++) {
		unsigned shift = 39 - 9 * level;
		uint64_t pte = tbl[(va >> shift) & 0x1FF];
		if (!(pte & X64_PTE_PRESENT) || !(pte & X64_PTE_USER))
			return false;
		if (write && !(pte & X64_PTE_WRITABLE))
			return false;
		bool leaf = (level == 3) || (level > 0 && (pte & X64_PTE_HUGE));
		if (!leaf) {
			tbl = (uint64_t*)P2V(pte & VMM_PHYS_MASK);
			continue;
		}
		uint64_t size = 1ULL << shift;
		*span = size - (va & (size - 1));
		return true;
	}
	return false;
}
