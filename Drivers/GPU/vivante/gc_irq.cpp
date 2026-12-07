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
 * Waiting for the GPU by interrupt.
 *
 * A command stream ends with an EVENT state (event 0, sent once the pixel
 * engine is done) before its END; the core raises its interrupt line and
 * latches the event in HI_INTR_ACK, which reading clears (and so lowers the
 * line: the kernel configures SPIs edge-triggered, every event is a new
 * edge).
 *
 * The caller first spins a few microseconds -- the small operations are
 * done by then and a sleep would cost more than it saves -- then parks its
 * thread (AuSchedYieldMs gives the kernel lock up, so the handler can
 * run). The handler folds HI_INTR_ACK into irq_bits and wakes the waiter,
 * looked up by thread id: if the waiter was killed meanwhile, nothing is
 * left to point at.
 *
 * Interrupts are taken on trust until the first wait that times out with
 * the core finished and no interrupt seen; then the driver polls for good.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Hal/hal.h>
#include <Hal/AA64/gic.h>
#include <Hal/sched.h>
#include <bordoisila_io.h>
#include "vivante.h"

#define GC_SPIN_US	   40
#define GC_INTR_ERRORS (GC_INTR_AXI_ERROR | GC_INTR_MMU_EXCEPTION)

static gc_core_t* irq_core;

AURORA_PRIVATE void gc_irq_handler(int intid) {
	(void)intid;
	gc_core_t* gc = irq_core;
	if (!gc)
		return;
	uint32_t ack = __read(gc, GC_HI_INTR_ACK);
	if (!ack)
		return;
	__atomic_fetch_or(&gc->irq_bits, ack, __ATOMIC_RELEASE);
	gc->irq_count++;
	if (gc->waiting) {
		AuThread* t = AuThreadFindByIDSleepList(gc->waiter_id);
		if (t)
			AuThreadWakePoller(t);
	}
}

AURORA_PUBLIC void gc_irq_init(gc_core_t* gc, uint32_t intid) {
	irq_core = gc;
	(void)__read(gc, GC_HI_INTR_ACK);
	gc->irq_bits = 0;
	GICRegisterSPIHandler((void*)&gc_irq_handler, (int)intid);
	GICEnableSPIIRQ(intid);
	gc->irq_live = true;
}

/* the core is done with the stream: idle, front end past its start */
AURORA_PRIVATE bool core_done(gc_core_t* gc, gc_cmdbuf_t* cb) {
	return (__read(gc, GC_HI_IDLE_STATE) & 0x7FFFFFFFu) == 0x7FFFFFFFu &&
		   __read(gc, GC_FE_DMA_ADDRESS) != cb->phys;
}

AURORA_PUBLIC bool gc_run_wait(gc_core_t* gc, gc_cmdbuf_t* cb, uint32_t timeout_ms) {
	if (!gc->irq_live)
		return gc_run(gc, cb, timeout_ms);

	__atomic_store_n(&gc->irq_bits, 0, __ATOMIC_RELEASE);
	gc_start(gc, cb);

	uint32_t bits = 0;
	uint64_t t0 = bordoisila_now_us();
	while (bordoisila_now_us() - t0 < GC_SPIN_US) {
		bits |= __read(gc, GC_HI_INTR_ACK);
		if (bits & (GC_INTR_EVENT0 | GC_INTR_ERRORS))
			break;
	}

	if (!(bits & (GC_INTR_EVENT0 | GC_INTR_ERRORS))) {
		AuThread* self = AuGetCurrentThread();
		uint64_t deadline = gc_now_ms() + timeout_ms;
		if (self) {
			gc->waiter_id = self->thread_id;
			self->blocked_on_poll = 1;
			gc->waiting = true;
		}
		while (1) {
			bits |= __atomic_load_n(&gc->irq_bits, __ATOMIC_ACQUIRE);
			if (bits & (GC_INTR_EVENT0 | GC_INTR_ERRORS))
				break;
			uint64_t now = gc_now_ms();
			if (now >= deadline)
				break;
			/* no scheduler (or no thread): fall back to reading */
			if (!self || AuSchedYieldMs(deadline - now) != 0)
				bits |= __read(gc, GC_HI_INTR_ACK);
		}
		gc->waiting = false;
		if (self)
			self->blocked_on_poll = 0;
	}

	if (bits & GC_INTR_ERRORS) {
		UARTDebugOut("[vivante]: %s: %s while running a command stream (intr %x) \r\n",
					 gc->name,
					 (bits & GC_INTR_AXI_ERROR) ? "AXI bus error" : "MMU exception",
					 (uint64_t)bits);
		gc_dump(gc);
		return false;
	}
	if (bits & GC_INTR_EVENT0)
		return true;
	/* timed out: finished without an interrupt means the line does not
	 * reach us -- poll from now on */
	if (core_done(gc, cb)) {
		gc->irq_live = false;
		UARTDebugOut("[vivante]: %s: finished but no interrupt arrived (%d so far); polling "
					 "from now on \r\n",
					 gc->name,
					 (int)gc->irq_count);
		return true;
	}
	UARTDebugOut("[vivante]: %s: command stream did not finish \r\n", gc->name);
	gc_dump(gc);
	return false;
}
