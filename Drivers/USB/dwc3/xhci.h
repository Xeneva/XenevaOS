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

#ifndef __DWC3_XHCI_H__
#define __DWC3_XHCI_H__

#include <stdint.h>
#include "xhci_hw.h"
#include "../dwc2-otg/usb.h"

/*
 * Polled xHCI host on a Synopsys DWC3 core (Raspberry Pi 5: the two USB
 * hosts in RP1). The class drivers of the DWC2 driver (usb_hid.cpp) sit
 * on top unchanged: this host implements the usb.h interface they use
 * (usb_control_msg, usb_interrupt_in, the time helpers), and a
 * usb_device_t is the first member of an xhci_device_t.
 *
 * All controller data structures live in pages mapped as Device memory:
 * RP1 reaches RAM over PCIe without snooping the CPU caches, and uncached
 * mappings keep the controller's view and ours the same. They are only
 * touched with aligned 32/64-bit accesses (no memcpy/memset).
 *
 * The controller reaches RAM through a bus window, not at CPU physical
 * addresses: every "_phys" field below is a bus (DMA) address, CPU
 * physical + xhci_dma_offset (Pi 5: RP1 -> PCIe inbound window at
 * 0x10_00000000; 0 for a controller that sees physical memory as is).
 */

#define XHCI_MAX_CONTROLLERS 2
#define XHCI_MAX_SLOTS		 16
#define XHCI_MAX_PORTS		 8
#define XHCI_MAX_DEVICES	 16
#define XHCI_EP_COUNT		 32 /* device context index 0..31 */

typedef struct {
	volatile xhci_trb_t* trbs;
	uint64_t phys;
	uint32_t enqueue;
	uint32_t cycle;
} xhci_ring_t;

typedef struct {
	xhci_ring_t ring;
	/* interrupt/bulk IN data buffer (one max packet) */
	volatile uint8_t* buf;
	uint64_t buf_phys;
	uint16_t mps;
	uint8_t configured;
	/* one Normal TRB in flight on an IN endpoint */
	uint8_t pending;
	/* latest transfer event for this endpoint */
	volatile uint8_t done;
	uint8_t cc;
	uint32_t residual;
	/* the TRB the latest event is about (bus address): which TRB of a
	 * multi-TRB bulk TD ended short */
	uint64_t evt_trb;
	/* short packet seen on a control data stage */
	uint8_t short_seen;
	uint32_t short_residual;
	/* a streaming endpoint (usb_stream_open): its events go there */
	struct usb_stream* stream;
} xhci_ep_t;

struct xhci_hc;

/* where a device sits in the tree: what its slot context needs */
typedef struct {
	uint32_t route;		/* route string: hub port per tier below the root port */
	uint8_t root_port;	/* root hub port the tree hangs off */
	uint8_t depth;		/* hubs between it and the root port */
	uint8_t tt_slot;	/* low/full speed behind a high speed hub: that hub's slot */
	uint8_t tt_port;	/* ... and its port the device's branch is on */
	usb_device_t* parent; /* the hub it is on, NULL on a root port */
	uint8_t parent_port;
} xhci_route_t;

typedef struct {
	usb_device_t udev; /* first: the class drivers hold &udev */
	struct xhci_hc* hc;
	uint8_t slot;
	uint8_t root_port;
	uint8_t xspeed;
	xhci_route_t route;
	uint8_t hub_ports;	/* a hub: its downstream ports (xhci_hub_update) */
	volatile uint8_t* in_ctx;
	uint64_t in_ctx_phys;
	volatile uint8_t* out_ctx;
	uint64_t out_ctx_phys;
	volatile uint8_t* ctrl_buf; /* 4 KiB, control transfer data */
	uint64_t ctrl_buf_phys;
	uint8_t max_dci;
	xhci_ep_t ep[XHCI_EP_COUNT];
} xhci_device_t;

