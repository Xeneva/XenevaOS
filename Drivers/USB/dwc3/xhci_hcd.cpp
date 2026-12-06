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

#include <aurora.h>
#include <Drivers/uart.h>
#include <aucon.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Sync/bkl.h>
#include <string.h>
#include "../dwc2-otg/dwc2_hw.h"
#include "xhci.h"
#include <bordoisila_io.h>

/*
 * xHCI host controller, polled.
 *
 * Written from the xHCI 1.1 specification: controller reset and
 * initialization (4.2), command and event rings (4.9, 4.11), device slot
 * initialization (4.3), control transfers (4.11.2.2), interrupt
 * endpoints (4.14) and endpoint error recovery (4.6.8, 4.6.10).
 *
 * One interrupter, never enabled: completions are picked up by walking
 * the event ring from whoever waits (commands, control transfers), from
 * the HID poll thread (interrupt endpoints, usb_interrupt_in) and from a
 * process reading a video stream (usb_stream_reap). Each endpoint
 * remembers its last transfer event, so an event read while waiting for
 * something else is not lost. The ring walk and the command ring are
 * locked: the poll thread and a reader run on different cores.
 */

static xhci_device_t xhci_devices[XHCI_MAX_DEVICES];

/* bus address of CPU physical 0 (xhci.h) */
uint64_t xhci_dma_offset;
/* highest CPU physical address the controller reaches, 0: anywhere */
uint64_t xhci_dma_limit;

/* pages the controller can reach: below xhci_dma_limit when there is one */
static uint64_t xhci_pages(uint32_t pages, uint32_t align) {
	return AuPmmngrAllocPages(pages, align, xhci_dma_limit, AURORA_PAGE_KERNEL);
}

/* ------------------------------------------------------------------
 * Time helpers (usb.h names, shared with the class drivers)
 * ------------------------------------------------------------------ */

uint64_t dwc2_now_us() {
	return bordoisila_now_us();
}

/* set by the poll thread: delays on it sleep instead of spinning */
void (*dwc2_sleep_hook)(uint64_t ms);

/* a preempted kernel thread resumes holding the BKL: never spin on the
 * controller with it */
static inline void xhci_drop_bkl() {
	if (dwc2_sleep_hook)
		AuBKLReleaseAll();
}

void dwc2_delay_us(uint64_t us) {
	uint64_t start = dwc2_now_us();
	while (dwc2_now_us() - start < us)
		xhci_drop_bkl();
}

void dwc2_delay_ms(uint64_t ms) {
	if (dwc2_sleep_hook && ms) {
		dwc2_sleep_hook(ms);
		return;
	}
	dwc2_delay_us(ms * 1000ULL);
}

/* ------------------------------------------------------------------
 * Registers and memory
 * ------------------------------------------------------------------ */

static inline uint32_t rd32(volatile uint8_t* p, uint32_t off) {
	return bordoisila_rd32(p, off);
}

static inline void wr32(volatile uint8_t* p, uint32_t off, uint32_t v) {
	bordoisila_wr32(p, off, v);
}

/* 64-bit registers as two 32-bit halves, low first (xHCI 5.1) */
static inline void wr64(volatile uint8_t* p, uint32_t off, uint64_t v) {
	wr32(p, off, (uint32_t)v);
	wr32(p, off + 4, (uint32_t)(v >> 32));
}

static inline void dsb() {
	__asm__ volatile("dsb sy" ::: "memory");
}

/* short critical sections (the event ring walk): interrupts masked so a
 * holder is never preempted while another core spins */
static volatile int xhci_evt_lock;

static inline uint64_t xhci_lock_irq(volatile int* lock) {
	uint64_t daif;
	__asm__ volatile("mrs %0, daif" : "=r"(daif));
	__asm__ volatile("msr daifset, #2" ::: "memory");
	while (__atomic_exchange_n(lock, 1, __ATOMIC_ACQUIRE))
		__asm__ volatile("yield");
	return daif;
}

static inline void xhci_unlock_irq(volatile int* lock, uint64_t daif) {
	__atomic_store_n(lock, 0, __ATOMIC_RELEASE);
	__asm__ volatile("msr daif, %0" ::"r"(daif) : "memory");
}

/* the command ring: one command at a time, a waiter sleeps */
static volatile int xhci_cmd_lock;

static void xhci_cmd_acquire() {
	while (__atomic_exchange_n(&xhci_cmd_lock, 1, __ATOMIC_ACQUIRE))
		dwc2_delay_ms(1);
}

static void xhci_cmd_release() {
	__atomic_store_n(&xhci_cmd_lock, 0, __ATOMIC_RELEASE);
}

/**
 * @brief xhci_alloc_page -- one zeroed 4 KiB page for the controller,
 * mapped uncached
 * @param phys -- where its bus (DMA) address goes
 * @return its virtual address, NULL when out of memory
 */
volatile uint8_t* xhci_alloc_page(uint64_t* phys) {
	uint64_t p = xhci_pages(1, 1);
	if (p == PMM_INVALID_PHYS)
		return NULL;
	volatile uint8_t* v = (volatile uint8_t*)AuMapMMIO(p, 1);
	volatile uint64_t* q = (volatile uint64_t*)v;
	for (int i = 0; i < 4096 / 8; i++)
		q[i] = 0;
	*phys = p + xhci_dma_offset;
	return v;
}

/* wait until a register bit reaches the wanted state */
static bool
xhci_wait_reg(volatile uint8_t* p, uint32_t off, uint32_t mask, bool set, uint64_t timeout_us) {
	uint64_t start = dwc2_now_us();
	while (1) {
		if (((rd32(p, off) & mask) != 0) == set)
			return true;
		if (dwc2_now_us() - start > timeout_us)
			return false;
		xhci_drop_bkl();
	}
}

/* ------------------------------------------------------------------
 * Rings
 * ------------------------------------------------------------------ */

static int ring_init(xhci_ring_t* r) {
	if (r->trbs) {
		/* a ring of an earlier device in this slot: start it over */
		volatile uint64_t* q = (volatile uint64_t*)r->trbs;
		for (int i = 0; i < 4096 / 8; i++)
			q[i] = 0;
	} else {
		r->trbs = (volatile xhci_trb_t*)xhci_alloc_page(&r->phys);
		if (!r->trbs)
			return USB_EIO;
	}
	r->enqueue = 0;
	r->cycle = 1;
	return USB_OK;
}

/* link back to the start of the ring from the current enqueue slot */
static void ring_wrap(xhci_ring_t* r) {
	uint32_t old_cycle = r->cycle ? TRB_CYCLE : 0;
	/* a link placed early (ring_reserve: the next TD did not fit) leaves
	 * the slots after it holding TRBs from two laps ago, whose cycle bit is
	 * the one the next lap uses: the controller would take the first of
	 * them for a new TD and run it (it swallowed a mass storage CSW). Give
	 * them this lap's cycle bit, which the next lap reads as "not yet
	 * queued" */
	for (uint32_t i = r->enqueue + 1; i < XHCI_RING_TRBS; i++) {
		r->trbs[i].param = 0;
		r->trbs[i].status = 0;
		r->trbs[i].control = TRB_TYPE(TRB_NOOP_XFER) | old_cycle;
	}
	volatile xhci_trb_t* link = &r->trbs[r->enqueue];
	link->param = r->phys;
	link->status = 0;
	dsb();
	link->control = TRB_TYPE(TRB_LINK) | TRB_TC | old_cycle;
	r->enqueue = 0;
	r->cycle ^= 1;
}

/* make room for a TD of n TRBs: a TD never straddles the link TRB */
static void ring_reserve(xhci_ring_t* r, uint32_t n) {
	if (r->enqueue + n >= XHCI_RING_TRBS - 1)
		ring_wrap(r);
}

/* queue one TRB, the cycle bit goes in last */
static void ring_push(xhci_ring_t* r, uint64_t param, uint32_t status, uint32_t control) {
	volatile xhci_trb_t* t = &r->trbs[r->enqueue];
	t->param = param;
	t->status = status;
	dsb();
	t->control = control | (r->cycle ? TRB_CYCLE : 0);
	r->enqueue++;
	if (r->enqueue == XHCI_RING_TRBS - 1)
		ring_wrap(r);
}

static inline void ring_doorbell(xhci_hc_t* hc, uint32_t slot, uint32_t target) {
	dsb();
	hc->db[slot] = target;
}

/* ------------------------------------------------------------------
 * Events
 * ------------------------------------------------------------------ */

/**
 * @brief xhci_process_events -- consume every pending event, recording
 * command completions and per endpoint transfer completions
 */
void xhci_process_events(xhci_hc_t* hc) {
	bool consumed = false;
	uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
	while (1) {
		volatile xhci_trb_t* e = &hc->evt[hc->evt_dequeue];
		uint32_t control = e->control;
		if ((control & TRB_CYCLE) != hc->evt_cycle)
			break;
		uint32_t status = e->status;
		switch (TRB_GET_TYPE(control)) {
		case TRB_EV_COMMAND:
			hc->cmd_cc = (uint8_t)CC_GET(status);
			hc->cmd_slot = (uint8_t)TRB_GET_SLOT(control);
			hc->cmd_done = 1;
			break;
		case TRB_EV_TRANSFER: {
			uint32_t slot = TRB_GET_SLOT(control);
			uint32_t dci = TRB_GET_EP(control);
			xhci_device_t* d = (slot <= XHCI_MAX_SLOTS) ? hc->slot_dev[slot] : NULL;
			if (!d || dci >= XHCI_EP_COUNT)
				break;
			xhci_ep_t* ep = &d->ep[dci];
			uint8_t cc = (uint8_t)CC_GET(status);
			if (ep->stream) {
				xhci_stream_event(ep->stream, e->param, cc, TRB_RESIDUAL(status));
				break;
			}
			/* a short IN data stage reports itself (ISP), then the status
			 * stage completes the control transfer */
			if (dci == 1 && cc == CC_SHORT_PACKET) {
				ep->short_seen = 1;
				ep->short_residual = TRB_RESIDUAL(status);
				break;
			}
			ep->cc = cc;
			ep->residual = TRB_RESIDUAL(status);
			ep->evt_trb = e->param;
			ep->done = 1;
			break;
		}
		default:
			/* port status changes: ports are polled through PORTSC */
			break;
		}
		consumed = true;
		if (++hc->evt_dequeue == XHCI_RING_TRBS) {
			hc->evt_dequeue = 0;
			hc->evt_cycle ^= 1;
		}
	}
	if (consumed)
		wr64(hc->rt,
			 XHCI_IR0 + XHCI_ERDP,
			 (hc->evt_phys + hc->evt_dequeue * sizeof(xhci_trb_t)) | ERDP_EHB);
	xhci_unlock_irq(&xhci_evt_lock, daif);
}

