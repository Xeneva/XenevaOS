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

#ifndef __DWC3_XHCI_HW_H__
#define __DWC3_XHCI_HW_H__

#include <stdint.h>

/*
 * xHCI 1.1 host controller registers and data structures (Intel eXtensible
 * Host Controller Interface specification, chapters 5 and 6), and the
 * Synopsys DWC3 global registers that sit above them in the same block
 * (register names as in the DWC3 databook). Offsets are from the
 * controller base.
 */

/* ---- capability registers ---- */
#define XHCI_CAPLENGTH	 0x00 /* u8 */
#define XHCI_HCIVERSION	 0x02 /* u16 */
#define XHCI_HCSPARAMS1	 0x04
#define XHCI_HCSPARAMS2	 0x08
#define XHCI_HCCPARAMS1	 0x10
#define XHCI_DBOFF		 0x14
#define XHCI_RTSOFF		 0x18

#define HCS1_MAX_SLOTS(x)	((x) & 0xFF)
#define HCS1_MAX_PORTS(x)	(((x) >> 24) & 0xFF)
#define HCS2_MAX_SCRATCH(x) ((((x) >> 21) & 0x1F) << 5 | (((x) >> 27) & 0x1F))
#define HCC1_CSZ			(1u << 2)
#define HCC1_XECP(x)		(((x) >> 16) & 0xFFFF)

/* ---- operational registers (base + CAPLENGTH) ---- */
#define XHCI_USBCMD	  0x00
#define XHCI_USBSTS	  0x04
#define XHCI_PAGESIZE 0x08
#define XHCI_DNCTRL	  0x14
#define XHCI_CRCR	  0x18 /* u64 */
#define XHCI_DCBAAP	  0x30 /* u64 */
#define XHCI_CONFIG	  0x38
#define XHCI_PORTSC(n) (0x400 + 0x10 * ((n) - 1)) /* ports are 1 based */

#define USBCMD_RS	(1u << 0)
#define USBCMD_HCRST (1u << 1)
#define USBCMD_INTE (1u << 2)
#define USBSTS_HCH	(1u << 0)
#define USBSTS_CNR	(1u << 11)

/* PORTSC */
#define PORTSC_CCS	   (1u << 0)
#define PORTSC_PED	   (1u << 1)
#define PORTSC_OCA	   (1u << 3)
#define PORTSC_PR	   (1u << 4)
#define PORTSC_PLS_MASK (0xFu << 5)
#define PORTSC_PP	   (1u << 9)
#define PORTSC_SPEED(x) (((x) >> 10) & 0xF)
#define PORTSC_PIC_MASK (3u << 14)
#define PORTSC_CSC	   (1u << 17)
#define PORTSC_PEC	   (1u << 18)
#define PORTSC_WRC	   (1u << 19)
#define PORTSC_OCC	   (1u << 20)
#define PORTSC_PRC	   (1u << 21)
#define PORTSC_PLC	   (1u << 22)
#define PORTSC_CEC	   (1u << 23)
#define PORTSC_CAS	   (1u << 24)
#define PORTSC_WAKE_MASK (7u << 25)
#define PORTSC_DR	   (1u << 30)
#define PORTSC_WPR	   (1u << 31)
#define PORTSC_CHANGE_MASK (PORTSC_CSC | PORTSC_PEC | PORTSC_WRC | PORTSC_OCC | \
							PORTSC_PRC | PORTSC_PLC | PORTSC_CEC)
/* bits that keep their value when written back: everything else is either
 * read only, write 1 to clear (the change bits, PED) or an action */
#define PORTSC_PRESERVE (PORTSC_PLS_MASK | PORTSC_PP | PORTSC_PIC_MASK | PORTSC_WAKE_MASK)

/* xHCI port speed ids (protocol speed id defaults) */
#define XHCI_SPEED_FULL	 1
#define XHCI_SPEED_LOW	 2
#define XHCI_SPEED_HIGH	 3
#define XHCI_SPEED_SUPER 4

/* ---- runtime registers (base + RTSOFF), interrupter 0 ---- */
#define XHCI_IR0		 0x20
#define XHCI_IMAN		 0x00
#define XHCI_IMOD		 0x04
#define XHCI_ERSTSZ		 0x08
#define XHCI_ERSTBA		 0x10 /* u64 */
#define XHCI_ERDP		 0x18 /* u64 */
#define ERDP_EHB		 (1ull << 3)

