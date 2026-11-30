/**
* @file x86_64_tlb.c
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
 * TLB maintenance on x86_64. AArch64's "is" TLBI instructions broadcast in
 * hardware; invlpg and CR3 reloads are local, so a change other cores may
 * have cached is followed by a shootdown IPI. Every requested flush is a
 * full local flush on the receiving core (rare, and always correct). The
 * requester waits for the acknowledgements, bounded: a core spinning with
 * interrupts masked on a lock the requester holds must not deadlock it.
 * Such a core catches up before it next runs user code (X64TlbCatchUp).
 */

#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Hal/x86_64/x86_64_smp.h>

static volatile uint64_t s_tlb_gen;

static uint32_t tlbOtherCoresOnline(void) {
	uint32_t self = AuGetCPUNum();
	uint32_t n = 0;
	for (uint32_t c = 0; c < AU_MAX_CPUS; c++) {
		X64PerCPU* p = &_x64_percpu[c];
		if (c != self && p->magic == AU_PERCPU_MAGIC && p->state == AU_CPU_STATE_ONLINE)
			n++;
	}
	return n;
}

#define X64_ROOT_MASK 0x000FFFFFFFFFF000ULL
#define X64_KERNEL_VA 0xFFFF800000000000ULL

/* the cores a change to address space `root` concerns: every other online
 * core for the kernel half (root 0); for a user address space only the
 * cores running it -- without PCID a core that loads CR3 later drops all
 * user translations. A core that has not published its root yet counts. */
static bool tlbConcerns(X64PerCPU* p, uint64_t root) {
	if (p->magic != AU_PERCPU_MAGIC || p->state != AU_CPU_STATE_ONLINE)
		return false;
	if (!root)
		return true;
	uint64_t active = __atomic_load_n(&p->active_root, __ATOMIC_ACQUIRE);
	return active == 0 || active == root;
}

static void tlbShootdown(uint64_t root) {
	if (!AuGetPerCPU() || tlbOtherCoresOnline() == 0)
		return;
	/* the page table store must be visible before the other cores' roots
	 * are read (x86 lets a load pass an earlier store) */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	uint32_t self = AuGetCPUNum();
	uint32_t targets = 0;
	for (uint32_t c = 0; c < AU_MAX_CPUS; c++) {
		if (c != self && tlbConcerns(&_x64_percpu[c], root))
			targets |= 1u << c;
	}
	if (!targets)
		return;
	uint64_t gen = __atomic_add_fetch(&s_tlb_gen, 1, __ATOMIC_ACQ_REL);
	for (uint32_t c = 0; c < AU_MAX_CPUS; c++) {
		if (targets & (1u << c))
			AuSendIPI(c, AU_IPI_TLB_SHOOTDOWN);
	}
	uint64_t start = get_cntpct_el0();
	uint64_t limit = get_cntfrq_el0() / 1000; /* 1 ms */
	for (uint32_t c = 0; c < AU_MAX_CPUS; c++) {
		if (!(targets & (1u << c)))
			continue;
		X64PerCPU* p = &_x64_percpu[c];
		while (__atomic_load_n(&p->tlb_gen_done, __ATOMIC_ACQUIRE) < gen) {
			if (get_cntpct_el0() - start > limit)
				break;
			x64_pause();
		}
	}
}

/* the shootdown IPI: flush everything, then acknowledge */
void X64TlbShootdownHandle(void) {
	uint64_t gen = __atomic_load_n(&s_tlb_gen, __ATOMIC_ACQUIRE);
	x64_flush_tlb_local_all();
	X64PerCPU* p = AuGetPerCPU();
	if (p)
		__atomic_store_n(&p->tlb_gen_done, gen, __ATOMIC_RELEASE);
}

/* a core that missed a shootdown (interrupts masked) flushes before it
 * switches address spaces */
void X64TlbCatchUp(void) {
	X64PerCPU* p = AuGetPerCPU();
	if (!p)
		return;
	uint64_t gen = __atomic_load_n(&s_tlb_gen, __ATOMIC_ACQUIRE);
	if (p->tlb_gen_done < gen) {
		x64_flush_tlb_local_all();
		__atomic_store_n(&p->tlb_gen_done, gen, __ATOMIC_RELEASE);
	}
}

void tlb_flush(uint64_t virtual_addr) {
	x64_invlpg(virtual_addr);
	tlbShootdown(virtual_addr >= X64_KERNEL_VA ? 0 : (x64_read_cr3() & X64_ROOT_MASK));
}

void tlb_flush_vmalle1is() {
	x64_flush_tlb_local_all();
	tlbShootdown(0);
}

/* every user translation of address space `root` (physical) */
void X64TlbFlushRoot(uint64_t root) {
	if ((x64_read_cr3() & X64_ROOT_MASK) == root)
		x64_flush_tlb_local_all();
	tlbShootdown(root);
}