/* process events until *flag is set */
static bool xhci_wait_flag(xhci_hc_t* hc, volatile uint8_t* flag, uint64_t timeout_us) {
	uint64_t start = dwc2_now_us();
	while (1) {
		xhci_process_events(hc);
		if (*flag)
			return true;
		uint64_t waited = dwc2_now_us() - start;
		if (waited > timeout_us)
			return false;
		/* past 1 ms the poll thread sleeps between checks (XHCI_TEST_SLEEP:
		 * at once, so an emulated controller, which finishes almost
		 * instantly, still takes the sleeping path) */
#ifdef XHCI_TEST_SLEEP
		if (dwc2_sleep_hook)
#else
		if (dwc2_sleep_hook && waited > 1000)
#endif
			dwc2_sleep_hook(1);
		else
			xhci_drop_bkl();
	}
}

/**
 * @brief xhci_command -- run one command and wait for its completion
 * @param slot_out -- slot id of the completion (Enable Slot), may be NULL
 */
static int xhci_command(xhci_hc_t* hc, uint64_t param, uint32_t control, uint8_t* slot_out) {
	xhci_cmd_acquire();
	hc->cmd_done = 0;
	ring_reserve(&hc->cmd, 1);
	ring_push(&hc->cmd, param, 0, control);
	ring_doorbell(hc, 0, 0);
	if (!xhci_wait_flag(hc, &hc->cmd_done, 500000)) {
		xhci_cmd_release();
		UARTDebugOut(
			"[xhci]: host %d: command %d timed out \r\n", hc->index, TRB_GET_TYPE(control));
		return USB_ETIME;
	}
	if (slot_out)
		*slot_out = hc->cmd_slot;
	uint8_t cc = hc->cmd_cc;
	xhci_cmd_release();
	if (cc != CC_SUCCESS) {
		UARTDebugOut("[xhci]: host %d: command %d failed (cc %d) \r\n",
					 hc->index,
					 TRB_GET_TYPE(control),
					 cc);
		return USB_EIO;
	}
	return USB_OK;
}

/* ------------------------------------------------------------------
 * Contexts
 * ------------------------------------------------------------------ */

/* input context: 0 = input control, 1 = slot, 1 + dci = endpoint */
static inline volatile uint32_t* in_ctx(xhci_device_t* d, uint32_t index) {
	return (volatile uint32_t*)(d->in_ctx + index * d->hc->ctx_size);
}

/* output (device) context: 0 = slot, dci = endpoint */
static inline volatile uint32_t* out_ctx(xhci_device_t* d, uint32_t index) {
	return (volatile uint32_t*)(d->out_ctx + index * d->hc->ctx_size);
}

static void in_ctx_clear(xhci_device_t* d) {
	volatile uint64_t* q = (volatile uint64_t*)d->in_ctx;
	for (int i = 0; i < 4096 / 8; i++)
		q[i] = 0;
}

/* ------------------------------------------------------------------
 * Endpoint recovery
 * ------------------------------------------------------------------ */

/**
 * @brief xhci_recover_endpoint -- a halted endpoint (stall or transaction
 * error): reset it and move its dequeue pointer past the failed TD
 */
static void xhci_recover_endpoint(xhci_device_t* d, uint32_t dci) {
	xhci_hc_t* hc = d->hc;
	xhci_ep_t* ep = &d->ep[dci];
	xhci_command(hc, 0, TRB_TYPE(TRB_RESET_EP) | TRB_SLOT(d->slot) | TRB_EP(dci), NULL);
	uint64_t deq = ep->ring.phys + ep->ring.enqueue * sizeof(xhci_trb_t);
	xhci_command(hc,
				 deq | ep->ring.cycle,
				 TRB_TYPE(TRB_SET_TR_DEQUEUE) | TRB_SLOT(d->slot) | TRB_EP(dci),
				 NULL);
	ep->pending = 0;
	ep->done = 0;
}

/* endpoint context word 0, bits 2..0 */
#define EP_STATE_MASK	 7u
#define EP_STATE_RUNNING 1u
#define EP_STATE_HALTED	 2u

static inline uint32_t xhci_ep_state(xhci_device_t* d, uint32_t dci) {
	return out_ctx(d, dci)[0] & EP_STATE_MASK;
}

/**
 * @brief xhci_reset_toggle -- the host side of a cleared endpoint halt:
 * after CLEAR_FEATURE(ENDPOINT_HALT) the device starts again at DATA0 /
 * sequence 0, and the controller has to as well, or the next transfer is
 * taken for a retransmission and dropped, and every later one with it.
 * A halted endpoint gets Reset Endpoint (4.6.8). One that did not halt
 * (stopped after a timeout) refuses that, so it is stopped and dropped and
 * added back by Configure Endpoint, which also starts it at sequence 0
 * (4.6.6); its ring and dequeue pointer stay.
 */
static void xhci_reset_toggle(xhci_device_t* d, uint32_t dci) {
	xhci_ep_t* ep = &d->ep[dci];
	if (xhci_ep_state(d, dci) == EP_STATE_HALTED) {
		xhci_recover_endpoint(d, dci);
		return;
	}
	if (xhci_ep_state(d, dci) == EP_STATE_RUNNING)
		xhci_command(d->hc, 0, TRB_TYPE(TRB_STOP_EP) | TRB_SLOT(d->slot) | TRB_EP(dci), NULL);

	in_ctx_clear(d);
	in_ctx(d, 0)[0] = (1u << dci);			  /* drop */
	in_ctx(d, 0)[1] = (1u << 0) | (1u << dci); /* add, and the slot */
	volatile uint32_t* slot_in = in_ctx(d, 1);
	volatile uint32_t* slot_out = out_ctx(d, 0);
	slot_in[0] = slot_out[0];
	slot_in[1] = slot_out[1];
	slot_in[2] = slot_out[2];
	volatile uint32_t* c = in_ctx(d, dci + 1);
	volatile uint32_t* o = out_ctx(d, dci);
	uint64_t deq = ep->ring.phys + ep->ring.enqueue * sizeof(xhci_trb_t);
	c[0] = o[0] & ~EP_STATE_MASK;
	c[1] = o[1];
	c[2] = (uint32_t)deq | ep->ring.cycle;
	c[3] = (uint32_t)(deq >> 32);
	c[4] = o[4];
	dsb();
	xhci_command(d->hc, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | TRB_SLOT(d->slot), NULL);
	ep->pending = 0;
	ep->done = 0;
}

/* ------------------------------------------------------------------
 * Controller Abstractio goes here :)
 * ------------------------------------------------------------------ */

/* xHCI port speed id -> the speed codes the class drivers know */
static uint8_t xhci_usb_speed(uint8_t xspeed) {
	switch (xspeed) {
	case XHCI_SPEED_LOW:
		return DWC2_SPEED_LOW;
	case XHCI_SPEED_FULL:
		return DWC2_SPEED_FULL;
	default:
		return DWC2_SPEED_HIGH; /* high and super speed */
	}
}

/**
 * @brief xhci_hc_init -- reset the host controller and set up its data
 * structures, then run it with port power on
 * @param hc -- controller state to fill in
 * @param base -- xHCI register block (Device memory)
 * @param index -- controller number, for messages
 */
int xhci_hc_init(xhci_hc_t* hc, volatile uint8_t* base, int index) {
	hc->index = index;
	hc->base = base;
	uint32_t cap0 = rd32(base, XHCI_CAPLENGTH);
	hc->op = base + (cap0 & 0xFF);
	hc->rt = base + (rd32(base, XHCI_RTSOFF) & ~0x1Fu);
	hc->db = (volatile uint32_t*)(base + (rd32(base, XHCI_DBOFF) & ~0x3u));
	uint32_t hcs1 = rd32(base, XHCI_HCSPARAMS1);
	uint32_t hcs2 = rd32(base, XHCI_HCSPARAMS2);
	uint32_t hcc1 = rd32(base, XHCI_HCCPARAMS1);
	hc->max_slots = HCS1_MAX_SLOTS(hcs1);
	if (hc->max_slots > XHCI_MAX_SLOTS)
		hc->max_slots = XHCI_MAX_SLOTS;
	hc->max_ports = HCS1_MAX_PORTS(hcs1);
	if (hc->max_ports > XHCI_MAX_PORTS)
		hc->max_ports = XHCI_MAX_PORTS;
	hc->ctx_size = (hcc1 & HCC1_CSZ) ? 64 : 32;
	/* IST (xHCI 5.3.4): bit 3 set, frames; clear, microframes */
	hc->ist_us = (hcs2 & 8) ? (hcs2 & 7) * 1000u : (hcs2 & 7) * 125u;
	UARTDebugOut("[xhci]: host %d: version %x, %d ports, %d slots, %d byte contexts \r\n",
				 index,
				 cap0 >> 16,
				 hc->max_ports,
				 hc->max_slots,
				 hc->ctx_size);
	AuTextOut("[xhci]: host %d: isochronous scheduling threshold %d us \r\n",
			  index,
			  (uint64_t)hc->ist_us);

	/* halt, then reset */
	if (!(rd32(hc->op, XHCI_USBSTS) & USBSTS_HCH)) {
		wr32(hc->op, XHCI_USBCMD, rd32(hc->op, XHCI_USBCMD) & ~USBCMD_RS);
		xhci_wait_reg(hc->op, XHCI_USBSTS, USBSTS_HCH, true, 20000);
	}
	wr32(hc->op, XHCI_USBCMD, USBCMD_HCRST);
	if (!xhci_wait_reg(hc->op, XHCI_USBCMD, USBCMD_HCRST, false, 1000000) ||
		!xhci_wait_reg(hc->op, XHCI_USBSTS, USBSTS_CNR, false, 1000000)) {
		UARTDebugOut("[xhci]: host %d: reset did not finish \r\n", index);
		return USB_EIO;
	}

	/* which ports are USB 3: Supported Protocol capabilities */
	uint32_t off = HCC1_XECP(hcc1) << 2;
	for (int guard = 0; off && guard < 32; guard++) {
		uint32_t cap = rd32(base, off);
		if (XECP_ID(cap) == XECP_SUPPORTED_PROTOCOL) {
			uint32_t major = cap >> 24;
			uint32_t ports = rd32(base, off + 8);
			uint32_t first = ports & 0xFF, count = (ports >> 8) & 0xFF;
			for (uint32_t p = first; p < first + count && p <= XHCI_MAX_PORTS; p++)
				hc->port_usb3[p] = (major >= 3);
		}
		off = XECP_NEXT(cap) ? off + (XECP_NEXT(cap) << 2) : 0;
	}

	wr32(hc->op, XHCI_CONFIG, hc->max_slots);

	/* device context base address array, scratchpad buffers in slot 0 */
	hc->dcbaa = (volatile uint64_t*)xhci_alloc_page(&hc->dcbaa_phys);
	if (!hc->dcbaa)
		return USB_EIO;
	uint32_t scratch = HCS2_MAX_SCRATCH(hcs2);
	if (scratch) {
		uint64_t array_phys;
		volatile uint64_t* array = (volatile uint64_t*)xhci_alloc_page(&array_phys);
		if (!array || scratch > 512)
			return USB_EIO;
		for (uint32_t i = 0; i < scratch; i++) {
			uint64_t page = xhci_pages(1, 1);
			if (page == PMM_INVALID_PHYS)
				return USB_EIO;
			array[i] = page + xhci_dma_offset;
		}
		hc->dcbaa[0] = array_phys;
	}
	wr64(hc->op, XHCI_DCBAAP, hc->dcbaa_phys);

	/* command ring, consumer cycle state 1 */
	if (ring_init(&hc->cmd) != USB_OK)
		return USB_EIO;
	wr64(hc->op, XHCI_CRCR, hc->cmd.phys | 1);

	/* event ring: one segment, interrupter 0 without interrupts */
	hc->evt = (volatile xhci_trb_t*)xhci_alloc_page(&hc->evt_phys);
	uint64_t erst_phys;
	volatile uint32_t* erst = (volatile uint32_t*)xhci_alloc_page(&erst_phys);
	if (!hc->evt || !erst)
		return USB_EIO;
	erst[0] = (uint32_t)hc->evt_phys;
	erst[1] = (uint32_t)(hc->evt_phys >> 32);
	erst[2] = XHCI_RING_TRBS;
	hc->evt_dequeue = 0;
	hc->evt_cycle = 1;
	volatile uint8_t* ir = hc->rt + XHCI_IR0;
	wr32(ir, XHCI_ERSTSZ, 1);
	wr64(ir, XHCI_ERDP, hc->evt_phys);
	wr64(ir, XHCI_ERSTBA, erst_phys);

	/* run */
	wr32(hc->op, XHCI_USBCMD, USBCMD_RS);
	if (!xhci_wait_reg(hc->op, XHCI_USBSTS, USBSTS_HCH, false, 20000)) {
		UARTDebugOut("[xhci]: host %d: did not start \r\n", index);
		return USB_EIO;
	}

	/* port power, where the controller switches it */
	for (uint32_t p = 1; p <= hc->max_ports; p++) {
		uint32_t sc = rd32(hc->op, XHCI_PORTSC(p));
		if (!(sc & PORTSC_PP))
			wr32(hc->op, XHCI_PORTSC(p), (sc & PORTSC_PRESERVE) | PORTSC_PP);
	}
	dwc2_delay_ms(20);
	return USB_OK;
}