/* ---- extended capabilities ---- */
#define XECP_ID(x)	 ((x) & 0xFF)
#define XECP_NEXT(x) (((x) >> 8) & 0xFF)
#define XECP_SUPPORTED_PROTOCOL 2

/* ---- TRBs (16 bytes) ---- */
typedef struct {
	uint64_t param;
	uint32_t status;
	uint32_t control;
} xhci_trb_t;

#define TRB_CYCLE		(1u << 0)
#define TRB_TC			(1u << 1) /* link TRB: toggle cycle */
#define TRB_ISP			(1u << 2)
#define TRB_CH			(1u << 4) /* chain: the TD goes on in the next TRB */
#define TRB_IOC			(1u << 5)
/* Normal TRB status: packets still to come in the TD after this TRB */
#define TRB_TD_SIZE(n)	((uint32_t)((n) > 31 ? 31 : (n)) << 17)
#define TRB_IDT			(1u << 6)
#define TRB_BSR			(1u << 9)
#define TRB_TYPE(t)		((uint32_t)(t) << 10)
#define TRB_GET_TYPE(c) (((c) >> 10) & 0x3F)
#define TRB_DIR_IN		(1u << 16)
/* isoch TRB: transfer burst count, last burst packet count, start ASAP */
#define TRB_TBC(n)		((uint32_t)(n) << 7)
#define TRB_TLBPC(n)	((uint32_t)(n) << 16)
#define TRB_SIA			(1u << 31)
#define TRB_TRT(t)		((uint32_t)(t) << 16) /* setup stage transfer type */
#define TRB_EP(e)		((uint32_t)(e) << 16)
#define TRB_SLOT(s)		((uint32_t)(s) << 24)
#define TRB_GET_SLOT(c) (((c) >> 24) & 0xFF)
#define TRB_GET_EP(c)	(((c) >> 16) & 0x1F)

#define TRT_NO_DATA 0
#define TRT_OUT		2
#define TRT_IN		3

/* TRB types */
#define TRB_NORMAL			1
#define TRB_SETUP			2
#define TRB_DATA			3
#define TRB_STATUS			4
#define TRB_LINK			6
#define TRB_NOOP_XFER		8 /* No Op on a transfer ring */
#define TRB_ENABLE_SLOT		9
#define TRB_DISABLE_SLOT	10
#define TRB_ADDRESS_DEVICE	11
#define TRB_CONFIGURE_EP	12
#define TRB_EVALUATE_CTX	13
#define TRB_RESET_EP		14
#define TRB_STOP_EP			15
#define TRB_SET_TR_DEQUEUE	16
#define TRB_ISOCH			5
#define TRB_EV_TRANSFER		32
#define TRB_EV_COMMAND		33
#define TRB_EV_PORT_STATUS	34

/* completion codes */
#define CC_SUCCESS	  1
#define CC_DATA_BUF	  2
#define CC_BABBLE	  3
#define CC_TRANSACTION 4
#define CC_TRB		  5
#define CC_STALL	  6
#define CC_SHORT_PACKET 13
#define CC_RING_UNDERRUN 14
#define CC_RING_OVERRUN 15
#define CC_MISSED_SERVICE 23
#define CC_GET(s)	  (((s) >> 24) & 0xFF)
#define TRB_RESIDUAL(s) ((s) & 0xFFFFFF)

/* ring size in TRBs: one 4 KiB page, the last one is the link TRB */
#define XHCI_RING_TRBS 256

/* ---- contexts (32 or 64 bytes each, HCCPARAMS1.CSZ) ---- */
/* slot context dword 0 */
#define SLOT_ROUTE(r)	 ((uint32_t)(r) & 0xFFFFF) /* hub port per tier, 4 bits each */
#define SLOT_SPEED(s)	 ((uint32_t)(s) << 20)
#define SLOT_MTT		 (1u << 25) /* a hub with one TT per port */
#define SLOT_HUB		 (1u << 26)
#define SLOT_ENTRIES(n)	 ((uint32_t)(n) << 27)
/* slot context dword 1 */
#define SLOT_ROOT_PORT(p) ((uint32_t)(p) << 16)
#define SLOT_NUM_PORTS(n) ((uint32_t)(n) << 24) /* hubs */
/* slot context dword 2: the high speed hub whose transaction translator
 * carries a low/full speed device's traffic, and the TT think time of a
 * high speed hub (in units of 8 FS bit times, minus one) */
