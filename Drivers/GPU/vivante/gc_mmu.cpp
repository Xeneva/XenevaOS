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
 * The 2D core's MMU (MMUv2, non-secure mode), 4 KiB pages.
 *
 *   master TLB  one page, 1024 entries of 4 MiB: slave table address | PRESENT
 *   slave TLB   one page per 4 MiB, 1024 entries:
 *               physical[31:12] | physical[39:32] << 4 | WRITEABLE | PRESENT
 *               (EXCEPTION for a page that is not mapped)
 *
 * The tables live in ordinary RAM below 2 GiB and are written through the
 * kernel's cached direct map, each change cleaned to memory for the GPU to
 * read. Slave tables are created as addresses are first mapped and kept.
 *
 * The MMU is turned on the way the core expects it: with the MMU still
 * off, a command stream loads the master table address and the safe
 * address (where faulting accesses go instead), then CONTROL.ENABLE. Once
 * on it stays on until the next reset. Every later command stream starts
 * with a TLB flush, so the core never uses an entry the driver changed.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include "vivante.h"

AURORA_PRIVATE uint64_t mtlb_phys;
AURORA_PRIVATE volatile uint32_t* mtlb;
AURORA_PRIVATE uint64_t safe_phys;

AURORA_PRIVATE uint64_t dcache_line() {
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return 4ULL << ((ctr >> 16) & 0xF);
}