/**
 * @brief xhci_port_reset -- reset (USB 2) or wait for (USB 3) a port with
 * something attached and report its speed
 * @return USB_OK when the port is enabled, USB_ENODEV if nothing is there
 */
int xhci_port_reset(xhci_hc_t* hc, uint32_t port, uint8_t* xspeed) {
	uint32_t sc = rd32(hc->op, XHCI_PORTSC(port));
	if (!(sc & PORTSC_CCS))
		return USB_ENODEV;

	if (hc->port_usb3[port]) {
		/* a USB 3 link trains by itself; warm reset only if it did not */
		if (!xhci_wait_reg(hc->op, XHCI_PORTSC(port), PORTSC_PED, true, 200000)) {
			sc = rd32(hc->op, XHCI_PORTSC(port));
			wr32(hc->op, XHCI_PORTSC(port), (sc & PORTSC_PRESERVE) | PORTSC_WPR);
			xhci_wait_reg(hc->op, XHCI_PORTSC(port), PORTSC_PRC, true, 200000);
		}
	} else {
		wr32(hc->op, XHCI_PORTSC(port), (sc & PORTSC_PRESERVE) | PORTSC_PR);
		if (!xhci_wait_reg(hc->op, XHCI_PORTSC(port), PORTSC_PRC, true, 200000))
			UARTDebugOut("[xhci]: host %d port %d: reset did not complete \r\n", hc->index, port);
	}

	/* acknowledge every change bit */
	sc = rd32(hc->op, XHCI_PORTSC(port));
	wr32(hc->op, XHCI_PORTSC(port), (sc & PORTSC_PRESERVE) | (sc & PORTSC_CHANGE_MASK));
	if (!(sc & PORTSC_PED))
		return USB_EIO;
	*xspeed = (uint8_t)PORTSC_SPEED(sc);
	/* reset recovery (USB 2.0 7.1.7.5) */
	dwc2_delay_ms(10);
	return USB_OK;
}

/**
 * @brief xhci_address_device -- enable a slot for a device and let the
 * controller address it
 * @param rt -- where it is: root port, route string through hubs, and for
 * a low/full speed device behind a high speed hub that hub's TT
 * @return the new device, NULL on failure
 */
xhci_device_t* xhci_address_device(xhci_hc_t* hc, const xhci_route_t* rt, uint8_t xspeed) {
	uint32_t port = rt->root_port;
	xhci_device_t* d = NULL;
	for (int i = 0; i < XHCI_MAX_DEVICES; i++) {
		if (!xhci_devices[i].udev.used) {
			d = &xhci_devices[i];
			break;
		}
	}
	if (!d)
		return NULL;

	uint8_t slot = 0;
	if (xhci_command(hc, 0, TRB_TYPE(TRB_ENABLE_SLOT), &slot) != USB_OK || !slot ||
		slot > hc->max_slots)
		return NULL;

	d->hc = hc;
	d->slot = slot;
	d->root_port = (uint8_t)port;
	d->xspeed = xspeed;
	d->route = *rt;
	d->hub_ports = 0;
	/* pages of an earlier device in this entry are reused (hotplug) */
	for (int i = 0; i < XHCI_EP_COUNT; i++) {
		xhci_ep_t* ep = &d->ep[i];
		ep->configured = 0;
		ep->pending = 0;
		ep->done = 0;
		ep->short_seen = 0;
		ep->stream = NULL;
	}
	if (!d->in_ctx)
		d->in_ctx = xhci_alloc_page(&d->in_ctx_phys);
	if (!d->out_ctx)
		d->out_ctx = xhci_alloc_page(&d->out_ctx_phys);
	if (!d->ctrl_buf)
		d->ctrl_buf = xhci_alloc_page(&d->ctrl_buf_phys);
	if (d->out_ctx) {
		volatile uint64_t* q = (volatile uint64_t*)d->out_ctx;
		for (int i = 0; i < 4096 / 8; i++)
			q[i] = 0;
	}
	if (!d->in_ctx || !d->out_ctx || !d->ctrl_buf || ring_init(&d->ep[1].ring) != USB_OK) {
		xhci_command(hc, 0, TRB_TYPE(TRB_DISABLE_SLOT) | TRB_SLOT(slot), NULL);
		return NULL;
	}
	hc->dcbaa[slot] = d->out_ctx_phys;
	hc->slot_dev[slot] = d;

	uint16_t mps0 = 8;
	if (xspeed == XHCI_SPEED_SUPER)
		mps0 = 512;
	else if (xspeed == XHCI_SPEED_HIGH)
		mps0 = 64;

	in_ctx_clear(d);
	in_ctx(d, 0)[1] = (1u << 0) | (1u << 1); /* add slot and EP0 */
	in_ctx(d, 1)[0] = SLOT_ROUTE(rt->route) | SLOT_SPEED(xspeed) | SLOT_ENTRIES(1);
	in_ctx(d, 1)[1] = SLOT_ROOT_PORT(port);
	if (rt->tt_slot)
		in_ctx(d, 1)[2] = SLOT_TT_SLOT(rt->tt_slot) | SLOT_TT_PORT(rt->tt_port);
	volatile uint32_t* ep0 = in_ctx(d, 2);
	ep0[1] = EP_CERR(3) | EP_TYPE(EP_TYPE_CONTROL) | EP_MPS(mps0);
	ep0[2] = (uint32_t)d->ep[1].ring.phys | 1; /* dequeue cycle state */
	ep0[3] = (uint32_t)(d->ep[1].ring.phys >> 32);
	ep0[4] = EP_AVG_TRB(8);
	dsb();
	if (xhci_command(hc, d->in_ctx_phys, TRB_TYPE(TRB_ADDRESS_DEVICE) | TRB_SLOT(slot), NULL) !=
		USB_OK) {
		hc->slot_dev[slot] = NULL;
		hc->dcbaa[slot] = 0;
		xhci_command(hc, 0, TRB_TYPE(TRB_DISABLE_SLOT) | TRB_SLOT(slot), NULL);
		return NULL;
	}

	d->ep[1].configured = 1;
	d->ep[1].mps = mps0;
	d->max_dci = 1;
	d->udev.used = 1;
	d->udev.address = (uint8_t)(out_ctx(d, 0)[3] & 0xFF);
	d->udev.speed = xhci_usb_speed(xspeed);
	d->udev.depth = rt->depth;
	d->udev.mps0 = mps0;
	d->udev.parent = rt->parent;
	d->udev.port = rt->parent ? rt->parent_port : (uint8_t)port;
	d->udev.split = rt->tt_slot ? 1 : 0;
	return d;
}

/**
 * @brief xhci_hub_update -- tell the controller a device is a hub: number
 * of ports, and for a high speed hub its TT think time and whether it has
 * a TT per port (Configure Endpoint with only the slot context, xHCI 4.5.2)
 */
int xhci_hub_update(xhci_device_t* d, uint8_t nports, uint8_t tt_think, bool mtt) {
	in_ctx_clear(d);
	in_ctx(d, 0)[1] = (1u << 0);
	volatile uint32_t* slot_in = in_ctx(d, 1);
	volatile uint32_t* slot_out = out_ctx(d, 0);
	slot_in[0] = slot_out[0] | SLOT_HUB | (mtt ? SLOT_MTT : 0);
	slot_in[1] = (slot_out[1] & 0x00FFFFFFu) | SLOT_NUM_PORTS(nports);
	slot_in[2] = slot_out[2];
	if (d->xspeed == XHCI_SPEED_HIGH)
		slot_in[2] = (slot_in[2] & ~(3u << 16)) | SLOT_TT_TIME(tt_think & 3);
	dsb();
	int ret =
		xhci_command(d->hc, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | TRB_SLOT(d->slot), NULL);
	if (ret == USB_OK)
		d->hub_ports = nports;
	return ret;
}

/**
 * @brief xhci_release_device -- the device is gone (or never came up):
 * free its slot; the entry and its pages stay for the next device
 */
