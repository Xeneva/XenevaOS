/**
* @file x86_64_lowlevel.S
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
 * The kernel's low level HAL primitives on x86_64 (see
 * BaseHdr/Hal/x86_64/x86_64_lowlevel.h for what each one means here).
 * Microsoft x64 calling convention: arguments in rcx, rdx, r8, r9.
 */

.intel_syntax noprefix
.text

/* ------------------------------------------------------------------
 * interrupt masking
 * ------------------------------------------------------------------ */
.global enable_irqs
enable_irqs:
	sti
	ret

.global mask_irqs
mask_irqs:
	cli
	ret

/* uint64_t read_daif(void): the caller's RFLAGS */
.global read_daif
read_daif:
	pushfq
	pop rax
	ret

/* void restore_daif(uint64_t flags): restore the interrupt flag */
.global restore_daif
restore_daif:
	test ecx, 0x200
	jz 1f
	sti
	ret
1:
	cli
	ret

/* ------------------------------------------------------------------
 * barriers: x86_64 is TSO, a full fence covers every AArch64 variant.
 * The call itself is a compiler barrier.
 * ------------------------------------------------------------------ */
.global dsb_ish
dsb_ish:
	mfence
	ret

.global dmb_ish
dmb_ish:
	mfence
	ret

.global dmb_sy
dmb_sy:
	mfence
	ret

.global dsb_sy_barrier
dsb_sy_barrier:
	mfence
	ret

.global isb_flush
isb_flush:
	ret

/* ------------------------------------------------------------------
 * cache maintenance: caches are coherent with DMA and with instruction
 * fetch on x86_64 (self modifying code is snooped), nothing to do
 * ------------------------------------------------------------------ */
.global dc_cvac
dc_cvac:
	ret

.global dc_ivac
dc_ivac:
	ret

.global data_cache_flush
data_cache_flush:
	ret

.global aa64_data_cache_clean_range
aa64_data_cache_clean_range:
	ret

.global aa64_dc_cvac_range
aa64_dc_cvac_range:
	ret

.global aa64_dc_ivac_range
aa64_dc_ivac_range:
	ret

.global aa64_clean_invalidate_dcache
aa64_clean_invalidate_dcache:
	ret

.global AA64DCacheCleanPoU
AA64DCacheCleanPoU:
	ret

.global AA64ICacheInvalidateAll
AA64ICacheInvalidateAll:
	ret

.global AA64SyncICacheRange
AA64SyncICacheRange:
	ret

/* ------------------------------------------------------------------
 * time base: the TSC (lfence: the read is not hoisted, like isb+cntpct)
 * ------------------------------------------------------------------ */
.global get_cntpct_el0
get_cntpct_el0:
	lfence
	rdtsc
	shl rdx, 32
	or rax, rdx
	ret

.global get_cntvct_el0
get_cntvct_el0:
	lfence
	rdtsc
	shl rdx, 32
	or rax, rdx
	ret

.global get_cntfrq_el0
get_cntfrq_el0:
	mov rax, qword ptr [rip + _x64_tsc_hz]
	ret

/* ------------------------------------------------------------------
 * misc
 * ------------------------------------------------------------------ */

/* uint64_t _getCurrentEL(void): the current privilege level (CPL) */
.global _getCurrentEL
_getCurrentEL:
	mov rax, cs
	and rax, 3
	ret

/* _wfi: wait for an interrupt. With interrupts masked an AArch64 wfi
 * still wakes on a pending interrupt (without taking it); hlt would sleep
 * forever, so a masked caller only gets a pause. */
.global _wfi
_wfi:
	pushfq
	pop rax
	test eax, 0x200
	jz 1f
	hlt
	ret
1:
	pause
	ret

.global read_sp
read_sp:
	lea rax, [rsp + 8]
	ret

/* local TLB flush including global entries: toggle CR4.PGE */
.global x64_flush_tlb_local_all
x64_flush_tlb_local_all:
	pushfq
	cli
	mov rax, cr4
	mov rcx, rax
	and rcx, ~0x80
	mov cr4, rcx
	mov cr4, rax
	popfq
	ret

/* ------------------------------------------------------------------
 * spinlock primitives (Sync/aa64_spinlock.c, the scheduler, the UART)
 * ------------------------------------------------------------------ */

/* void aa64_spinlock_acquire(uint32_t* lock) */
.global aa64_spinlock_acquire
aa64_spinlock_acquire:
1:
	mov eax, 1
	xchg dword ptr [rcx], eax
	test eax, eax
	jnz 2f
	ret
2:
	pause
	cmp dword ptr [rcx], 0
	jne 2b
	jmp 1b

/* int aa64_spinlock_try_acquire(uint32_t* lock): 1 if taken */
.global aa64_spinlock_try_acquire
aa64_spinlock_try_acquire:
	mov eax, 1
	xchg dword ptr [rcx], eax
	xor eax, 1
	ret

/* void aa64_spinlock_release(uint32_t* lock): a plain store releases */
.global aa64_spinlock_release
aa64_spinlock_release:
	mov dword ptr [rcx], 0
	ret

/* uint64_t aa64_spinlock_acquire_irq_save(uint32_t* lock) */
.global aa64_spinlock_acquire_irq_save
aa64_spinlock_acquire_irq_save:
	pushfq
	pop r8
	cli
	push r8
	sub rsp, 40
	call aa64_spinlock_acquire
	add rsp, 40
	pop rax
	ret

/* void aa64_spinlock_release_irq_restore(uint32_t* lock, uint64_t flags) */
.global aa64_spinlock_release_irq_restore
aa64_spinlock_release_irq_restore:
	mov dword ptr [rcx], 0
	mov rcx, rdx
	jmp restore_daif

/* ------------------------------------------------------------------
 * GDT/IDT/TSS loading
 * ------------------------------------------------------------------ */

/* void x64_load_gdt(void* gdtr, uint16_t tss_sel): reload every segment */
.global x64_load_gdt
x64_load_gdt:
	lgdt [rcx]
	mov ax, 0x10
	mov ds, ax
	mov es, ax
	mov ss, ax
	xor eax, eax
	mov fs, ax
	/* loading gs would clear GS_BASE: leave it alone */
	/* far return into the new code segment */
	pop rax
	push 0x08
	push rax
	ltr dx
	retfq

/* void x64_load_idt(void* idtr) */
.global x64_load_idt
x64_load_idt:
	lidt [rcx]
	ret