typedef struct xhci_hc {
	int index;
	/* isochronous scheduling threshold (HCSPARAMS2 IST): how far ahead of
	 * its frame an isochronous TD must already be on the ring */
	uint32_t ist_us;
	volatile uint8_t* base;
	volatile uint8_t* op;
	volatile uint8_t* rt;
	volatile uint32_t* db;
	uint32_t max_slots;
	uint32_t max_ports;
	uint32_t ctx_size;
	volatile uint64_t* dcbaa;
	uint64_t dcbaa_phys;
	xhci_ring_t cmd;
	volatile xhci_trb_t* evt;
	uint64_t evt_phys;
	uint32_t evt_dequeue;
	uint32_t evt_cycle;
	/* port n (1 based) is a USB 3 port */
	uint8_t port_usb3[XHCI_MAX_PORTS + 1];
	/* last command completion */
	volatile uint8_t cmd_done;
	uint8_t cmd_cc;
	uint8_t cmd_slot;
	xhci_device_t* slot_dev[XHCI_MAX_SLOTS + 1];
} xhci_hc_t;

/* bus address of CPU physical 0, set before the first controller starts */
extern uint64_t xhci_dma_offset;
/* highest CPU physical address the controller can reach (inclusive); 0 for
 * no limit. i.MX8M Plus: its DWC3s only see the first 4 GiB */
extern uint64_t xhci_dma_limit;

/* dwc3_core.cpp: per board quirks (device tree snps,* properties) */
#define DWC3_QUIRK_DIS_RXDET_INP3	(1u << 0) /* snps,dis_rxdet_inp3_quirk */
#define DWC3_QUIRK_PARKMODE_SS		(1u << 1) /* snps,parkmode-disable-ss-quirk */
#define DWC3_QUIRK_PARKMODE_HS		(1u << 2) /* snps,parkmode-disable-hs-quirk */
#define DWC3_QUIRK_PARKMODE_FSLS	(1u << 3)
#define DWC3_QUIRK_GFLADJ_LPM_SEL	(1u << 4) /* snps,gfladj-refclk-lpm-sel-quirk */
#define DWC3_QUIRK_HOST_IN_RETRY	(1u << 5) /* GUCTL.HSTINAUTORETRY, as Linux sets in host mode */

typedef struct {
	uint32_t quirks;
	/* rate of the "ref" clock: programs the reference clock period and
	 * frame length adjustment; 0 leaves them at reset */
	uint32_t ref_clk_hz;
} dwc3_config_t;

extern int dwc3_core_init(volatile uint8_t* base, int index, const dwc3_config_t* cfg);

/* xhci_hcd.cpp */
extern volatile uint8_t* xhci_alloc_page(uint64_t* phys);
extern int xhci_hc_init(xhci_hc_t* hc, volatile uint8_t* base, int index);
extern int xhci_port_reset(xhci_hc_t* hc, uint32_t port, uint8_t* xspeed);
extern xhci_device_t* xhci_address_device(xhci_hc_t* hc, const xhci_route_t* rt, uint8_t xspeed);
extern int xhci_hub_update(xhci_device_t* d, uint8_t nports, uint8_t tt_think, bool mtt);
extern int xhci_set_ep0_mps(xhci_device_t* d, uint16_t mps0);
extern int xhci_configure_endpoint(xhci_device_t* d, usb_endpoint_desc_t* ep);
extern void xhci_release_device(xhci_device_t* d);
extern uint32_t xhci_port_status(xhci_hc_t* hc, uint32_t port);
extern void xhci_port_ack(xhci_hc_t* hc, uint32_t port);
extern void xhci_process_events(xhci_hc_t* hc);
/* xhci_hcd.cpp, streaming: a transfer event for a streaming endpoint */
extern void xhci_stream_event(struct usb_stream* s, uint64_t trb, uint8_t cc, uint32_t residual);

/* xhci_enum.cpp */
extern int xhci_enumerate(xhci_hc_t* hc);

#endif