void xhci_release_device(xhci_device_t* d) {
	if (!d || !d->hc)
		return;
	xhci_hc_t* hc = d->hc;
	if (d->slot) {
		xhci_command(hc, 0, TRB_TYPE(TRB_DISABLE_SLOT) | TRB_SLOT(d->slot), NULL);
		uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
		if (d->slot <= XHCI_MAX_SLOTS)
			hc->slot_dev[d->slot] = NULL;
		hc->dcbaa[d->slot] = 0;
		for (int i = 0; i < XHCI_EP_COUNT; i++) {
			d->ep[i].stream = NULL;
			d->ep[i].configured = 0;
		}
		xhci_unlock_irq(&xhci_evt_lock, daif);
	}
	d->slot = 0;
	d->udev.used = 0;
}

/* root port status (PORTSC) */
uint32_t xhci_port_status(xhci_hc_t* hc, uint32_t port) {
	return rd32(hc->op, XHCI_PORTSC(port));
}

/* acknowledge a root port's change bits */
void xhci_port_ack(xhci_hc_t* hc, uint32_t port) {
	uint32_t sc = rd32(hc->op, XHCI_PORTSC(port));
	if (sc & PORTSC_CHANGE_MASK)
		wr32(hc->op, XHCI_PORTSC(port), (sc & PORTSC_PRESERVE) | (sc & PORTSC_CHANGE_MASK));
}

/**
 * @brief xhci_set_ep0_mps -- tell the controller EP0's real max packet
 * size (full speed devices report it in their device descriptor)
 */
int xhci_set_ep0_mps(xhci_device_t* d, uint16_t mps0) {
	if (mps0 == d->ep[1].mps)
		return USB_OK;
	in_ctx_clear(d);
	in_ctx(d, 0)[1] = (1u << 1);
	volatile uint32_t* ep0 = in_ctx(d, 2);
	ep0[1] = EP_CERR(3) | EP_TYPE(EP_TYPE_CONTROL) | EP_MPS(mps0);
	dsb();
	int ret =
		xhci_command(d->hc, d->in_ctx_phys, TRB_TYPE(TRB_EVALUATE_CTX) | TRB_SLOT(d->slot), NULL);
	if (ret == USB_OK) {
		d->ep[1].mps = mps0;
		d->udev.mps0 = mps0;
	}
	return ret;
}

/**
 * @brief xhci_configure_endpoint -- add an interrupt or bulk endpoint to
 * the device's slot
 */
int xhci_configure_endpoint(xhci_device_t* d, usb_endpoint_desc_t* epd) {
	uint8_t num = epd->bEndpointAddress & 0xF;
	bool in = (epd->bEndpointAddress & USB_DIR_IN) != 0;
	uint8_t type = epd->bmAttributes & 3;
	uint32_t dci = num * 2u + (in ? 1u : 0u);
	if (!num || dci >= XHCI_EP_COUNT || (type != 2 && type != 3))
		return USB_EIO;
	xhci_ep_t* ep = &d->ep[dci];
	if (ep->configured)
		return USB_OK;
	if (ring_init(&ep->ring) != USB_OK || (!ep->buf && !(ep->buf = xhci_alloc_page(&ep->buf_phys))))
		return USB_EIO;

	uint16_t wmps = epd->wMaxPacketSize;
	uint16_t mps = wmps & 0x7FF;
	uint32_t mult = (wmps >> 11) & 3; /* high bandwidth periodic */

	/* interval as 2^n * 125 us */
	uint32_t interval = 0;
	if (type == 3) {
		if (d->xspeed == XHCI_SPEED_HIGH || d->xspeed == XHCI_SPEED_SUPER) {
			interval = epd->bInterval ? epd->bInterval - 1u : 0;
		} else {
			uint32_t frames = epd->bInterval ? epd->bInterval : 1;
			uint32_t uframes = frames * 8;
			while ((1u << (interval + 1)) <= uframes)
				interval++;
			if (interval < 3)
				interval = 3;
		}
		if (interval > 15)
			interval = 15;
	}

	uint32_t ep_type;
	if (type == 3)
		ep_type = in ? EP_TYPE_INT_IN : EP_TYPE_INT_OUT;
	else
		ep_type = in ? EP_TYPE_BULK_IN : EP_TYPE_BULK_OUT;

	uint32_t max_dci = d->max_dci > dci ? d->max_dci : dci;
	in_ctx_clear(d);
	in_ctx(d, 0)[1] = (1u << 0) | (1u << dci);
	/* slot context as the controller has it, with more entries */
	volatile uint32_t* slot_in = in_ctx(d, 1);
	volatile uint32_t* slot_out = out_ctx(d, 0);
	slot_in[0] = (slot_out[0] & ~(0x1Fu << 27)) | SLOT_ENTRIES(max_dci);
	slot_in[1] = slot_out[1];
	slot_in[2] = slot_out[2];
	volatile uint32_t* c = in_ctx(d, dci + 1);
	c[0] = EP_INTERVAL(interval);
	c[1] = EP_CERR(3) | EP_TYPE(ep_type) | EP_MAX_BURST(type == 3 ? mult : 0) | EP_MPS(mps);
	c[2] = (uint32_t)ep->ring.phys | 1;
	c[3] = (uint32_t)(ep->ring.phys >> 32);
	c[4] = EP_AVG_TRB(mps) | (type == 3 ? EP_MAX_ESIT(mps * (mult + 1)) : 0);
	dsb();
	int ret =
		xhci_command(d->hc, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | TRB_SLOT(d->slot), NULL);
	if (ret != USB_OK)
		return ret;
	ep->mps = mps;
	ep->configured = 1;
	d->max_dci = (uint8_t)max_dci;
	return USB_OK;
}

/* ------------------------------------------------------------------
 * Transfers (usb.h interface)
 * ------------------------------------------------------------------ */

/**
 * @brief usb_control_msg -- SETUP, optional DATA, STATUS on EP0
 * @return bytes moved in the data stage, or a negative error
 */
int usb_control_msg(usb_device_t* dev,
					uint8_t request_type,
					uint8_t request,
					uint16_t value,
					uint16_t index,
					void* data,
					uint16_t length) {
	xhci_device_t* d = (xhci_device_t*)dev;
	xhci_hc_t* hc = d->hc;
	xhci_ep_t* ep = &d->ep[1];
	bool in = (request_type & USB_DIR_IN) != 0;
	if (length > 4096)
		return USB_EIO;
	if (!in && length) {
		const uint8_t* src = (const uint8_t*)data;
		for (uint16_t i = 0; i < length; i++)
			d->ctrl_buf[i] = src[i];
	}

	uint64_t setup = (uint64_t)request_type | ((uint64_t)request << 8) | ((uint64_t)value << 16) |
					 ((uint64_t)index << 32) | ((uint64_t)length << 48);
	uint32_t trt = length ? (in ? TRT_IN : TRT_OUT) : TRT_NO_DATA;

	ep->done = 0;
	ep->short_seen = 0;
	ring_reserve(&ep->ring, 3);
	ring_push(&ep->ring, setup, 8, TRB_TYPE(TRB_SETUP) | TRB_IDT | TRB_TRT(trt));
	if (length)
		ring_push(&ep->ring,
				  d->ctrl_buf_phys,
				  length,
				  TRB_TYPE(TRB_DATA) | TRB_ISP | (in ? TRB_DIR_IN : 0));
	/* status stage runs the other way (IN when there is no data stage) */
	ring_push(&ep->ring, 0, 0, TRB_TYPE(TRB_STATUS) | TRB_IOC | ((length && in) ? 0 : TRB_DIR_IN));
	ring_doorbell(hc, d->slot, 1);

	if (!xhci_wait_flag(hc, &ep->done, 1000000)) {
		xhci_recover_endpoint(d, 1);
		return USB_ETIME;
	}
	if (ep->cc == CC_STALL) {
		xhci_recover_endpoint(d, 1);
		return USB_ESTALL;
	}
	if (ep->cc != CC_SUCCESS && ep->cc != CC_SHORT_PACKET) {
		xhci_recover_endpoint(d, 1);
		return USB_EIO;
	}
	/* the device's toggle went back to DATA0: the controller's goes too */
	if (request_type == (USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_ENDPOINT) &&
		request == USB_REQ_CLEAR_FEATURE && value == 0 /* ENDPOINT_HALT */) {
		uint32_t edci = (index & 0xFu) * 2u + ((index & USB_DIR_IN) ? 1u : 0u);
		if (edci >= 2 && edci < XHCI_EP_COUNT && d->ep[edci].configured && !d->ep[edci].stream)
			xhci_reset_toggle(d, edci);
	}
	uint32_t moved = length;
	if (ep->short_seen)
		moved = (ep->short_residual <= length) ? length - ep->short_residual : 0;
	if (in) {
		uint8_t* dst = (uint8_t*)data;
		for (uint32_t i = 0; i < moved; i++)
			dst[i] = d->ctrl_buf[i];
	}
	return (int)moved;
}

/* one Normal TRB for a whole max packet on an IN endpoint */
static void xhci_queue_in(xhci_device_t* d, uint32_t dci) {
	xhci_ep_t* ep = &d->ep[dci];
	ep->done = 0;
	ring_reserve(&ep->ring, 1);
	ring_push(&ep->ring, ep->buf_phys, ep->mps, TRB_TYPE(TRB_NORMAL) | TRB_ISP | TRB_IOC);
	ring_doorbell(d->hc, d->slot, dci);
	ep->pending = 1;
}

/* one poll of an IN endpoint, interrupt or bulk alike */
static int xhci_poll_in(usb_device_t* dev, uint8_t ep_addr, void* data, int length) {
	xhci_device_t* d = (xhci_device_t*)dev;
	uint32_t dci = (ep_addr & 0xF) * 2u + 1u;
	if (dci >= XHCI_EP_COUNT || !d->ep[dci].configured)
		return USB_ENODEV;
	xhci_ep_t* ep = &d->ep[dci];
	if (!ep->pending) {
		xhci_queue_in(d, dci);
		return 0;
	}
	xhci_process_events(d->hc);
	if (!ep->done)
		return 0; /* the device has nothing new yet */
	ep->pending = 0;
	if (ep->cc != CC_SUCCESS && ep->cc != CC_SHORT_PACKET) {
		uint8_t cc = ep->cc;
		xhci_recover_endpoint(d, dci);
		return cc == CC_STALL ? USB_ESTALL : USB_EPROTO;
	}
	int got = (ep->residual <= ep->mps) ? (int)(ep->mps - ep->residual) : 0;
	if (got > length)
		got = length;
	uint8_t* dst = (uint8_t*)data;
	for (int i = 0; i < got; i++)
		dst[i] = ep->buf[i];
	xhci_queue_in(d, dci);
	return got;
}

/**
 * @brief usb_interrupt_in -- one poll of an interrupt IN endpoint
 * @return bytes received, 0 if there is nothing new, or a negative error
 */
