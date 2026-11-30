/**
* @file bordoisila_io.h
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

#ifndef __BORDOISILA_IO_H__
#define __BORDOISILA_IO_H__

#include <stdint.h>
#include <Hal/lowlevel.h>
#include <bordoisila_bits.h>
#include <Board/board.h>

/* legacy macro forms (imx8mp board code, HDMI and LCDIF drivers). Each
 * write is one statement (do/while), so it stays whole under an if */
#define _bordoisila_readb(addr)  (*(volatile uint8_t*)(addr))
#define _bordoisila_writeb(val, addr) do { \
	*(volatile uint8_t*)(addr) = (val); \
	dsb_sy_barrier(); \
	dsb_ish(); \
	isb_flush(); \
} while (0)

#define _bordoisila_readw(addr) (*(volatile uint16_t*)(addr))
#define _bordoisila_writew(val, addr) do { \
	*(volatile uint16_t*)(addr) = (val); \
	dsb_sy_barrier(); \
	dsb_ish(); \
	isb_flush(); \
} while (0)

#define _bordoisila_readl(addr) (*(volatile uint32_t*)(addr))
#define _bordoisila_writel(val, addr) do { \
	*(volatile uint32_t*)(addr) = (val); \
	dsb_sy_barrier(); \
	dsb_ish(); \
	isb_flush(); \
} while (0)


static inline int _bordoisila_readl_poll_timeout(uintptr_t addr, uint32_t* val, 
	uint32_t sleep_us, uint32_t timeout_us) {
	uint32_t elapsed = 0;
	volatile uint32_t* reg = (volatile uint32_t*)addr;
	for (;;) {
		*val = *reg;
		if (timeout_us && elapsed >= timeout_us) {
			return -1;
		}

		if (sleep_us) {
			AuAA64BoardSleepUS(sleep_us);
			elapsed += sleep_us;
		}
		else {
			elapsed++;
		}	
	}
}

static inline void _bordoisila_update_bits(uintptr_t addr, uint32_t mask, uint32_t val) {
	uint32_t current_val = *(volatile uint32_t*)addr;
	current_val &= ~mask;
	current_val |= (val & mask);
	*(volatile uint32_t*)addr = current_val;
}


#define _bordoisila_read_poll_timeout(addr, val, cond, sleep_us, timeout_us) ({\
     uint32_t __timeout_us = (timeout_us);\
     uint32_t __elapsed_us = 0; \
     int __ret = 0; \
     while(1){ \
         (val) = *(volatile uint32_t*)(addr);\
         if (cond)\
            break;\
         if (__elapsed_us >= __timeout_us) {\
             __ret = -1; \
             break;\
         } \
         if (sleep_us) { \
             AuAA64BoardSleepUS(sleep_us); \
             __elapsed_us += (sleep_us); \
         }else {\
             __elapsed_us++; \
         }\
     }\
     __ret; \
})



/*
 * ---- register access shared by the drivers ----
 *
 * Every driver used to carry its own rd()/wr()/now_us(); they keep their
 * short local names (bound to their own base pointer) but call these, so
 * the access width, the barrier and the clock math live in one place.
 * Inline only, nothing from the kernel: usable from driver DLLs too (a DLL
 * cannot import an inline kernel helper).
 *
 *   bordoisila_rdN(base, off)        N = 8/16/32/64-bit load at base + off
 *   bordoisila_wrN(base, off, v)     posted store, no barrier
 *   bordoisila_wrN_sync(base, off, v) store, then dsb sy: the write has
 *                                    reached the device before the next
 *                                    instruction (doorbells, resets, ordering
 *                                    against DMA or a following delay)
 *   bordoisila_mod32(base, off, clear, set)  read-modify-write
 *   bordoisila_poll32(base, off, mask, want, timeout_us)
 *                                    spin until (reg & mask) == want; 0, or -1
 *                                    on timeout
 *   bordoisila_now_us() / bordoisila_delay_us(us)  architected counter
 */

