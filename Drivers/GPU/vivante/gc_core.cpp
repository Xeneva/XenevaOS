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
 * One Vivante core: reset, identification, host interface setup, and
 * running a command stream on its front end.
 *
 * Reset: clock gating and the pulse eater off, the clock loaded at full
 * scale, the core isolated, soft reset pulsed (or, on a core with the
 * security block, the reset requested through the MMUv2 AHB control),
 * then the front end must report idle and so must the 2D / 3D pipes.
 * The whole sequence is retried until it does, for up to a second.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Mm/vmmngr.h>
#include <bordoisila_io.h>
#include "vivante.h"

/* pulse eater value the reset leaves in place, with its "disable" and
 * bit 17 set as the documented sequence does */
#define GC_PULSE_EATER_DEFAULT 0x01590880u

AURORA_PRIVATE void gc_load_clock(gc_core_t* gc, uint32_t clock) {
	__write(gc, GC_HI_CLOCK_CONTROL, clock | GC_CLK_FSCALE_LOAD);
	__write(gc, GC_HI_CLOCK_CONTROL, clock);
}

AURORA_PUBLIC bool gc_core_init(gc_core_t* gc, const char* name, uint64_t phys) {
	gc->name = name;
	gc->phys = phys;
	gc->mmio = (volatile uint8_t*)AuMapMMIO(phys, GC_MMIO_PAGES);
	gc->alive = false;
	gc->fe_ok = false;
	gc->secure = false;
	gc->mmu_on = false;
	gc->irq_live = false;
	gc->irq_bits = 0;
	gc->waiter_id = 0;
	gc->waiting = false;
	gc->irq_count = 0;
	return gc->mmio != 0;
}

AURORA_PUBLIC bool gc_reset(gc_core_t* gc) {
	uint64_t start = gc_now_ms();
	uint32_t control = 0, idle = 0;
	while (gc_now_ms() - start < 1000) {
		uint32_t pulse = GC_PULSE_EATER_DEFAULT;
		__write(gc, GC_PM_POWER_CONTROLS, 0);
		pulse |= (1u << 17);
		__write(gc, GC_PM_PULSE_EATER, pulse);
		pulse |= (1u << 0);
		__write(gc, GC_PM_PULSE_EATER, pulse);

		control = GC_CLK_FSCALE(64);
		gc_load_clock(gc, control);

		control |= GC_CLK_ISOLATE;
		__write(gc, GC_HI_CLOCK_CONTROL, control);
		if (gc->secure) {
			__write(gc, GC_MMU2_AHB_CONTROL, GC_AHB_RESET);
		} else {
			control |= GC_CLK_SOFT_RESET;
			__write(gc, GC_HI_CLOCK_CONTROL, control);
		}
		bordoisila_delay_us(20);
		control &= ~GC_CLK_SOFT_RESET;
		__write(gc, GC_HI_CLOCK_CONTROL, control);
		control &= ~GC_CLK_ISOLATE;
		__write(gc, GC_HI_CLOCK_CONTROL, control);

		idle = __read(gc, GC_HI_IDLE_STATE);
		if (!(idle & GC_IDLE_FE))
			continue;
		control = __read(gc, GC_HI_CLOCK_CONTROL);
		if (!(control & GC_CLK_IDLE_3D) || !(control & GC_CLK_IDLE_2D))
			continue;

		control &= ~GC_CLK_NO_DEBUG_REGS;
		__write(gc, GC_HI_CLOCK_CONTROL, control);
		gc_load_clock(gc, GC_CLK_FSCALE(64));
		return true;
	}
	UARTDebugOut("[vivante]: %s did not come out of reset (idle %x, clock control %x) \r\n",
				 gc->name,
				 (uint64_t)idle,
				 (uint64_t)control);
	return false;
}

AURORA_PUBLIC void gc_identify(gc_core_t* gc) {
	gc->model = __read(gc, GC_HI_CHIP_MODEL);
	gc->revision = __read(gc, GC_HI_CHIP_REV);
	gc->date = __read(gc, GC_HI_CHIP_DATE);
	gc->customer = __read(gc, GC_HI_CHIP_CUSTOMER);
	gc->product = __read(gc, GC_HI_CHIP_PRODUCT);
	gc->eco = __read(gc, GC_HI_CHIP_ECO);
	gc->features = __read(gc, GC_HI_CHIP_FEATURE);
	gc->minor0 = __read(gc, GC_HI_MINOR_FEATURE0);
	gc->minor1 = __read(gc, GC_HI_MINOR_FEATURE1);
	/* the i.MX8MP GC7000UL (rev 0x6204) has the security block (etnaviv's
	 * feature database: BIT_SECURITY and SECURITY_AHB set); its minor
	 * feature words past 5 are not readable registers */
	gc->secure = (gc->model == 0x7000 && gc->revision == 0x6204);
	gc->alive = true;
}