#define SLOT_TT_SLOT(s)	 ((uint32_t)(s))
#define SLOT_TT_PORT(p)	 ((uint32_t)(p) << 8)
#define SLOT_TT_TIME(t)	 ((uint32_t)(t) << 16)

/* endpoint context dword 0 */
#define EP_INTERVAL(i)	((uint32_t)(i) << 16)
#define EP_MULT(m)		((uint32_t)(m) << 8) /* SuperSpeed isochronous */
#define EP_ESIT_HI(l)	(((uint32_t)(l) >> 16) << 24)
/* endpoint context dword 1 */
#define EP_CERR(c)		((uint32_t)(c) << 1)
#define EP_TYPE(t)		((uint32_t)(t) << 3)
#define EP_MAX_BURST(b) ((uint32_t)(b) << 8)
#define EP_MPS(m)		((uint32_t)(m) << 16)
/* endpoint context dword 4 */
#define EP_AVG_TRB(l)	((uint32_t)(l))
#define EP_MAX_ESIT(l)	((uint32_t)(l) << 16)

#define EP_TYPE_ISOC_OUT 1
#define EP_TYPE_ISOC_IN	 5
#define EP_TYPE_BULK_OUT 2
#define EP_TYPE_INT_OUT	 3
#define EP_TYPE_CONTROL	 4
#define EP_TYPE_BULK_IN	 6
#define EP_TYPE_INT_IN	 7

/* ---- DWC3 global registers (same block, from 0xc100) ---- */
#define DWC3_GSBUSCFG0	   0xC100
#define DWC3_GCTL		   0xC110
#define DWC3_GSNPSID	   0xC120
#define DWC3_GUCTL1		   0xC11C
#define DWC3_GUCTL		   0xC12C
#define DWC3_GFLADJ		   0xC630
#define DWC3_GUSB2PHYCFG0  0xC200
#define DWC3_GUSB3PIPECTL0 0xC2C0

#define GCTL_DSBLCLKGTNG	(1u << 0)
#define GCTL_CORESOFTRESET	(1u << 11)
#define GCTL_PRTCAPDIR_MASK (3u << 12)
#define GCTL_PRTCAPDIR_HOST (1u << 12)
#define GUSB2PHYCFG_PHYSOFTRST (1u << 31)
#define GUSB2PHYCFG_SUSPHY	   (1u << 6)
#define GUSB3PIPECTL_PHYSOFTRST (1u << 31)
#define GUSB3PIPECTL_DISRXDETINP3 (1u << 28)
#define GUSB3PIPECTL_SUSPHY	   (1u << 17)
#define GUCTL1_PARKMODE_DISABLE_SS	 (1u << 17)
#define GUCTL1_PARKMODE_DISABLE_HS	 (1u << 16)
#define GUCTL1_PARKMODE_DISABLE_FSLS (1u << 15)
#define GUCTL_REFCLKPER_SHIFT		 22 /* reference clock period, ns */
#define GUCTL_REFCLKPER_MASK		 (0x3FFu << 22)
#define GUCTL_HSTINAUTORETRY		 (1u << 14)
#define GFLADJ_240MHZDECR_PLS1		 (1u << 31)
#define GFLADJ_240MHZDECR_SHIFT		 24
#define GFLADJ_240MHZDECR_MASK		 (0x7Fu << 24)
#define GFLADJ_REFCLK_LPM_SEL		 (1u << 23)
#define GFLADJ_REFCLK_FLADJ_SHIFT	 8
#define GFLADJ_REFCLK_FLADJ_MASK	 (0x3FFFu << 8)

/* GSNPSID: product id in the top half */
#define DWC3_ID_USB3 0x5533
#define DWC3_ID_USB31 0x3331
#define DWC3_ID_USB32 0x3332

#endif