#ifdef ARCH_X64
/* x86_64: device accesses are strongly ordered (UC); one fence covers the
 * rest. The counter is the TSC, its frequency comes from the kernel. */
static inline void bordoisila_dsb(void) { __asm__ volatile("mfence" ::: "memory"); }
static inline void bordoisila_dsb_ish(void) { __asm__ volatile("mfence" ::: "memory"); }
static inline void bordoisila_dmb(void) { __asm__ volatile("mfence" ::: "memory"); }
static inline void bordoisila_isb(void) { __asm__ volatile("" ::: "memory"); }
#else
static inline void bordoisila_dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void bordoisila_dsb_ish(void) { __asm__ volatile("dsb ish" ::: "memory"); }
static inline void bordoisila_dmb(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static inline void bordoisila_isb(void) { __asm__ volatile("isb" ::: "memory"); }
#endif

#define BORDOISILA_REG(type, base, off) (*(volatile type*)((volatile uint8_t*)(base) + (off)))

static inline uint8_t bordoisila_rd8(volatile void* base, uint32_t off) { return BORDOISILA_REG(uint8_t, base, off); }
static inline uint16_t bordoisila_rd16(volatile void* base, uint32_t off) { return BORDOISILA_REG(uint16_t, base, off); }
static inline uint32_t bordoisila_rd32(volatile void* base, uint32_t off) { return BORDOISILA_REG(uint32_t, base, off); }
static inline uint64_t bordoisila_rd64(volatile void* base, uint32_t off) { return BORDOISILA_REG(uint64_t, base, off); }

static inline void bordoisila_wr8(volatile void* base, uint32_t off, uint8_t v) { BORDOISILA_REG(uint8_t, base, off) = v; }
static inline void bordoisila_wr16(volatile void* base, uint32_t off, uint16_t v) { BORDOISILA_REG(uint16_t, base, off) = v; }
static inline void bordoisila_wr32(volatile void* base, uint32_t off, uint32_t v) { BORDOISILA_REG(uint32_t, base, off) = v; }
static inline void bordoisila_wr64(volatile void* base, uint32_t off, uint64_t v) { BORDOISILA_REG(uint64_t, base, off) = v; }

static inline void bordoisila_wr32_sync(volatile void* base, uint32_t off, uint32_t v) {
	BORDOISILA_REG(uint32_t, base, off) = v;
	bordoisila_dsb();
}

static inline void bordoisila_wr64_sync(volatile void* base, uint32_t off, uint64_t v) {
	BORDOISILA_REG(uint64_t, base, off) = v;
	bordoisila_dsb();
}

static inline uint32_t bordoisila_mod32(volatile void* base, uint32_t off, uint32_t clear, uint32_t set) {
	uint32_t v = (bordoisila_rd32(base, off) & ~clear) | set;
	bordoisila_wr32(base, off, v);
	return v;
}

/* the architected counter in microseconds; split so cnt * 1000000 never
 * overflows (it would after ~95 hours at 54 MHz) */
static inline uint64_t bordoisila_now_us(void) {
	uint64_t cnt, frq;
#ifdef ARCH_X64
	extern uint64_t get_cntfrq_el0();
	uint32_t lo, hi;
	__asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
	cnt = ((uint64_t)hi << 32) | lo;
	frq = get_cntfrq_el0();
#else
	__asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(cnt));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
#endif
	if (!frq)
		return 0;
	return (cnt / frq) * 1000000ULL + ((cnt % frq) * 1000000ULL) / frq;
}

/* busy wait: only for short hardware delays, it holds the core */
static inline void bordoisila_delay_us(uint64_t us) {
	uint64_t start = bordoisila_now_us();
	while (bordoisila_now_us() - start < us)
		;
}

static inline int bordoisila_poll32(volatile void* base, uint32_t off, uint32_t mask, uint32_t want,
	uint64_t timeout_us) {
	uint64_t start = bordoisila_now_us();
	for (;;) {
		if ((bordoisila_rd32(base, off) & mask) == want)
			return 0;
		if (bordoisila_now_us() - start > timeout_us)
			return -1;
	}
}

#endif