AURORA_PUBLIC void gc_hw_init(gc_core_t* gc) {
	/* AXI cache attributes: cacheable, no allocate */
	__write(gc, GC_HI_AXI_CONFIG, GC_AXI_CACHE_NOALLOC);
	if (gc->secure)
		__write(gc, GC_MMU2_AHB_CONTROL, __read(gc, GC_MMU2_AHB_CONTROL) | GC_AHB_NONSEC_ACCESS);
	/* linear window at 0: GPU address = physical, for the first 2 GiB */
	__write(gc, GC_MC_BASE_RA, 0);
	__write(gc, GC_MC_BASE_FE, 0);
	__write(gc, GC_MC_BASE_TX, 0);
	__write(gc, GC_MC_BASE_PEZ, 0);
	__write(gc, GC_MC_BASE_PE, 0);
	/* interrupts are polled; acknowledge anything pending */
	__write(gc, GC_HI_INTR_ENBL, ~0u);
	(void)__read(gc, GC_HI_INTR_ACK);
}

/**
 * @brief gc_run -- run a command stream (ending in END) and wait for the
 * front end to finish it and the core to go idle
 */
AURORA_PUBLIC void gc_start(gc_core_t* gc, gc_cmdbuf_t* cb) {
	uint32_t prefetch = (cb->pos + 7) / 8;
	__write(gc, GC_FE_CMD_ADDRESS, cb->phys);
	__write(gc, GC_FE_CMD_CONTROL, GC_FE_ENABLE | GC_FE_PREFETCH(prefetch));
	if (gc->secure)
		__write(gc, GC_MMU2_SEC_CMD_CTRL, GC_FE_ENABLE | GC_FE_PREFETCH(prefetch));
}

AURORA_PUBLIC bool gc_run(gc_core_t* gc, gc_cmdbuf_t* cb, uint32_t timeout_ms) {
	(void)__read(gc, GC_HI_INTR_ACK);
	gc_start(gc, cb);

	uint64_t start = gc_now_ms();
	while (1) {
		uint32_t ack = __read(gc, GC_HI_INTR_ACK);
		if (ack & (GC_INTR_AXI_ERROR | GC_INTR_MMU_EXCEPTION)) {
			UARTDebugOut("[vivante]: %s: %s while running a command stream (intr %x, axi %x) \r\n",
						 gc->name,
						 (ack & GC_INTR_AXI_ERROR) ? "AXI bus error" : "MMU exception",
						 (uint64_t)ack,
						 (uint64_t)__read(gc, GC_HI_AXI_STATUS));
			gc_dump(gc);
			return false;
		}
		uint32_t idle = __read(gc, GC_HI_IDLE_STATE);
		uint32_t dma = __read(gc, GC_FE_DMA_ADDRESS);
		/* all modules idle and the front end past the start: the END was
		 * reached */
		if ((idle & 0x7FFFFFFFu) == 0x7FFFFFFFu && dma != cb->phys)
			return true;
		if (gc_now_ms() - start > timeout_ms) {
			UARTDebugOut("[vivante]: %s: command stream did not finish \r\n", gc->name);
			gc_dump(gc);
			return false;
		}
	}
}

AURORA_PUBLIC void gc_dump(gc_core_t* gc) {
	UARTDebugOut("[vivante]: %s: idle %x, clock %x, FE dma %x status %x debug %x, axi %x, "
				 "mmu %x \r\n",
				 gc->name,
				 (uint64_t)__read(gc, GC_HI_IDLE_STATE),
				 (uint64_t)__read(gc, GC_HI_CLOCK_CONTROL),
				 (uint64_t)__read(gc, GC_FE_DMA_ADDRESS),
				 (uint64_t)__read(gc, GC_FE_DMA_STATUS),
				 (uint64_t)__read(gc, GC_FE_DMA_DEBUG_STATE),
				 (uint64_t)__read(gc, GC_HI_AXI_STATUS),
				 (uint64_t)__read(gc, GC_MMU2_CONTROL));
}