int usb_interrupt_in(usb_device_t* dev, uint8_t ep, uint16_t mps, void* data, int length) {
	(void)mps;
	return xhci_poll_in(dev, ep, data, length);
}

/**
 * @brief usb_bulk_in -- one poll of a bulk IN endpoint
 * @return bytes received, 0 if there is nothing new, or a negative error
 */
int usb_bulk_in(usb_device_t* dev, uint8_t ep, uint16_t mps, void* data, int length) {
	(void)mps;
	return xhci_poll_in(dev, ep, data, length);
}

/* ------------------------------------------------------------------
 * Streaming IN (usb.h usb_stream_*): isochronous and bulk
 * ------------------------------------------------------------------ */

/*
 * One ring per stream, one TRB per transfer (TD), TD i always at TRB i
 * and the link TRB after the last: every TD is queued all the time, and a
 * reaped TD is rewritten for the controller's next pass at once. The
 * cycle bit keeps the controller from running into a TD that was not
 * reaped yet (it still carries the previous pass's cycle), so a slow
 * reader costs data, never ring corruption.
 *
 * Completions arrive through the event ring (every TD interrupts on
 * completion) and are recorded per TD; transfers the controller skipped
 * (missed service intervals) show up as gaps before the next completion
 * and are reported as lost. The data buffers are ordinary cached memory,
 * invalidated before the reader looks at a completed one.
 */

#define XHCI_STREAMS 2
/* isochronous OUT: lead kept beyond the scheduling threshold, for refills
 * that come late (the poll thread or the player held off the CPU) */
#define XHCI_ISO_OUT_SLACK_US 12000
/* TD slots per stream: an OUT ring may fill its whole ring page (256 TRBs:
 * 255 TDs and the link), so that its depth in time does not depend on the
 * endpoint's interval -- 32 ms at 1 ms is 32 TDs, at 125 us 256 (capped to
 * 128 that was 16 ms, which underran). IN streams keep XHCI_STREAM_IN_TDS. */
#define XHCI_STREAM_TDS	   255
#define XHCI_STREAM_IN_TDS 128
#define XHCI_STREAM_BUDGET (512u * 1024u) /* data buffer bytes per stream */
#define XHCI_STREAM_MAX_TD (64u * 1024u)

struct usb_stream {
	int used;
	xhci_device_t* d;
	uint32_t dci;
	uint8_t iface;
	uint8_t bulk;
	uint32_t td_len;
	uint32_t ntd;
	uint32_t tbc;
	uint32_t tlbpc;
	/* ring page, kept for the next stream on this slot */
	volatile xhci_trb_t* trbs;
	uint64_t ring_bus;
	/* data buffers: blocks of 'block_pages' contiguous pages */
	uint64_t blocks[XHCI_STREAM_TDS];
	uint32_t nblocks;
	uint32_t block_pages;
	uint8_t* va[XHCI_STREAM_TDS];
	uint64_t bus[XHCI_STREAM_TDS];
	/* completions, written by the event ring walk */
	volatile uint32_t len[XHCI_STREAM_TDS];
	volatile uint8_t cc[XHCI_STREAM_TDS];
	volatile uint8_t done[XHCI_STREAM_TDS];
	uint32_t ndone;
	uint32_t evq;  /* next TD expected to complete */
	uint32_t head; /* next TD to reap, and to queue again */
	uint32_t pcs;
	volatile uint32_t lost;
	/* the controller ran dry (overrun) or skipped transfers: the next
	 * completed TD follows a gap */
	uint8_t gap_pending;
	volatile uint8_t gap[XHCI_STREAM_TDS];
	/* the controller's last sign of life, for the watchdog */
	volatile uint64_t last_event_us;
	volatile uint8_t restarting;
	/* statistics, logged every few seconds */
	uint32_t st_tds, st_bytes, st_errors, st_restarts;
	uint64_t st_since_us;
	/* isochronous OUT (usb_iso_out_*): each TD's length, and who fills it */
	uint8_t out;
	uint32_t burst;
	uint16_t mps;
	uint32_t qlen[XHCI_STREAM_TDS];
	usb_iso_fill_fn fill;
	void* fill_arg;
	uint32_t interval_us;
	/* OUT, since open: every completion, and the ones that were not sent.
	 * missed: a TD the controller reported Missed Service for; skipped: TDs
	 * it passed without an event (seen at the next completion); orphan:
	 * events pointing at no TD (ring underrun, missed service without a
	 * TRB), with the last one's completion code */
	uint32_t tot_tds, tot_miss_ev, tot_skip, tot_orphan, tot_err, tot_restarts;
	uint8_t orphan_cc, err_cc;
	/* OUT: the controller reported a ring underrun. RP1's controller does
	 * not take the ring up again when it is refilled and the doorbell rung,
	 * so usb_iso_out_recover restarts the endpoint at once rather than
	 * after the 100 ms watchdog (each of those was an audible stop). */
	volatile uint8_t underrun;
};
#define XHCI_CC_SKIPPED 0xFE /* our marker: passed over, no event of its own */

static usb_stream xhci_streams[XHCI_STREAMS];