/* write what the CPU changed back to memory, where the GPU reads */
AURORA_PRIVATE void clean(const volatile void* p, uint64_t len) {
	uint64_t line = dcache_line();
	uint64_t a = (uint64_t)p & ~(line - 1);
	uint64_t end = (uint64_t)p + len;
	for (; a < end; a += line)
		__asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

AURORA_PRIVATE uint64_t table_page() {
	uint64_t p = AuPmmngrAllocPages(1, 1, GC_DMA_LIMIT, AURORA_PAGE_KERNEL);
	if (p == PMM_INVALID_PHYS)
		return 0;
	return p;
}

AURORA_PUBLIC bool gc_mmu_init() {
	mtlb_phys = table_page();
	safe_phys = table_page();
	if (!mtlb_phys || !safe_phys) {
		UARTDebugOut("[vivante]: no memory below 2 GiB for the MMU tables \r\n");
		return false;
	}
	mtlb = (volatile uint32_t*)P2V(mtlb_phys);
	for (int i = 0; i < 1024; i++)
		mtlb[i] = GC_PTE_EXCEPTION;
	clean(mtlb, PAGE_SIZE);
	/* faulting reads see a recognisable pattern */
	volatile uint32_t* safe = (volatile uint32_t*)P2V(safe_phys);
	for (int i = 0; i < 1024; i++)
		safe[i] = 0xDEAD55AAu;
	clean(safe, PAGE_SIZE);
	return true;
}

/* the slave table for gva, created when 'create' and missing */
AURORA_PRIVATE volatile uint32_t* stlb_for(uint32_t gva, bool create) {
	uint32_t m = gva >> 22;
	uint32_t e = mtlb[m];
	if (e & GC_PTE_PRESENT)
		return (volatile uint32_t*)P2V(e & 0xFFFFF000u);
	if (!create)
		return 0;
	uint64_t p = table_page();
	if (!p)
		return 0;
	volatile uint32_t* stlb = (volatile uint32_t*)P2V(p);
	for (int i = 0; i < 1024; i++)
		stlb[i] = GC_PTE_EXCEPTION;
	clean(stlb, PAGE_SIZE);
	mtlb[m] = (uint32_t)p | GC_PTE_PRESENT;
	clean(&mtlb[m], 4);
	return stlb;
}

AURORA_PUBLIC bool gc_mmu_set(uint32_t gva, uint64_t phys, bool writable) {
	if (phys >> 40)
		return false;
	volatile uint32_t* stlb = stlb_for(gva, phys != 0);
	if (!stlb)
		return phys == 0;
	uint32_t e = GC_PTE_EXCEPTION;
	if (phys) {
		e = (uint32_t)(phys & 0xFFFFF000u) | (uint32_t)(((phys >> 32) & 0xFF) << 4) |
			GC_PTE_PRESENT;
		if (writable)
			e |= GC_PTE_WRITEABLE;
	}
	uint32_t s = (gva >> 12) & 1023;
	if (stlb[s] != e) {
		stlb[s] = e;
		clean(&stlb[s], 4);
	}
	return true;
}

AURORA_PUBLIC uint64_t gc_mmu_get(uint32_t gva) {
	volatile uint32_t* stlb = stlb_for(gva, false);
	if (!stlb)
		return 0;
	uint32_t e = stlb[(gva >> 12) & 1023];
	if (!(e & GC_PTE_PRESENT))
		return 0;
	return (uint64_t)(e & 0xFFFFF000u) | ((uint64_t)((e >> 4) & 0xFF) << 32);
}

/* the driver's own buffers: GPU address = physical address */
AURORA_PUBLIC bool gc_mmu_identity(uint64_t phys, uint32_t pages) {
	if (phys + (uint64_t)pages * PAGE_SIZE > GC_USER_VA_BASE)
		return false;
	for (uint32_t i = 0; i < pages; i++)
		if (!gc_mmu_set(
				(uint32_t)(phys + (uint64_t)i * PAGE_SIZE), phys + (uint64_t)i * PAGE_SIZE, true))
			return false;
	return true;
}

AURORA_PUBLIC bool gc_mmu_enable(gc_core_t* gc, gc_cmdbuf_t* cb) {
	if (!(gc->minor1 & GC_MINOR1_MMU_VERSION)) {
		UARTDebugOut("[vivante]: %s has no MMUv2 (minor features 1: %x) \r\n",
					 gc->name,
					 (uint64_t)gc->minor1);
		return false;
	}
	if (__read(gc, GC_MMU2_CONTROL) & GC_MMU2_ENABLE) {
		gc->mmu_on = true;
		return true;
	}
	/* the stream that loads the tables is fetched with the MMU off */
	gc_cmd_reset(cb);
	gc_cmd_pipe(cb, GC_PIPE_2D);
	gc_cmd_state(cb, GC_MMU2_CONFIGURATION, (uint32_t)mtlb_phys | GC_MMU2_MODE_4K);
	gc_cmd_state(cb, GC_MMU2_SAFE_ADDRESS, (uint32_t)safe_phys);
	gc_cmd_wait_idle(cb);
	gc_cmd_end(cb);
	if (!gc_run(gc, cb, 100)) {
		UARTDebugOut("[vivante]: %s: loading the MMU tables failed \r\n", gc->name);
		return false;
	}
	__write(gc, GC_MMU2_CONTROL, GC_MMU2_ENABLE);
	gc->mmu_on = true;
	return true;
}

AURORA_PUBLIC void gc_mmu_flush(gc_cmdbuf_t* cb) {
	gc_cmd_state(
		cb, GC_MMU2_CONFIGURATION, GC_MMU2_FLUSH | GC_MMU2_MODE_MASK | GC_MMU2_ADDRESS_MASK);
	gc_cmd_wait_idle(cb);
}

/* false (and the faulting address logged) after an MMU exception */
AURORA_PUBLIC bool gc_mmu_check(gc_core_t* gc) {
	uint32_t status = __read(gc, GC_MMU2_STATUS);
	if (!status)
		return true;
	for (int i = 0; i < 4; i++) {
		uint32_t kind = (status >> (i * 4)) & 0xF;
		if (kind)
			UARTDebugOut("[vivante]: %s: MMU exception %d (%s) at %x \r\n",
						 gc->name,
						 (uint64_t)i,
						 kind == 2	 ? "page not present"
						 : kind == 3 ? "write violation"
									 : "other",
						 (uint64_t)__read(gc, GC_MMU2_EXCEPTION + 4 * i));
	}
	return false;
}

/* the tables exist (gc_mmu_init ran) */
AURORA_PUBLIC bool gc_mmu_ready() {
	return mtlb_phys != 0;
}

/*
 * The same tables for a core in secure mode (the GC7000UL r6204). Its
 * MMU is not pointed at a master table directly: a page table array
 * (PTA) holds 64 bit entries "master table | mode", and a command stream
 * selects one of them by index (PTA_CONFIG) while the MMU is still off.
 * Then SEC_CONTROL turns it on. Both cores then translate through the
 * same tables, so a surface mapped once is reachable by both.
 */
AURORA_PRIVATE uint64_t pta_phys;

AURORA_PUBLIC bool gc_mmu_enable_secure(gc_core_t* gc, gc_cmdbuf_t* cb) {
	if (!mtlb_phys)
		return false;
	if (__read(gc, GC_MMU2_SEC_CONTROL) & GC_MMU2_ENABLE) {
		gc->mmu_on = true;
		return true;
	}
	if (!pta_phys) {
		pta_phys = table_page();
		if (!pta_phys)
			return false;
		volatile uint32_t* pta = (volatile uint32_t*)P2V(pta_phys);
		for (int i = 0; i < 1024; i++)
			pta[i] = 0;
		pta[0] = (uint32_t)mtlb_phys | GC_MMU2_MODE_4K; /* entry 0, low word */
		pta[1] = 0;										/* high word */
		clean(pta, PAGE_SIZE);
	}
	__write(gc, GC_MMU2_PTA_ADDRESS_LOW, (uint32_t)pta_phys);
	__write(gc, GC_MMU2_PTA_ADDRESS_HIGH, 0);
	__write(gc, GC_MMU2_PTA_CONTROL, 1);
	__write(gc, GC_MMU2_NONSEC_SAFE_LOW, (uint32_t)safe_phys);
	__write(gc, GC_MMU2_SEC_SAFE_LOW, (uint32_t)safe_phys);
	__write(gc, GC_MMU2_SAFE_CONFIG, 0);

	/* the stream that selects the entry is fetched with the MMU off */
	gc_cmd_reset(cb);
	gc_cmd_state(cb, GC_MMU2_PTA_CONFIG, 0);
	gc_cmd_end(cb);
	if (!gc_run(gc, cb, 100)) {
		UARTDebugOut("[vivante]: %s: loading the page table array failed \r\n", gc->name);
		return false;
	}
	__write(gc, GC_MMU2_SEC_CONTROL, GC_MMU2_ENABLE);
	gc->mmu_on = true;
	return true;
}

/* secure mode: false (and the faulting address logged) after an exception */
AURORA_PUBLIC bool gc_mmu_check_secure(gc_core_t* gc) {
	uint32_t status = __read(gc, GC_MMU2_SEC_STATUS);
	if (!status)
		return true;
	UARTDebugOut("[vivante]: %s: MMU exception (status %x) at %x \r\n",
				 gc->name,
				 (uint64_t)status,
				 (uint64_t)__read(gc, GC_MMU2_SEC_EXCEPTION));
	return false;
}

/* reset the core and bring it back with its MMU on (the tables are kept) */
AURORA_PUBLIC bool gc_mmu_restart(gc_core_t* gc, gc_cmdbuf_t* cb) {
	gc->mmu_on = false;
	if (!gc_reset(gc))
		return false;
	gc_hw_init(gc);
	return gc_mmu_enable(gc, cb);
}