static void xhci_cache_inval(const void* p, uint32_t len) {
	uint64_t a = (uint64_t)p & ~63ull;
	uint64_t end = (uint64_t)p + len;
	for (; a < end; a += 64)
		__asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

uint32_t usb_stream_max_iso(usb_device_t* dev) {
	xhci_device_t* d = (xhci_device_t*)dev;
	/* high speed: 3 x 1024 per microframe; SuperSpeed: what the TD
	 * buffers can hold */
	return d->xspeed == XHCI_SPEED_SUPER ? XHCI_STREAM_MAX_TD : 3072;
}

/* release the data buffers of a stream slot */
static void xhci_stream_free_buffers(usb_stream* s) {
	for (uint32_t i = 0; i < s->nblocks; i++) {
		if (s->block_pages > 1)
			AuPmmngrReleasePages(s->blocks[i]);
		else
			AuPmmngrReleasePage(s->blocks[i]);
	}
	s->nblocks = 0;
	s->block_pages = 0;
}

/* lay ntd buffers of td_len bytes out in pages, contiguous per TD */
static bool xhci_stream_buffers(usb_stream* s) {
	uint32_t stride = (s->td_len + 63) & ~63u;
	uint32_t block_pages = stride <= 4096 ? 1 : (stride + 4095) / 4096;
	uint32_t per_block = block_pages == 1 ? 4096 / stride : 1;
	uint32_t nblocks = (s->ntd + per_block - 1) / per_block;
	if (s->block_pages != block_pages || s->nblocks < nblocks) {
		xhci_stream_free_buffers(s);
		/* a power of two alignment keeps a TD inside one 64 KiB window */
		uint32_t align = 1;
		while (align < block_pages)
			align <<= 1;
		for (uint32_t i = 0; i < nblocks; i++) {
			uint64_t p = xhci_pages(block_pages, block_pages == 1 ? 1 : align);
			if (!p || p == PMM_INVALID_PHYS) {
				s->nblocks = i;
				s->block_pages = block_pages;
				return false;
			}
			s->blocks[i] = p;
		}
		s->nblocks = nblocks;
		s->block_pages = block_pages;
	}
	for (uint32_t i = 0; i < s->ntd; i++) {
		uint64_t phys = s->blocks[i / per_block] + (uint64_t)(i % per_block) * stride;
		s->va[i] = (uint8_t*)P2V(phys);
		s->bus[i] = phys + xhci_dma_offset;
	}
	return true;
}

/* write TD i for the current producer pass */
static void xhci_stream_queue(usb_stream* s, uint32_t i) {
	uint32_t control = TRB_IOC | (s->out ? 0 : TRB_ISP);
	uint32_t len = s->out ? s->qlen[i] : s->td_len;
	uint32_t tbc = s->tbc, tlbpc = s->tlbpc;
	if (s->out) {
		/* this TD's packets: what its length needs (xHCI 4.11.2.3) */
		uint32_t pkt = s->mps ? (len + s->mps - 1) / s->mps : 1;
		if (!pkt)
			pkt = 1;
		tbc = (pkt - 1) / (s->burst + 1);
		tlbpc = (pkt - 1) % (s->burst + 1);
	}
	if (s->bulk)
		control |= TRB_TYPE(TRB_NORMAL);
	else
		control |= TRB_TYPE(TRB_ISOCH) | TRB_SIA | TRB_TBC(tbc) | TRB_TLBPC(tlbpc);
	volatile xhci_trb_t* t = &s->trbs[i];
	t->param = s->bus[i];
	t->status = len;
	dsb();
	t->control = control | (s->pcs ? TRB_CYCLE : 0);
}

/* the link TRB after the last TD, for the current producer pass */
static void xhci_stream_link(usb_stream* s) {
	volatile xhci_trb_t* l = &s->trbs[s->ntd];
	l->param = s->ring_bus;
	l->status = 0;
	dsb();
	l->control = TRB_TYPE(TRB_LINK) | TRB_TC | (s->pcs ? TRB_CYCLE : 0);
}

/**
 * @brief xhci_stream_event -- record a transfer event of a streaming
 * endpoint (event ring walk, lock held)
 */
void xhci_stream_event(usb_stream* s, uint64_t trb, uint8_t cc, uint32_t residual) {
	if (s->restarting)
		return; /* events of the ring being replaced */
	if (trb < s->ring_bus || trb >= s->ring_bus + (uint64_t)s->ntd * sizeof(xhci_trb_t)) {
		/* overrun, underrun, a missed service without a TRB: data lost
		 * between the last completion and the next one */
		s->lost++;
		s->tot_orphan++;
		s->orphan_cc = cc;
		s->gap_pending = 1;
		if (s->out && cc == CC_RING_UNDERRUN)
			s->underrun = 1;
		return;
	}
	uint32_t i = (uint32_t)((trb - s->ring_bus) / sizeof(xhci_trb_t));
	uint32_t ahead = (i + s->ntd - s->evq) % s->ntd;
	if (ahead >= s->ntd - s->ndone)
		return; /* not a TD the controller owns: stale */
	/* TDs complete in order: the ones before i were skipped */
	while (s->evq != i) {
		s->len[s->evq] = 0;
		s->cc[s->evq] = s->out ? XHCI_CC_SKIPPED : CC_MISSED_SERVICE;
		s->gap[s->evq] = 0;
		__atomic_store_n(&s->done[s->evq], 1, __ATOMIC_RELEASE);
		s->ndone++;
		s->evq = (s->evq + 1) % s->ntd;
	}
	s->last_event_us = dwc2_now_us();
	s->gap[i] = s->gap_pending;
	s->gap_pending = 0;
	s->len[i] = residual <= s->td_len ? s->td_len - residual : 0;
	s->cc[i] = cc;
	__atomic_store_n(&s->done[i], 1, __ATOMIC_RELEASE);
	s->ndone++;
	s->evq = (i + 1) % s->ntd;
}

/* add (or replace) the streaming endpoint in the slot's context */
static int xhci_stream_endpoint(usb_stream* s, const usb_endpoint_desc_t* epd, bool drop) {
	xhci_device_t* d = s->d;
	uint32_t dci = s->dci;
	uint16_t wmps = epd->wMaxPacketSize;
	uint16_t mps = wmps & 0x7FF;
	uint32_t interval = epd->bInterval ? epd->bInterval - 1u : 0;
	uint32_t ep_type = s->bulk ? EP_TYPE_BULK_IN : (s->out ? EP_TYPE_ISOC_OUT : EP_TYPE_ISOC_IN);
	uint32_t burst = 0, mult = 0;
	if (!s->bulk) {
		if (d->xspeed == XHCI_SPEED_FULL)
			interval += 3; /* frames to microframes */
		if (d->xspeed == XHCI_SPEED_SUPER) {
			uint32_t packets = (s->td_len + 1023) / 1024;
			burst = (packets > 16 ? 16 : packets) - 1;
			mult = (packets + 15) / 16 - 1;
			if (mult > 2)
				mult = 2;
		} else {
			burst = (wmps >> 11) & 3; /* extra transactions per microframe */
		}
		if (interval > 15)
			interval = 15;
	}
	uint32_t max_dci = d->max_dci > dci ? d->max_dci : dci;

	in_ctx_clear(d);
	in_ctx(d, 0)[0] = drop ? (1u << dci) : 0;
	in_ctx(d, 0)[1] = (1u << 0) | (1u << dci);
	volatile uint32_t* slot_in = in_ctx(d, 1);
	volatile uint32_t* slot_out = out_ctx(d, 0);
	slot_in[0] = (slot_out[0] & ~(0x1Fu << 27)) | SLOT_ENTRIES(max_dci);
	slot_in[1] = slot_out[1];
	slot_in[2] = slot_out[2];
	volatile uint32_t* c = in_ctx(d, dci + 1);
	c[0] = s->bulk ? 0 : (EP_INTERVAL(interval) | EP_MULT(mult) | EP_ESIT_HI(s->td_len));
	c[1] = EP_CERR(s->bulk ? 3 : 0) | EP_TYPE(ep_type) | EP_MAX_BURST(burst) | EP_MPS(mps);
	c[2] = (uint32_t)s->ring_bus | 1;
	c[3] = (uint32_t)(s->ring_bus >> 32);
	c[4] = EP_AVG_TRB(s->td_len) | (s->bulk ? 0 : EP_MAX_ESIT(s->td_len & 0xFFFF));
	dsb();
	int ret =
		xhci_command(d->hc, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | TRB_SLOT(d->slot), NULL);
	if (ret == USB_OK)
		d->max_dci = (uint8_t)max_dci;
	/* transfers per TD for the isoch TRBs: one burst per TD here */
	uint32_t pkt = s->bulk ? 1 : (s->td_len + mps - 1) / (mps ? mps : 1);
	s->tbc = pkt ? (pkt - 1) / (burst + 1) : 0;
	s->tlbpc = pkt ? (pkt - 1) % (burst + 1) : 0;
	s->burst = burst;
	s->mps = mps;
	/* service interval: 2^interval microframes */
	s->interval_us = s->bulk ? 0 : (125u << interval);
	return ret;
}

/* drop the streaming endpoint from the slot's context */
static void xhci_stream_drop(usb_stream* s) {
	xhci_device_t* d = s->d;
	in_ctx_clear(d);
	in_ctx(d, 0)[0] = 1u << s->dci;
	in_ctx(d, 0)[1] = 1u << 0;
	volatile uint32_t* slot_in = in_ctx(d, 1);
	volatile uint32_t* slot_out = out_ctx(d, 0);
	slot_in[0] = slot_out[0];
	slot_in[1] = slot_out[1];
	slot_in[2] = slot_out[2];
	dsb();
	xhci_command(d->hc, d->in_ctx_phys, TRB_TYPE(TRB_CONFIGURE_EP) | TRB_SLOT(d->slot), NULL);
}

static int xhci_set_interface(xhci_device_t* d, uint8_t iface, uint8_t alt) {
	return usb_control_msg(&d->udev,
						   USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_INTERFACE,
						   11 /* SET_INTERFACE */,
						   alt,
						   iface,
						   NULL,
						   0);
}

usb_stream_t* usb_stream_open(usb_device_t* dev,
							  uint8_t iface,
							  uint8_t alt,
							  const usb_endpoint_desc_t* epd,
							  uint32_t xfer_len) {
	xhci_device_t* d = (xhci_device_t*)dev;
	uint8_t type = epd->bmAttributes & 3;
	if (!(epd->bEndpointAddress & USB_DIR_IN) || (type != 1 && type != 2))
		return NULL;
	uint32_t dci = (epd->bEndpointAddress & 0xF) * 2u + 1u;
	if (dci >= XHCI_EP_COUNT || d->ep[dci].stream)
		return NULL;
	usb_stream* s = NULL;
	for (int i = 0; i < XHCI_STREAMS && !s; i++)
		if (!xhci_streams[i].used)
			s = &xhci_streams[i];
	if (!s)
		return NULL;

	uint16_t wmps = epd->wMaxPacketSize;
	uint32_t mps = wmps & 0x7FF;
	s->d = d;
	s->dci = dci;
	s->iface = iface;
	s->out = 0;
	s->fill = NULL;
	s->bulk = (type == 2);
	if (s->bulk)
		s->td_len = xfer_len ? xfer_len : 16384;
	else if (d->xspeed == XHCI_SPEED_SUPER)
		s->td_len = xfer_len ? xfer_len : mps;
	else
		s->td_len = mps * (1u + ((wmps >> 11) & 3));
	if (!s->td_len || s->td_len > XHCI_STREAM_MAX_TD)
		return NULL;
	uint32_t stride = (s->td_len + 63) & ~63u;
	s->ntd = XHCI_STREAM_BUDGET / (stride <= 4096 ? stride : ((stride + 4095) & ~4095u));
	if (s->ntd > XHCI_STREAM_IN_TDS)
		s->ntd = XHCI_STREAM_IN_TDS;
	if (s->ntd < 4)
		s->ntd = 4;

	if (!s->trbs) {
		s->trbs = (volatile xhci_trb_t*)xhci_alloc_page(&s->ring_bus);
		if (!s->trbs)
			return NULL;
	}
	if (!xhci_stream_buffers(s)) {
		UARTDebugOut("[xhci]: no memory for a %d x %d byte stream \r\n", s->ntd, s->td_len);
		return NULL;
	}

	/* every TD queued for the first pass, then the link */
	s->pcs = 1;
	for (uint32_t i = 0; i < s->ntd; i++) {
		s->done[i] = 0;
		xhci_stream_queue(s, i);
	}
	xhci_stream_link(s);
	s->pcs = 0;
	s->head = 0;
	s->evq = 0;
	s->ndone = 0;
	s->lost = 0;
	s->gap_pending = 0;
	s->restarting = 0;
	for (uint32_t i = 0; i < s->ntd; i++)
		s->gap[i] = 0;
	s->last_event_us = dwc2_now_us();
	s->st_tds = s->st_bytes = s->st_errors = s->st_restarts = 0;
	s->st_since_us = dwc2_now_us();

	/* endpoint first, then the alternate setting (xHCI 4.6.6.1) */
	bool replace = d->ep[dci].configured != 0;
	if (xhci_stream_endpoint(s, epd, replace) != USB_OK)
		return NULL;
	uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
	d->ep[dci].configured = 1;
	d->ep[dci].mps = (uint16_t)mps;
	d->ep[dci].stream = s;
	xhci_unlock_irq(&xhci_evt_lock, daif);
	if (xhci_set_interface(d, iface, alt) < 0) {
		UARTDebugOut("[xhci]: SET_INTERFACE %d alt %d failed \r\n", iface, alt);
		usb_stream_close(s);
		return NULL;
	}
	s->used = 1;
	ring_doorbell(d->hc, d->slot, dci);
	UARTDebugOut("[xhci]: stream on slot %d dci %d: %d %s TDs of %d bytes \r\n",
				 d->slot,
				 dci,
				 s->ntd,
				 s->bulk ? "bulk" : "isoch",
				 s->td_len);
	return s;
}

/* OUT: TD i's buffer from the class driver, cleaned to memory for the
 * controller (RP1 does not snoop the CPU caches) */
static void xhci_iso_out_fill(usb_stream* s, uint32_t i) {
	uint32_t n = s->fill ? s->fill(s->fill_arg, s->va[i], s->td_len) : 0;
	if (n > s->td_len)
		n = s->td_len;
	s->qlen[i] = n;
	uint64_t a = (uint64_t)s->va[i] & ~63ull;
	for (; a < (uint64_t)s->va[i] + (n ? n : 1); a += 64)
		__asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/*
 * The watchdog: queued TDs and no completion for this long means the
 * controller stopped serving the endpoint (it ran dry while nobody reaped
 * and did not pick the ring up again). Isochronous TDs complete every
 * service interval whether the camera sends data or not, so silence is
 * never normal.
 */
#define XHCI_STREAM_STALL_US 100000
#define XHCI_STREAM_STATS_US 2000000

/**
 * @brief xhci_stream_restart -- stop the endpoint, give it a fresh ring
 * with every TD queued and start it again; what was in flight is lost
 */
static void xhci_stream_restart(usb_stream* s) {
	xhci_device_t* d = s->d;
	s->restarting = 1;
	xhci_command(d->hc, 0, TRB_TYPE(TRB_STOP_EP) | TRB_SLOT(d->slot) | TRB_EP(s->dci), NULL);
	if (s->out)
		for (uint32_t i = 0; i < s->ntd; i++)
			xhci_iso_out_fill(s, i);
	uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
	s->pcs = 1;
	for (uint32_t i = 0; i < s->ntd; i++) {
		s->done[i] = 0;
		s->gap[i] = 0;
		xhci_stream_queue(s, i);
	}
	xhci_stream_link(s);
	s->pcs = 0;
	s->head = 0;
	s->evq = 0;
	s->ndone = 0;
	s->gap_pending = 1; /* the reader learns that data was lost */
	xhci_unlock_irq(&xhci_evt_lock, daif);
	xhci_command(d->hc,
				 s->ring_bus | 1,
				 TRB_TYPE(TRB_SET_TR_DEQUEUE) | TRB_SLOT(d->slot) | TRB_EP(s->dci),
				 NULL);
	s->last_event_us = dwc2_now_us();
	s->underrun = 0;
	s->restarting = 0;
	s->st_restarts++;
	s->tot_restarts++;
	ring_doorbell(d->hc, d->slot, s->dci);
	UARTDebugOut("[xhci]: stream slot %d dci %d: no completions for %d ms, endpoint restarted \r\n",
				 d->slot,
				 s->dci,
				 XHCI_STREAM_STALL_US / 1000);
}

int usb_stream_reap(usb_stream_t* s, usb_stream_fn fn, void* arg) {
	if (!s || !s->used)
		return USB_ENODEV;
	xhci_device_t* d = s->d;
	xhci_process_events(d->hc);
	uint64_t now = dwc2_now_us();
	if (!__atomic_load_n(&s->done[s->head], __ATOMIC_ACQUIRE) &&
		now - s->last_event_us > XHCI_STREAM_STALL_US) {
		xhci_stream_restart(s);
		return 0;
	}
	if (now - s->st_since_us > XHCI_STREAM_STATS_US) {
		UARTDebugOut("[xhci]: stream dci %d: %d TDs, %d bytes, %d errors, %d lost, %d restarts in "
					 "%d ms \r\n",
					 s->dci,
					 s->st_tds,
					 s->st_bytes,
					 s->st_errors,
					 s->lost,
					 s->st_restarts,
					 (int)((now - s->st_since_us) / 1000));
		s->st_tds = s->st_bytes = s->st_errors = 0;
		s->lost = 0;
		s->st_since_us = now;
	}
	int consumed = 0;
	while (consumed < (int)s->ntd) {
		uint32_t i = s->head;
		if (!__atomic_load_n(&s->done[i], __ATOMIC_ACQUIRE))
			break;
		uint8_t cc = s->cc[i];
		uint32_t len = s->len[i];
		int r;
		/* data was lost just before this TD */
		if (s->gap[i]) {
			s->gap[i] = 0;
			fn(arg, NULL, 0, USB_EIO);
		}
		s->st_tds++;
		if (cc == CC_SUCCESS || cc == CC_SHORT_PACKET) {
			xhci_cache_inval(s->va[i], len);
			s->st_bytes += len;
			r = fn(arg, s->va[i], len, USB_OK);
		} else {
			s->st_errors++;
			r = fn(arg, NULL, 0, USB_EIO);
		}
		if (r == USB_STREAM_KEEP)
			break;
		/* hand the TD back for the next pass */
		uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
		s->done[i] = 0;
		s->ndone--;
		xhci_stream_queue(s, i);
		s->head = i + 1;
		if (s->head == s->ntd) {
			xhci_stream_link(s);
			s->pcs ^= 1;
			s->head = 0;
		}
		xhci_unlock_irq(&xhci_evt_lock, daif);
		consumed++;
		if (r == USB_STREAM_STOP)
			break;
	}
	if (consumed) {
		/* the watchdog times the controller's answer from here: a ring
		 * that ran dry while the reader was away is not a stall */
		if (now - s->last_event_us > XHCI_STREAM_STALL_US / 2)
			s->last_event_us = now;
		ring_doorbell(d->hc, d->slot, s->dci);
	}
	return consumed;
}

void usb_stream_close(usb_stream_t* s) {
	if (!s)
		return;
	xhci_device_t* d = s->d;
	if (!s->bulk)
		xhci_set_interface(d, s->iface, 0);
	xhci_stream_drop(s);
	uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
	d->ep[s->dci].stream = NULL;
	d->ep[s->dci].configured = 0;
	xhci_unlock_irq(&xhci_evt_lock, daif);
	/* buffers and the ring page stay with the slot for the next stream */
	s->used = 0;
}

/* ------------------------------------------------------------------
 * Isochronous OUT (usb.h usb_iso_out_*): the USB audio class driver
 * ------------------------------------------------------------------ */

/*
 * The same ring as an isochronous IN stream: one TD per service interval,
 * every TD queued all the time, the link TRB after the last. A TD the
 * controller has sent is refilled by the class driver and queued again
 * for the next pass, so the endpoint always has ntd intervals of data
 * ahead of it; whatever the class driver has no data for, it fills with
 * silence. Isochronous TDs complete every interval, sent or missed, so the
 * stream watchdog applies unchanged.
 */

usb_iso_out_t* usb_iso_out_open(usb_device_t* dev,
								uint8_t iface,
								uint8_t alt,
								const usb_endpoint_desc_t* epd,
								uint32_t ntd,
								usb_iso_fill_fn fn,
								void* arg) {
	xhci_device_t* d = (xhci_device_t*)dev;
	if (!fn || (epd->bEndpointAddress & USB_DIR_IN) || (epd->bmAttributes & 3) != 1)
		return NULL;
	uint32_t dci = (epd->bEndpointAddress & 0xF) * 2u;
	if (!dci || dci >= XHCI_EP_COUNT || d->ep[dci].stream)
		return NULL;
	usb_stream* s = NULL;
	for (int i = 0; i < XHCI_STREAMS && !s; i++)
		if (!xhci_streams[i].used)
			s = &xhci_streams[i];
	if (!s)
		return NULL;

	uint16_t wmps = epd->wMaxPacketSize;
	uint32_t mps = wmps & 0x7FF;
	s->d = d;
	s->dci = dci;
	s->iface = iface;
	s->bulk = 0;
	s->out = 1;
	s->fill = fn;
	s->fill_arg = arg;
	/* one interval's payload: high bandwidth endpoints carry up to 3 */
	s->td_len = mps * (1u + ((wmps >> 11) & 3));
	if (!s->td_len || s->td_len > XHCI_STREAM_MAX_TD)
		return NULL;
	/* a TD has to be on the ring IST before its frame, and is refilled
	 * whenever the class driver gets to it: never fewer TDs than cover the
	 * threshold plus that slack, whatever was asked (a 16 ms ring on RP1
	 * missed services by the thousand while refills came every 6 ms) */
	uint32_t b = epd->bInterval ? epd->bInterval : 1;
	if (b > 16)
		b = 16;
	uint32_t ivl = (d->xspeed == XHCI_SPEED_FULL || d->xspeed == XHCI_SPEED_LOW)
					   ? (1000u << (b - 1))
					   : (125u << (b - 1));
	uint32_t need = (d->hc->ist_us + XHCI_ISO_OUT_SLACK_US + ivl - 1) / ivl;
	if (ntd < need)
		ntd = need;
	s->ntd = ntd < 4 ? 4 : (ntd > XHCI_STREAM_TDS ? XHCI_STREAM_TDS : ntd);
	if (!s->trbs) {
		s->trbs = (volatile xhci_trb_t*)xhci_alloc_page(&s->ring_bus);
		if (!s->trbs)
			return NULL;
	}
	if (!xhci_stream_buffers(s)) {
		UARTDebugOut("[xhci]: no memory for a %d x %d byte OUT stream \r\n", s->ntd, s->td_len);
		return NULL;
	}

	/* the endpoint context first: it gives the burst and the interval the
	 * TDs are queued with. Its TR dequeue pointer is the ring's start. */
	s->pcs = 1;
	bool replace = d->ep[dci].configured != 0;
	if (xhci_stream_endpoint(s, epd, replace) != USB_OK)
		return NULL;
	for (uint32_t i = 0; i < s->ntd; i++) {
		s->done[i] = 0;
		s->gap[i] = 0;
		xhci_iso_out_fill(s, i);
		xhci_stream_queue(s, i);
	}
	xhci_stream_link(s);
	s->pcs = 0;
	s->head = 0;
	s->evq = 0;
	s->ndone = 0;
	s->lost = 0;
	s->gap_pending = 0;
	s->restarting = 0;
	s->last_event_us = dwc2_now_us();
	s->st_tds = s->st_bytes = s->st_errors = s->st_restarts = 0;
	s->st_since_us = dwc2_now_us();
	s->tot_tds = s->tot_miss_ev = s->tot_skip = s->tot_orphan = s->tot_err = s->tot_restarts = 0;
	s->orphan_cc = s->err_cc = 0;
	s->underrun = 0;

	uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
	d->ep[dci].configured = 1;
	d->ep[dci].mps = (uint16_t)mps;
	d->ep[dci].stream = s;
	xhci_unlock_irq(&xhci_evt_lock, daif);
	if (xhci_set_interface(d, iface, alt) < 0) {
		UARTDebugOut("[xhci]: SET_INTERFACE %d alt %d failed \r\n", iface, alt);
		s->used = 1;
		usb_iso_out_close(s, false);
		return NULL;
	}
	s->used = 1;
	ring_doorbell(d->hc, d->slot, dci);
	UARTDebugOut(
		"[xhci]: OUT stream on slot %d dci %d: %d isoch TDs of up to %d bytes, every %d us \r\n",
		d->slot,
		dci,
		s->ntd,
		s->td_len,
		s->interval_us);
	return s;
}

uint32_t usb_iso_out_interval_us(usb_iso_out_t* s) {
	return s ? s->interval_us : 0;
}

uint32_t usb_iso_out_missed(usb_iso_out_t* s) {
	/* an orphan event and the skips it leaves behind are one loss */
	return s ? s->tot_miss_ev + s->tot_skip : 0;
}

void usb_iso_out_stats(usb_iso_out_t* s, usb_iso_out_stats_t* st) {
	memset(st, 0, sizeof(*st));
	if (!s)
		return;
	st->tds = s->tot_tds;
	st->missed = s->tot_miss_ev;
	st->skipped = s->tot_skip;
	st->orphan = s->tot_orphan;
	st->orphan_cc = s->orphan_cc;
	st->errors = s->tot_err;
	st->error_cc = s->err_cc;
	st->restarts = s->tot_restarts;
}

uint32_t usb_iso_out_depth_us(usb_iso_out_t* s) {
	return s ? s->ntd * s->interval_us : 0;
}

/* the endpoint needs a restart: it reported an underrun, or nothing has
 * completed for XHCI_STREAM_STALL_US although TDs are queued */
static bool xhci_iso_out_stuck(usb_stream* s, uint64_t now) {
	if (s->underrun)
		return true;
	/* isochronous TDs complete every interval, sent or missed: a ring with
	 * TDs on it and no completion for this long has stopped. (Not keyed to
	 * done[head]: the head may be done and waiting for its successor.) */
	return now - s->last_event_us > XHCI_STREAM_STALL_US;
}

int usb_iso_out_recover(usb_iso_out_t* s) {
	if (!s || !s->used || !s->out)
		return USB_ENODEV;
	xhci_process_events(s->d->hc);
	uint64_t now = dwc2_now_us();
	if (now - s->st_since_us > XHCI_STREAM_STATS_US) {
		if (s->st_errors || s->lost || s->st_restarts)
			UARTDebugOut(
				"[xhci]: OUT stream dci %d: %d TDs, %d errors, %d lost, %d restarts in %d ms \r\n",
				s->dci,
				s->st_tds,
				s->st_errors,
				s->lost,
				s->st_restarts,
				(int)((now - s->st_since_us) / 1000));
		s->st_tds = s->st_bytes = s->st_errors = s->st_restarts = 0;
		s->lost = 0;
		s->st_since_us = now;
	}
	if (!xhci_iso_out_stuck(s, now))
		return 0;
	xhci_stream_restart(s);
	return 1;
}

int usb_iso_out_service(usb_iso_out_t* s) {
	if (usb_iso_out_recover(s) == 1)
		return 0;
	return usb_iso_out_refill(s);
}

int usb_iso_out_refill(usb_iso_out_t* s) {
	if (!s || !s->used || !s->out || s->restarting)
		return USB_ENODEV;
	xhci_device_t* d = s->d;
	xhci_process_events(d->hc);
	uint64_t now = dwc2_now_us();
	int refilled = 0;
	while (refilled < (int)s->ntd) {
		uint32_t i = s->head;
		/* Linux's ring rules (xhci-ring.c): a ring is full one TRB short of
		 * the dequeue pointer, and enqueue stays on a link TRB until the
		 * next TD is prepared. So TD i is given back only once TD i+1 has
		 * completed too: the slot right behind the controller stays free,
		 * and when the last TD is requeued (flipping the link TRB to the
		 * next pass) the first TD of the new pass has completed, so the
		 * controller is past the link. Flipping it as soon as the last TD
		 * of a pass completed raced the controller reading that link: it
		 * saw "not my cycle", took the ring for empty and reported a ring
		 * underrun (cc 14) about once every 250 ms -- the faster we refilled,
		 * the more often. Costs one TD of depth. */
		uint32_t next = i + 1 == s->ntd ? 0 : i + 1;
		if (!__atomic_load_n(&s->done[i], __ATOMIC_ACQUIRE) ||
			!__atomic_load_n(&s->done[next], __ATOMIC_ACQUIRE))
			break;
		s->st_tds++;
		s->tot_tds++;
		/* a missed service interval is a lost interval of sound, not an
		 * error of the endpoint: either way the TD is used again */
		if (s->cc[i] == CC_MISSED_SERVICE) {
			s->tot_miss_ev++;
		} else if (s->cc[i] == XHCI_CC_SKIPPED) {
			s->tot_skip++;
		} else if (s->cc[i] != CC_SUCCESS && s->cc[i] != CC_SHORT_PACKET) {
			s->st_errors++;
			s->tot_err++;
			s->err_cc = s->cc[i];
		}
		xhci_iso_out_fill(s, i);
		uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
		s->done[i] = 0;
		s->ndone--;
		xhci_stream_queue(s, i);
		s->head = i + 1;
		if (s->head == s->ntd) {
			xhci_stream_link(s);
			s->pcs ^= 1;
			s->head = 0;
		}
		xhci_unlock_irq(&xhci_evt_lock, daif);
		refilled++;
	}
	if (refilled) {
		if (now - s->last_event_us > XHCI_STREAM_STALL_US / 2)
			s->last_event_us = now;
		ring_doorbell(d->hc, d->slot, s->dci);
	}
	return refilled;
}

void usb_iso_out_close(usb_iso_out_t* s, bool device_gone) {
	if (!s || !s->out)
		return;
	xhci_device_t* d = s->d;
	if (!device_gone) {
		xhci_set_interface(d, s->iface, 0);
		xhci_stream_drop(s);
	}
	uint64_t daif = xhci_lock_irq(&xhci_evt_lock);
	d->ep[s->dci].stream = NULL;
	d->ep[s->dci].configured = 0;
	xhci_unlock_irq(&xhci_evt_lock, daif);
	s->fill = NULL;
	s->out = 0;
	s->used = 0;
}

/* ------------------------------------------------------------------
 * Whole bulk transfers (usb.h usb_bulk_*): the mass storage driver
 * ------------------------------------------------------------------ */

/*
 * One TD per transfer: a chain of Normal TRBs of at most 64 KiB, each
 * inside one 64 KiB window of a bounce buffer (contiguous, 64 KiB aligned).
 * The buffer is ordinary cached memory: RP1 does not snoop the CPU caches,
 * so it is cleaned before the controller reads it and invalidated before
 * the CPU reads what the controller wrote. One transfer at a time on the
 * whole host (the buffer is shared); the caller's buffer can be anything.
 */

static uint8_t* xhci_bulk_va;
static uint64_t xhci_bulk_bus;
static volatile int xhci_bulk_lock;

int usb_bulk_configure(usb_device_t* dev, const usb_endpoint_desc_t* ep) {
	if (!ep || (ep->bmAttributes & 3) != 2)
		return USB_EIO;
	return xhci_configure_endpoint((xhci_device_t*)dev, (usb_endpoint_desc_t*)ep);
}

/* a running endpoint whose TD did not finish: stop it, skip the TD */
static void xhci_abort_endpoint(xhci_device_t* d, uint32_t dci) {
	xhci_ep_t* ep = &d->ep[dci];
	if (xhci_ep_state(d, dci) == EP_STATE_RUNNING)
		xhci_command(d->hc, 0, TRB_TYPE(TRB_STOP_EP) | TRB_SLOT(d->slot) | TRB_EP(dci), NULL);
	/* it may have halted meanwhile; a reset is refused when it did not */
	if (xhci_ep_state(d, dci) == EP_STATE_HALTED)
		xhci_command(d->hc, 0, TRB_TYPE(TRB_RESET_EP) | TRB_SLOT(d->slot) | TRB_EP(dci), NULL);
	uint64_t deq = ep->ring.phys + ep->ring.enqueue * sizeof(xhci_trb_t);
	xhci_command(d->hc,
				 deq | ep->ring.cycle,
				 TRB_TYPE(TRB_SET_TR_DEQUEUE) | TRB_SLOT(d->slot) | TRB_EP(dci),
				 NULL);
	ep->pending = 0;
	ep->done = 0;
}

int usb_bulk_xfer(
	usb_device_t* dev, uint8_t ep_addr, void* data, uint32_t len, uint32_t timeout_ms) {
	xhci_device_t* d = (xhci_device_t*)dev;
	bool in = (ep_addr & USB_DIR_IN) != 0;
	uint32_t dci = (ep_addr & 0xF) * 2u + (in ? 1u : 0u);
	if (!d->slot || !d->hc || dci < 2 || dci >= XHCI_EP_COUNT || !d->ep[dci].configured)
		return USB_ENODEV;
	if (len > USB_BULK_MAX)
		return USB_EIO;

	while (__atomic_exchange_n(&xhci_bulk_lock, 1, __ATOMIC_ACQUIRE))
		dwc2_delay_ms(1);
	if (!xhci_bulk_va) {
		uint32_t pages = USB_BULK_MAX / 4096;
		uint64_t p = xhci_pages(pages, 16); /* 64 KiB aligned */
		if (!p || p == PMM_INVALID_PHYS) {
			__atomic_store_n(&xhci_bulk_lock, 0, __ATOMIC_RELEASE);
			UARTDebugOut("[xhci]: no memory for the bulk transfer buffer \r\n");
			return USB_EIO;
		}
		xhci_bulk_va = (uint8_t*)P2V(p);
		xhci_bulk_bus = p + xhci_dma_offset;
	}

	xhci_ep_t* ep = &d->ep[dci];
	uint32_t mps = ep->mps ? ep->mps : 512;
	if (!in && len)
		memcpy(xhci_bulk_va, data, len);
	/* clean what we wrote, and no dirty line left to land on DMA data */
	xhci_cache_inval(xhci_bulk_va, len ? len : 1);

	uint32_t ntrb = len ? (len + 0xFFFFu) / 0x10000u : 1;
	ep->done = 0;
	ep->evt_trb = 0;
	ring_reserve(&ep->ring, ntrb);
	uint64_t first = ep->ring.phys + ep->ring.enqueue * sizeof(xhci_trb_t);
	uint32_t off = 0;
	for (uint32_t i = 0; i < ntrb; i++) {
		uint32_t n = len - off > 0x10000u ? 0x10000u : len - off;
		uint32_t rest = len - off - n;
		uint32_t control = TRB_TYPE(TRB_NORMAL) | TRB_ISP | (i + 1 < ntrb ? TRB_CH : TRB_IOC);
		ring_push(&ep->ring, xhci_bulk_bus + off, n | TRB_TD_SIZE((rest + mps - 1) / mps), control);
		off += n;
	}
	ring_doorbell(d->hc, d->slot, dci);

	int ret;
	if (!xhci_wait_flag(d->hc, &ep->done, (uint64_t)timeout_ms * 1000ULL)) {
		/* what the controller sees: endpoint state and dequeue pointer
		 * against what was queued */
		volatile uint32_t* oc = out_ctx(d, dci);
		uint32_t fi = (uint32_t)((first - ep->ring.phys) / sizeof(xhci_trb_t));
		UARTDebugOut("[xhci]: bulk ep %x timed out: state %d deq %x, queued at %d..%d of %x "
					 "(cycle %d), trb %x/%x/%x, usbsts %x \r\n",
					 ep_addr, oc[0] & 7, oc[2], fi, ep->ring.enqueue, (uint32_t)ep->ring.phys,
					 ep->ring.cycle, (uint32_t)ep->ring.trbs[fi].param, ep->ring.trbs[fi].status,
					 ep->ring.trbs[fi].control, rd32(d->hc->op, XHCI_USBSTS));
		xhci_abort_endpoint(d, dci);
		ret = USB_ETIME;
	} else if (ep->cc == CC_STALL) {
		xhci_recover_endpoint(d, dci);
		ret = USB_ESTALL;
	} else if (ep->cc != CC_SUCCESS && ep->cc != CC_SHORT_PACKET) {
		UARTDebugOut("[xhci]: bulk ep %x: completion code %d \r\n", ep_addr, ep->cc);
		xhci_recover_endpoint(d, dci);
		ret = USB_EIO;
	} else {
		/* a short packet ends the TD at the TRB that saw it */
		uint32_t idx = ep->evt_trb >= first ? (uint32_t)((ep->evt_trb - first) / sizeof(xhci_trb_t))
											: ntrb - 1;
		if (idx >= ntrb)
			idx = ntrb - 1;
		uint32_t seg = idx + 1 < ntrb ? 0x10000u : len - idx * 0x10000u;
		uint32_t got = idx * 0x10000u + (ep->residual <= seg ? seg - ep->residual : 0);
		if (ep->cc == CC_SUCCESS && idx == ntrb - 1)
			got = len - (ep->residual <= seg ? ep->residual : 0);
		if (in && got) {
			xhci_cache_inval(xhci_bulk_va, got);
			memcpy(data, xhci_bulk_va, got);
		}
		ret = (int)got;
	}
	__atomic_store_n(&xhci_bulk_lock, 0, __ATOMIC_RELEASE);
	return ret;
}
