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
#include <string.h>
#include <Sync/bkl.h>
#include "dwc2_hw.h"
#include "usb.h"
#include <bordoisila_io.h>

/*
 * DWC2 host controller, polled, buffer DMA, one host channel.
 *
 * Written from the Synopsys DWC_otg programming model (core soft reset,
 * host-mode programming, host channel transfers in buffer DMA mode), the
 * USB 2.0 specification (split transactions, 11.14 and 11.17-11.18) and
 * the BCM2835 ARM Peripherals manual. Register usage and timings were
 * cross-checked against the Linux dwc2 and U-Boot dwc2 drivers; no code
 * is taken from them.
 *
 * No DWC2 interrupt is used: GAHBCFG.GLBL_INTR_EN stays 0 and completion
 * is detected by polling HCINT.CHHLTD.
 *
 * Channel 0 carries control, interrupt and bulk transfers for everyone
 * (the HID poll thread, and a process starting a camera), one transfer
 * at a time. Channels 1 and 2 stream isochronous IN for a camera, driven
 * by the process that reads it (usb_stream_*).
 */

#define DWC2_CH 0
#define DWC2_DMA_SIZE 4096
/* FIFO split (in 32-bit words) used on the BCM2835/7 controller, whose
 * GHWCFG3 reports a 4080/4096 word FIFO: 774 RX, 256 non-periodic TX,
 * 512 periodic TX */
#define DWC2_RX_FIFO	774u
#define DWC2_NPTX_FIFO	256u
#define DWC2_PTX_FIFO	512u
#define DWC2_PKT_MAX	511u /* bcm max_packet_count */

static volatile uint8_t* dwc2_regs;
/* how long a channel may run before it is forced to halt: control
 * transfers can be slow during setup, a periodic (interrupt) transaction
 * completes or NAKs within its (micro)frame */
#define DWC2_HALT_TIMEOUT_CTRL_US 100000
#define DWC2_HALT_TIMEOUT_INTR_US 5000
/* DMA mode retries a non-split bulk NAK in hardware: a poll stops it after
 * this window and treats the halt as "no data" */
#define DWC2_HALT_TIMEOUT_BULK_US 200
static uint64_t dwc2_halt_timeout_us = DWC2_HALT_TIMEOUT_CTRL_US;
static bool dwc2_halt_is_nak;
static uint64_t dwc2_dma_phys;
static uint8_t* dwc2_dma;
static uint32_t dwc2_num_channels;

/* ------------------------------------------------------------------ */

static inline uint32_t rd(uint32_t off) {
	return bordoisila_rd32(dwc2_regs, off);
}

static inline void wr(uint32_t off, uint32_t val) {
	bordoisila_wr32_sync(dwc2_regs, off, val);
}

uint64_t dwc2_now_us() {
	return bordoisila_now_us();
}

/* a preempted kernel thread resumes holding the BKL: never spin on the
 * controller with it, every syscall in the system waits on it */
static inline void dwc2_drop_bkl() {
	if (dwc2_sleep_hook)
		AuBKLReleaseAll();
}

void dwc2_delay_us(uint64_t us) {
	uint64_t start = dwc2_now_us();
	while (dwc2_now_us() - start < us)
		dwc2_drop_bkl();
}

/* set by the poll thread: delays on it sleep instead of spinning */
void (*dwc2_sleep_hook)(uint64_t ms);

void dwc2_delay_ms(uint64_t ms) {
	if (dwc2_sleep_hook && ms) {
		dwc2_sleep_hook(ms);
		return;
	}
	dwc2_delay_us(ms * 1000ULL);
}

/* wait until (reg & mask) is set (want_set) or clear, up to timeout_us */
static bool wait_bit(uint32_t off, uint32_t mask, bool want_set, uint64_t timeout_us) {
	uint64_t start = dwc2_now_us();
	for (;;) {
		dwc2_drop_bkl();
		bool set = (rd(off) & mask) != 0;
		if (set == want_set)
			return true;
		uint64_t waited = dwc2_now_us() - start;
		if (waited > timeout_us)
			return false;
		/* a slow device must not keep core 0 (all kernel threads and device
		 * interrupts) busy: past 1 ms the poll thread sleeps between checks */
		if (dwc2_sleep_hook && waited > 1000)
			dwc2_sleep_hook(1);
	}
}

/* DMA buffer cache maintenance: the controller reads/writes memory
 * directly through the VideoCore bus */
static void dma_clean(uint32_t len) {
	for (uint64_t va = (uint64_t)dwc2_dma; va < (uint64_t)dwc2_dma + len; va += 64)
		__asm__ volatile("dc cvac, %0" ::"r"(va) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static void dma_clean_inval(uint32_t len) {
	for (uint64_t va = (uint64_t)dwc2_dma; va < (uint64_t)dwc2_dma + len; va += 64)
		__asm__ volatile("dc civac, %0" ::"r"(va) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static void dma_inval(uint32_t len) {
	for (uint64_t va = (uint64_t)dwc2_dma; va < (uint64_t)dwc2_dma + len; va += 64)
		__asm__ volatile("dc ivac, %0" ::"r"(va) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/* ------------------------------------------------------------------
 * core
 * ------------------------------------------------------------------ */

/* core soft reset: AHB idle, CSFTRST self-clears, AHB idle again */
static bool dwc2_core_reset() {
	if (!wait_bit(GRSTCTL, GRSTCTL_AHBIDLE, true, 100000))
		UARTDebugOut("[dwc2]: AHB not idle before reset \r\n");
	wr(GRSTCTL, rd(GRSTCTL) | GRSTCTL_CSFTRST);
	if (!wait_bit(GRSTCTL, GRSTCTL_CSFTRST, false, 100000)) {
		UARTDebugOut("[dwc2]: core soft reset timed out \r\n");
		return false;
	}
	if (!wait_bit(GRSTCTL, GRSTCTL_AHBIDLE, true, 100000)) {
		UARTDebugOut("[dwc2]: AHB not idle after reset \r\n");
		return false;
	}
	/* settle time after the soft reset */
	dwc2_delay_ms(100);
	return true;
}

/* GRSTCTL.TXFFLSH with TXFNUM; 3 PHY clocks afterwards (1 us) */
static void dwc2_flush_tx_fifo(uint32_t num) {
	wait_bit(GRSTCTL, GRSTCTL_AHBIDLE, true, 10000);
	wr(GRSTCTL, GRSTCTL_TXFFLSH | (num << GRSTCTL_TXFNUM_SHIFT));
	if (!wait_bit(GRSTCTL, GRSTCTL_TXFFLSH, false, 10000))
		UARTDebugOut("[dwc2]: tx fifo flush timed out \r\n");
	dwc2_delay_us(1);
}

static void dwc2_flush_rx_fifo() {
	wait_bit(GRSTCTL, GRSTCTL_AHBIDLE, true, 10000);
	wr(GRSTCTL, GRSTCTL_RXFFLSH);
	if (!wait_bit(GRSTCTL, GRSTCTL_RXFFLSH, false, 10000))
		UARTDebugOut("[dwc2]: rx fifo flush timed out \r\n");
	dwc2_delay_us(1);
}

static bool dwc2_core_init() {
	uint32_t usbcfg = rd(GUSBCFG);
	usbcfg &= ~(GUSBCFG_ULPI_EXT_VBUS_DRV | GUSBCFG_TERMSELDLPULSE);
	wr(GUSBCFG, usbcfg);
	if (!dwc2_core_reset())
		return false;

	/* the BCM2837 has an internal UTMI+ PHY, 8 bit interface */
	usbcfg = rd(GUSBCFG);
	usbcfg &= ~(GUSBCFG_ULPI_UTMI_SEL | GUSBCFG_PHYIF16);
	wr(GUSBCFG, usbcfg);
	/* a PHY selection change takes effect with another soft reset */
	if (!dwc2_core_reset())
		return false;

	usbcfg = rd(GUSBCFG);
	usbcfg &= ~(GUSBCFG_ULPI_FS_LS | GUSBCFG_ULPI_CLK_SUSP_M);
	wr(GUSBCFG, usbcfg);

	/* internal DMA, BCM burst setting; global interrupt stays off */
	uint32_t hwcfg2 = rd(GHWCFG2);
	if (((hwcfg2 & GHWCFG2_ARCH_MASK) >> GHWCFG2_ARCH_SHIFT) != GHWCFG2_INT_DMA_ARCH) {
		UARTDebugOut("[dwc2]: controller has no internal DMA (GHWCFG2 %x) \r\n", hwcfg2);
		return false;
	}
	wr(GAHBCFG, GAHBCFG_BCM2835 | GAHBCFG_DMA_EN);

	/* host only: no HNP/SRP, force host mode, then wait for
	 * GINTSTS.CURMOD to report it */
	usbcfg = rd(GUSBCFG);
	usbcfg &= ~(GUSBCFG_HNPCAP | GUSBCFG_SRPCAP | GUSBCFG_FORCEDEVMODE);
	usbcfg |= GUSBCFG_FORCEHOSTMODE;
	wr(GUSBCFG, usbcfg);
	if (!wait_bit(GINTSTS, GINTSTS_CURMODE_HOST, true, 110000)) {
		UARTDebugOut("[dwc2]: core did not enter host mode \r\n");
		return false;
	}

	wr(GINTMSK, 0);
	wr(GINTSTS, 0xFFFFFFFF);
	return true;
}

static void dwc2_host_init() {
	/* restart the PHY clock */
	wr(PCGCCTL, 0);

	/* UTMI+ PHY: FS/LS PHY clock is 30/60 MHz */
	uint32_t hcfg = rd(HCFG);
	hcfg &= ~HCFG_FSLSPCLKSEL_MASK;
	hcfg |= HCFG_FSLSPCLKSEL_30_60_MHZ;
	wr(HCFG, hcfg);

	if (rd(GHWCFG2) & GHWCFG2_DYNAMIC_FIFO) {
		wr(GRXFSIZ, DWC2_RX_FIFO);
		wr(GNPTXFSIZ, (DWC2_NPTX_FIFO << 16) | DWC2_RX_FIFO);
		wr(HPTXFSIZ, (DWC2_PTX_FIFO << 16) | (DWC2_RX_FIFO + DWC2_NPTX_FIFO));
	}

	wr(GOTGCTL, rd(GOTGCTL) & ~GOTGCTL_HSTSETHNPEN);

	dwc2_flush_tx_fifo(GRSTCTL_TXFNUM_ALL);
	dwc2_flush_rx_fifo();

	/* drop leftover requests, then halt every channel so all start from
	 * a known state */
	for (uint32_t ch = 0; ch < dwc2_num_channels; ch++) {
		uint32_t hcchar = rd(HCCHAR(ch));
		hcchar &= ~(HCCHAR_CHENA | HCCHAR_EPDIR);
		hcchar |= HCCHAR_CHDIS;
		wr(HCCHAR(ch), hcchar);
	}
	for (uint32_t ch = 0; ch < dwc2_num_channels; ch++) {
		uint32_t hcchar = rd(HCCHAR(ch));
		hcchar &= ~HCCHAR_EPDIR;
		hcchar |= HCCHAR_CHENA | HCCHAR_CHDIS;
		wr(HCCHAR(ch), hcchar);
		if (!wait_bit(HCCHAR(ch), HCCHAR_CHENA, false, 10000))
			UARTDebugOut("[dwc2]: channel %d did not halt \r\n", ch);
	}
	wr(HAINTMSK, 0);
	wr(HAINT, 0xFFFFFFFF);

	/* VBUS on */
	uint32_t hprt = rd(HPRT0) & ~HPRT0_W1C_MASK;
	if (!(hprt & HPRT0_PWR))
		wr(HPRT0, hprt | HPRT0_PWR);
}

/**
 * @brief dwc2_hcd_init -- map, reset and initialize the controller
 */
int dwc2_hcd_init() {
	if (!dwc2_regs)
		dwc2_regs = (volatile uint8_t*)AuMapMMIO(DWC2_PHYS_BASE, 1);

	uint32_t snpsid = rd(GSNPSID);
	/* "OT" followed by the core version */
	if ((snpsid & 0xFFFF0000u) != 0x4F540000u) {
		UARTDebugOut("[dwc2]: no DWC2 core (GSNPSID %x) \r\n", snpsid);
		return USB_ENODEV;
	}
	dwc2_num_channels = ((rd(GHWCFG2) & GHWCFG2_NUM_HOST_CHAN_MASK) >> GHWCFG2_NUM_HOST_CHAN_SHIFT) + 1;
	UARTDebugOut("[dwc2]: core %x, %d host channels, fifo %d words \r\n", snpsid,
				 dwc2_num_channels, rd(GHWCFG3) >> GHWCFG3_DFIFO_DEPTH_SHIFT);

	if (!dwc2_dma) {
		dwc2_dma_phys = (uint64_t)AuPmmngrAllocPage(AURORA_PAGE_KERNEL);
		if (dwc2_dma_phys == PMM_INVALID_PHYS)
			return USB_EIO;
		dwc2_dma = (uint8_t*)P2V(dwc2_dma_phys);
	}

	if (!dwc2_core_init())
		return USB_EIO;
	dwc2_host_init();
	return USB_OK;
}

/* ------------------------------------------------------------------
 * root port
 * ------------------------------------------------------------------ */

uint8_t dwc2_root_port_speed() {
	return (uint8_t)((rd(HPRT0) & HPRT0_SPD_MASK) >> HPRT0_SPD_SHIFT);
}

/**
 * @brief dwc2_root_port_reset -- wait for a device, reset and enable the
 * root port (USB 2.0 timings: 100 ms connect
 * debounce, 50 ms root port reset, 10 ms reset recovery)
 * @param speed -- out, DWC2_SPEED_* of the attached device
 */
int dwc2_root_port_reset(uint8_t* speed) {
	if (!wait_bit(HPRT0, HPRT0_CONNSTS, true, 2000000)) {
		UARTDebugOut("[dwc2]: nothing connected to the root port \r\n");
		AuTextOut("[dwc2]: nothing connected to the root port \r\n");
		return USB_ENODEV;
	}
	dwc2_delay_ms(100);

	uint32_t hprt = rd(HPRT0) & ~HPRT0_W1C_MASK;
	wr(HPRT0, hprt | HPRT0_RST);
	dwc2_delay_ms(50);
	hprt = rd(HPRT0) & ~(HPRT0_W1C_MASK | HPRT0_RST);
	wr(HPRT0, hprt);
	dwc2_delay_ms(20);

	if (!wait_bit(HPRT0, HPRT0_ENA, true, 200000)) {
		UARTDebugOut("[dwc2]: root port did not enable (HPRT0 %x) \r\n", rd(HPRT0));
		AuTextOut("[dwc2]: root port did not enable (HPRT0 %x) \r\n", rd(HPRT0));
		return USB_EIO;
	}
	/* acknowledge the connect / enable change events */
	hprt = rd(HPRT0);
	wr(HPRT0, (hprt & ~HPRT0_W1C_MASK) | (hprt & (HPRT0_CONNDET | HPRT0_ENACHG | HPRT0_OVRCURRCHG)));

	*speed = dwc2_root_port_speed();
	return USB_OK;
}

/* ------------------------------------------------------------------
 * transfers: one host channel, buffer DMA, completion by CHHLTD
 * ------------------------------------------------------------------ */

static void dwc2_channel_setup(usb_device_t* dev, uint8_t ep, int in, uint8_t eptype, uint16_t mps) {
	uint32_t hcchar = ((uint32_t)dev->address << HCCHAR_DEVADDR_SHIFT) |
					  ((uint32_t)(ep & 0xF) << HCCHAR_EPNUM_SHIFT) |
					  (in ? HCCHAR_EPDIR : 0) |
					  ((uint32_t)eptype << HCCHAR_EPTYPE_SHIFT) |
					  (mps & HCCHAR_MPS_MASK);
	if (dev->speed == DWC2_SPEED_LOW)
		hcchar |= HCCHAR_LSPDDEV;
	wr(HCINT(DWC2_CH), 0x3FFF);
	wr(HCINTMSK(DWC2_CH), 0);
	wr(HCCHAR(DWC2_CH), hcchar);
	if (dev->split)
		wr(HCSPLT(DWC2_CH), HCSPLT_SPLTENA | (HCSPLT_XACTPOS_ALL << HCSPLT_XACTPOS_SHIFT) |
								((uint32_t)dev->tt_hub << HCSPLT_HUBADDR_SHIFT) |
								((uint32_t)dev->tt_port << HCSPLT_PRTADDR_SHIFT));
	else
		wr(HCSPLT(DWC2_CH), 0);
}

/* ask a running channel to halt; HCINT keeps the reason */
static void dwc2_channel_stop() {
	uint32_t hcchar = rd(HCCHAR(DWC2_CH));
	if (hcchar & HCCHAR_CHENA) {
		wr(HCCHAR(DWC2_CH), (hcchar & ~HCCHAR_EPDIR) | HCCHAR_CHDIS | HCCHAR_CHENA);
		wait_bit(HCINT(DWC2_CH), HCINT_CHHLTD, true, 10000);
	}
}

/* stop a channel that never halted by itself */
static void dwc2_channel_halt() {
	dwc2_channel_stop();
	wr(HCINT(DWC2_CH), 0x3FFF);
}

/* wait for the channel to halt and classify why it did */
static int dwc2_channel_wait(uint32_t* remaining, uint8_t* pid) {
	bool forced = false;
	if (!wait_bit(HCINT(DWC2_CH), HCINT_CHHLTD, true, dwc2_halt_timeout_us)) {
		if (!dwc2_halt_is_nak) {
			dwc2_channel_halt();
			return USB_ETIME;
		}
		/* a packet may have landed while halting: classify, don't drop it */
		dwc2_channel_stop();
		forced = true;
	}
	uint32_t hcint = rd(HCINT(DWC2_CH));
	uint32_t hctsiz = rd(HCTSIZ(DWC2_CH));
	*remaining = hctsiz & HCTSIZ_XFERSIZE_MASK;
	*pid = (uint8_t)((hctsiz & HCTSIZ_PID_MASK) >> HCTSIZ_PID_SHIFT);
	if (hcint & HCINT_XFERCOMPL)
		return USB_OK;
	if (forced || (hcint & (HCINT_NAK | HCINT_FRMOVRUN)))
		return USB_EAGAIN;
	if (hcint & HCINT_STALL)
		return USB_ESTALL;
	/* CRC/timeout/toggle trouble: Linux dwc2 retries these (error_count < 3) */
	if (hcint & (HCINT_XACTERR | HCINT_DATATGLERR))
		return USB_EPROTO;
	return USB_EIO;
}

/* last transaction, for diagnostics (dwc2_last_error) */
static uint32_t dwc2_dbg_hcint;
static char dwc2_dbg_phase = 'N'; /* N: no split, S: start split, C: complete split */
static const char* dwc2_dbg_stage = "-";

/* the transactions of the current control transfer, repeats folded:
 * stage (U setup, I/O data, i/o status), phase, HCINT */
typedef struct {
	char stage;
	char phase;
	uint16_t hcint;
	uint16_t count;
} dwc2_trace_t;
#define DWC2_TRACE_MAX 24
static dwc2_trace_t dwc2_trace[DWC2_TRACE_MAX];
static uint32_t dwc2_trace_n;
static bool dwc2_trace_on;
static char dwc2_trace_stage = '-';

static void dwc2_trace_add(uint32_t hcint) {
	if (!dwc2_trace_on)
		return;
	if (dwc2_trace_n) {
		dwc2_trace_t* l = &dwc2_trace[(dwc2_trace_n - 1) % DWC2_TRACE_MAX];
		if (l->stage == dwc2_trace_stage && l->phase == dwc2_dbg_phase &&
			l->hcint == (uint16_t)hcint) {
			if (l->count < 0xFFFF)
				l->count++;
			return;
		}
	}
	dwc2_trace_t* e = &dwc2_trace[dwc2_trace_n % DWC2_TRACE_MAX];
	e->stage = dwc2_trace_stage;
	e->phase = dwc2_dbg_phase;
	e->hcint = (uint16_t)hcint;
	e->count = 1;
	dwc2_trace_n++;
}

/* copy_max: at most this many received bytes go to buffer (IN) */
static int dwc2_channel_run(uint8_t* pid, int in, uint8_t* buffer, uint32_t num_packets,
						  uint32_t xfer_len, uint32_t* actual, int odd_frame, uint32_t copy_max) {
	wr(HCTSIZ(DWC2_CH), (xfer_len & HCTSIZ_XFERSIZE_MASK) |
							(num_packets << HCTSIZ_PKTCNT_SHIFT) |
							((uint32_t)*pid << HCTSIZ_PID_SHIFT));
	uint32_t span = (xfer_len + 63) & ~63u;
	if (xfer_len) {
		if (in) {
			dma_clean_inval(span);
		} else {
			memcpy(dwc2_dma, buffer, xfer_len);
			dma_clean(span);
		}
	}
	wr(HCDMA(DWC2_CH), (uint32_t)dwc2_dma_phys | DWC2_BUS_ALIAS);
	wr(HCINT(DWC2_CH), 0x3FFF);

	uint32_t hcchar = rd(HCCHAR(DWC2_CH));
	hcchar &= ~(HCCHAR_MULTICNT_MASK | HCCHAR_CHENA | HCCHAR_CHDIS | HCCHAR_ODDFRM);
	hcchar |= (1u << HCCHAR_MULTICNT_SHIFT) | (odd_frame ? HCCHAR_ODDFRM : 0) | HCCHAR_CHENA;
	wr(HCCHAR(DWC2_CH), hcchar);

	uint32_t remaining = 0;
	int ret = dwc2_channel_wait(&remaining, pid);
	dwc2_dbg_hcint = rd(HCINT(DWC2_CH));
	dwc2_trace_add(dwc2_dbg_hcint);
	if (ret != USB_OK && ret != USB_EAGAIN) {
		*actual = 0;
		return ret;
	}
	if (in && xfer_len) {
		uint32_t got = remaining <= xfer_len ? xfer_len - remaining : 0;
		dma_inval(span);
		memcpy(buffer, dwc2_dma, got < copy_max ? got : copy_max);
		*actual = got;
	} else {
		*actual = (ret == USB_OK) ? xfer_len : 0;
	}
	return ret;
}

/*
 * dwc2_split_xfer -- a stage on a full/low speed endpoint behind a high
 * speed hub, one packet at a time: a start split the TT ACKs, then
 * complete splits until the outcome comes back (NYET: not yet).
 *
 * Programmed as Linux dwc2_hc_start_transfer does it:
 * - an IN split, start or complete, asks for one max packet, also for a
 *   zero length status stage (the received bytes are what counts);
 * - a complete split OUT has transfer size 0, its data went with the start
 *   split;
 * - both halves start from the same PID; the toggle is taken from the
 *   channel only when the complete split finished (save_data_toggle).
 */
/* how long a split control stage keeps re-sending on NAK / NYET before
 * handing back to ctrl_stage (whose overall limit is USB_CTRL_TIMEOUT_US),
 * and how long any non-periodic complete split may answer NYET */
static uint32_t dwc2_status_toggle_quirks;
#define DWC2_SPLIT_RETRY_US 1000000
#define DWC2_SPLIT_NYET_US	100000

static int dwc2_split_xfer(uint8_t ep, int in, uint8_t eptype, uint16_t mps, uint8_t* pid,
						   uint8_t* buffer, uint32_t len, uint32_t* done_out) {
	(void)ep;
	bool periodic = (eptype == DWC2_EP_INTR || eptype == DWC2_EP_ISOC);
	/* Linux dwc2_hc_nak_intr: a NAKed control stage is restarted at once
	 * and never delayed, "if we delay them we risk confusing the device
	 * and cause it issue STALL". A bulk or interrupt poll that NAKs just
	 * has no data. */
	bool retry_nak = (eptype == DWC2_EP_CONTROL);
	uint32_t hcsplt = rd(HCSPLT(DWC2_CH)) & ~HCSPLT_COMPSPLT;
	uint64_t start = dwc2_now_us();
	uint32_t done = 0;
	int ret = USB_OK;
	do {
		uint32_t pkt = len - done;
		if (pkt > mps)
			pkt = mps;
		uint32_t actual = 0;
		uint8_t xpid = *pid;
		for (;;) {
			/* start split */
			xpid = *pid;
			dwc2_dbg_phase = 'S';
			wr(HCSPLT(DWC2_CH), hcsplt);
			int odd = (eptype == DWC2_EP_INTR && !(rd(HFNUM) & 1)) ? 1 : 0;
			ret = dwc2_channel_run(&xpid, in, buffer + done, 1, in ? mps : pkt, &actual, odd, 0);
			if (!(dwc2_dbg_hcint & HCINT_ACK)) {
				if (ret == USB_OK)
					ret = USB_EIO;
				/* NAK on the start split: the TT has no free buffer */
				if (ret == USB_EAGAIN && retry_nak && dwc2_now_us() - start < DWC2_SPLIT_RETRY_US) {
					dwc2_drop_bkl();
					continue;
				}
				break;
			}
			uint32_t ssplit_frame = rd(HFNUM) & HFNUM_MAX_FRNUM;

			/* complete split; Linux dwc2_hc_nyet_intr: "re-do the CSPLIT
			 * immediately on non-periodic", periodic ones end by Y+3 */
			dwc2_dbg_phase = 'C';
			wr(HCSPLT(DWC2_CH), hcsplt | HCSPLT_COMPSPLT);
			for (;;) {
				xpid = *pid;
				odd = (eptype == DWC2_EP_INTR && !(rd(HFNUM) & 1)) ? 1 : 0;
				ret = dwc2_channel_run(&xpid, in, buffer + done, 1, in ? mps : 0, &actual, odd,
									   in ? len - done : 0);
				if (!(dwc2_dbg_hcint & HCINT_NYET))
					break;
				if (periodic) {
					uint32_t frame = rd(HFNUM) & HFNUM_MAX_FRNUM;
					if (((frame - ssplit_frame) & HFNUM_MAX_FRNUM) > 4) {
						ret = USB_EAGAIN;
						break;
					}
				} else if (dwc2_now_us() - start > DWC2_SPLIT_NYET_US + DWC2_SPLIT_RETRY_US) {
					ret = USB_ETIME; /* the TT never finished: CLEAR_TT_BUFFER follows */
					break;
				}
				dwc2_drop_bkl();
			}
			/* A control status IN (no data) whose zero length packet came back
			 * with the wrong toggle: the TT relays only a packet it already
			 * ACKed on the full speed side, so for the device the request is
			 * over (after SET_ADDRESS it is already at its new address) and a
			 * retry can only fail. There is no data the toggle could protect:
			 * take the status stage as done. Seen with the M-Audio Keystation
			 * Mini 32 MK3 behind the Pi 3B+ hub (HCINT 0x402). */
			if (ret == USB_EPROTO && in && len == 0 && eptype == DWC2_EP_CONTROL &&
				(dwc2_dbg_hcint & HCINT_DATATGLERR) &&
				!(dwc2_dbg_hcint & (HCINT_XACTERR | HCINT_STALL | HCINT_BBLERR))) {
				if (dwc2_status_toggle_quirks++ < 4) {
					UARTDebugOut("[dwc2]: status stage toggle error, taken as done \r\n");
					AuTextOut("[dwc2]: status stage toggle error, taken as done \r\n");
				}
				ret = USB_OK;
				actual = 0;
				break;
			}
			/* NAK on the complete split: the device NAKed, start over */
			if (ret == USB_EAGAIN && retry_nak && (dwc2_dbg_hcint & HCINT_NAK) &&
				dwc2_now_us() - start < DWC2_SPLIT_RETRY_US) {
				dwc2_drop_bkl();
				continue;
			}
			break;
		}
		if (ret != USB_OK)
			break;
		*pid = xpid;
		if (in) {
			done += actual < len - done ? actual : len - done;
			if (actual < mps)
				break; /* short packet: the stage is over */
		} else {
			done += pkt;
		}
	} while (done < len);
	wr(HCSPLT(DWC2_CH), hcsplt);
	*done_out = done;
	return ret;
}

/*
 * dwc2_endpoint_xfer -- one stage of a transfer on one endpoint; split
 * devices go through dwc2_split_xfer.
 */
static int dwc2_endpoint_xfer(usb_device_t* dev, uint8_t ep, int in, uint8_t eptype, uint16_t mps,
					 uint8_t* pid, uint8_t* buffer, uint32_t len, uint32_t* done_out) {
	uint32_t max_xfer = DWC2_PKT_MAX * mps;
	if (max_xfer > DWC2_DMA_SIZE)
		max_xfer = DWC2_DMA_SIZE;
	uint32_t num_packets = max_xfer / mps;
	max_xfer = num_packets * mps;

	dwc2_channel_setup(dev, ep, in, eptype, mps);
	/* only a non-split bulk IN is retried by the core; a split one halts on
	 * its own, and stopping its CSPLIT would strand data in the hub's TT */
	dwc2_halt_is_nak = (eptype == DWC2_EP_BULK && in && !dev->split);
	if (dwc2_halt_is_nak)
		dwc2_halt_timeout_us = DWC2_HALT_TIMEOUT_BULK_US;
	else if (eptype == DWC2_EP_INTR || (eptype == DWC2_EP_BULK && dev->split))
		dwc2_halt_timeout_us = DWC2_HALT_TIMEOUT_INTR_US;
	else
		dwc2_halt_timeout_us = DWC2_HALT_TIMEOUT_CTRL_US;
	uint32_t done = 0;
	int ret = USB_OK;
	if (dev->split) {
		ret = dwc2_split_xfer(ep, in, eptype, mps, pid, buffer, len, &done);
		wr(HCINTMSK(DWC2_CH), 0);
		wr(HCINT(DWC2_CH), 0xFFFFFFFF);
		*done_out = done;
		return ret;
	}
	dwc2_dbg_phase = 'N';
	bool stop = false;
	do {
		uint32_t xfer_len = len - done;
		if (xfer_len > max_xfer)
			xfer_len = max_xfer;
		else if (xfer_len > mps)
			num_packets = (xfer_len + mps - 1) / mps;
		else
			num_packets = 1;

		int odd_frame = 0;
		if (eptype == DWC2_EP_INTR && !(rd(HFNUM) & 1))
			odd_frame = 1;

		uint32_t actual = 0;
		ret = dwc2_channel_run(pid, in, buffer + done, num_packets, xfer_len, &actual, odd_frame,
							   xfer_len);
		if (ret != USB_OK)
			break;
		if (actual < xfer_len)
			stop = true;
		done += actual;
	} while (done < len && !stop);

	wr(HCINTMSK(DWC2_CH), 0);
	wr(HCINT(DWC2_CH), 0xFFFFFFFF);
	*done_out = done;
	return ret;
}

/* channel 0: one transfer at a time, a waiter sleeps */
static volatile int dwc2_ch0_lock;

static void dwc2_ch0_acquire() {
	while (__atomic_exchange_n(&dwc2_ch0_lock, 1, __ATOMIC_ACQUIRE))
		dwc2_delay_ms(1);
}

static void dwc2_ch0_release() {
	__atomic_store_n(&dwc2_ch0_lock, 0, __ATOMIC_RELEASE);
}

#define USB_XACT_TRIES 3

/* NAKs on a control stage are retried for this long */
#define USB_CTRL_TIMEOUT_US 1000000

/*
 * ctrl_stage -- run one control stage to completion. A NAK leaves *pid at
 * the toggle the hardware reached, and the stage resumes after the bytes
 * already moved
 */
static int ctrl_stage(usb_device_t* dev, int in, uint8_t* pid, uint8_t* buf, uint32_t len,
					  uint32_t* total) {
	uint64_t start = dwc2_now_us();
	uint32_t acc = 0;
	int errors = 0;
	for (;;) {
		uint32_t done = 0;
		int ret = dwc2_endpoint_xfer(dev, 0, in, DWC2_EP_CONTROL, dev->mps0, pid, buf + acc, len - acc, &done);
		acc += done;
		if (done)
			errors = 0;
		/* a transaction error is retried up to 3 times in a row (Linux
		 * dwc2_hc_xacterr_intr); the TT restarts on a fresh start split */
		if (ret == USB_EPROTO && ++errors < USB_XACT_TRIES) {
			dwc2_delay_us(5 * 125);
			continue;
		}
		if (ret != USB_EAGAIN) {
			*total = acc;
			return ret;
		}
		uint64_t waited = dwc2_now_us() - start;
		if (waited > USB_CTRL_TIMEOUT_US) {
			*total = acc;
			return USB_ETIME;
		}
		if (dwc2_sleep_hook && waited > 2000)
			dwc2_sleep_hook(1);
		else
			dwc2_delay_us(100);
	}
}

/**
 * @brief usb_control_msg -- SETUP, optional DATA, STATUS (USB 2.0 8.5.3)
 * @return bytes moved in the data stage, or a negative error
 */
static int dwc2_control_msg(usb_device_t* dev, uint8_t request_type, uint8_t request,
							uint16_t value, uint16_t index, void* data, uint16_t length) {
	usb_setup_t setup;
	setup.bmRequestType = request_type;
	setup.bRequest = request;
	setup.wValue = value;
	setup.wIndex = index;
	setup.wLength = length;

	uint32_t done = 0;
	uint8_t pid = DWC2_PID_SETUP;
	dwc2_dbg_stage = "setup";
	dwc2_trace_stage = 'U';
	int ret = ctrl_stage(dev, 0, &pid, (uint8_t*)&setup, sizeof(setup), &done);
	if (ret != USB_OK)
		return ret;

	uint32_t moved = 0;
	int status_in = 1; /* no data stage: the status stage is IN */
	if (length && data) {
		int in = (request_type & USB_DIR_IN) != 0;
		pid = DWC2_PID_DATA1;
		dwc2_dbg_stage = in ? "data in" : "data out";
		dwc2_trace_stage = in ? 'I' : 'O';
		ret = ctrl_stage(dev, in, &pid, (uint8_t*)data, length, &moved);
		if (ret != USB_OK)
			return ret;
		status_in = !in;
	}

	pid = DWC2_PID_DATA1;
	dwc2_dbg_stage = status_in ? "status in" : "status out";
	dwc2_trace_stage = status_in ? 'i' : 'o';
	ret = ctrl_stage(dev, status_in, &pid, (uint8_t*)&setup, 0, &done);
	if (ret != USB_OK)
		return ret;
	return (int)moved;
}

/*
 * dwc2_clear_tt -- a split control or bulk transfer failed (anything but a
 * STALL): the hub's transaction translator may still hold that half done
 * transaction in one of its few non-periodic buffers, and with them full
 * it NAKs every start split. CLEAR_TT_BUFFER (USB 2.0 11.24.2.3) to the
 * high speed hub frees it, as Linux dwc2_hc_handle_tt_clear does. Called
 * with channel 0 held.
 */
#define USB_REQ_CLEAR_TT_BUFFER 8

static void dwc2_clear_tt(usb_device_t* dev, uint8_t ep, uint8_t eptype, int in) {
	usb_device_t* hub = dev->parent;
	while (hub && hub->address != dev->tt_hub)
		hub = hub->parent;
	if (!hub)
		return;
	uint16_t devinfo = (uint16_t)((ep & 0xF) | ((uint16_t)dev->address << 4) |
								  ((uint16_t)eptype << 11) | (in ? 0x8000 : 0));
	/* wIndex: TT port, 1 on a single TT hub (multi TT is never selected) */
	dwc2_control_msg(hub, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_OTHER, USB_REQ_CLEAR_TT_BUFFER,
					 devinfo, 1, NULL, 0);
}

void dwc2_last_error(const char** stage, char* phase, uint32_t* hcint) {
	*stage = dwc2_dbg_stage;
	*phase = dwc2_dbg_phase;
	*hcint = dwc2_dbg_hcint;
}

/* last transactions of the last control transfer as text:
 * "<stage><phase>:<hcint hex>[x<count>] ..." */
void dwc2_last_trace(char* out, int len) {
	static const char hex[] = "0123456789abcdef";
	int n = 0;
	uint32_t count = dwc2_trace_n < DWC2_TRACE_MAX ? dwc2_trace_n : DWC2_TRACE_MAX;
	for (uint32_t k = dwc2_trace_n - count; k < dwc2_trace_n && n < len - 16; k++) {
		dwc2_trace_t* e = &dwc2_trace[k % DWC2_TRACE_MAX];
		out[n++] = e->stage;
		out[n++] = e->phase;
		out[n++] = ':';
		bool lead = true;
		for (int sh = 12; sh >= 0; sh -= 4) {
			int d = (e->hcint >> sh) & 0xF;
			if (d || !lead || sh == 0) {
				out[n++] = hex[d];
				lead = false;
			}
		}
		if (e->count > 1) {
			out[n++] = 'x';
			char tmp[6];
			int t = 0;
			for (uint32_t c = e->count; c && t < 5; c /= 10)
				tmp[t++] = (char)('0' + c % 10);
			while (t)
				out[n++] = tmp[--t];
		}
		out[n++] = ' ';
	}
	out[n] = 0;
}

int usb_control_msg(usb_device_t* dev, uint8_t request_type, uint8_t request, uint16_t value,
					uint16_t index, void* data, uint16_t length) {
	dwc2_ch0_acquire();
	dwc2_trace_n = 0;
	dwc2_trace_on = true;
	int ret = dwc2_control_msg(dev, request_type, request, value, index, data, length);
	dwc2_trace_on = false;
	/* the failing stage, before CLEAR_TT_BUFFER overwrites it */
	const char* fstage = dwc2_dbg_stage;
	char fphase = dwc2_dbg_phase;
	uint32_t fhcint = dwc2_dbg_hcint;
	if (ret < 0 && ret != USB_ESTALL && dev->split) {
		/* which stage failed is not known: free both directions */
		dwc2_clear_tt(dev, 0, DWC2_EP_CONTROL, 1);
		dwc2_clear_tt(dev, 0, DWC2_EP_CONTROL, 0);
	}
	dwc2_dbg_stage = fstage;
	dwc2_dbg_phase = fphase;
	dwc2_dbg_hcint = fhcint;
	dwc2_ch0_release();
	return ret;
}

/**
 * @brief usb_interrupt_in -- one poll of an interrupt IN endpoint
 * @return bytes received, 0 if the device NAKed (nothing new), or a
 * negative error
 */
int usb_interrupt_in(usb_device_t* dev, uint8_t ep, uint16_t mps, void* data, int length) {
	uint8_t* pid = &dev->toggle_in[ep & 0xF];
	uint32_t done = 0;
	dwc2_ch0_acquire();
	int ret = dwc2_endpoint_xfer(dev, ep, 1, DWC2_EP_INTR, mps, pid, (uint8_t*)data, (uint32_t)length, &done);
	dwc2_ch0_release();
	if (ret == USB_EAGAIN)
		return 0;
	if (ret != USB_OK)
		return ret;
	return (int)done;
}

/**
 * @brief usb_bulk_in -- one poll of a bulk IN endpoint, length should be
 * one max packet so a forced halt can never split a packet
 * @return bytes received, 0 if the device had nothing, or a negative error
 */
int usb_bulk_in(usb_device_t* dev, uint8_t ep, uint16_t mps, void* data, int length) {
	uint8_t* pid = &dev->toggle_in[ep & 0xF];
	uint32_t done = 0;
	dwc2_ch0_acquire();
	int ret = dwc2_endpoint_xfer(dev, ep, 1, DWC2_EP_BULK, mps, pid, (uint8_t*)data, (uint32_t)length, &done);
	if (ret < 0 && ret != USB_EAGAIN && ret != USB_ESTALL && dev->split)
		dwc2_clear_tt(dev, ep, DWC2_EP_BULK, 1);
	dwc2_ch0_release();
	if (ret == USB_EAGAIN)
		return 0;
	if (ret != USB_OK)
		return ret;
	return (int)done;
}

/* ------------------------------------------------------------------
 * Streaming IN (usb.h usb_stream_*): isochronous and bulk
 * ------------------------------------------------------------------ */

/*
 * The DWC2 has no schedule of its own in buffer DMA mode: an isochronous
 * transaction happens only while a channel is enabled for it, so the
 * stream runs only while a reader reaps it. With a one microframe
 * interval two channels alternate, one per frame parity (HCCHAR.ODDFRM):
 * while one transaction completes the other is already armed for the
 * next microframe, which leaves a whole microframe to re-arm. Longer
 * intervals use one channel, armed just before the frame it is due in.
 *
 * Frames skipped while nobody reaped, or while a re-arm came late, are
 * reported as lost (the frame number jumped). One transaction per
 * (micro)frame: high bandwidth endpoints (2-3 per microframe) are not
 * offered (usb_stream_max_iso). No split transactions: a full speed
 * camera behind a hub is not supported.
 *
 * Bulk streams run on channel 0 with the other transfers, one transfer
 * per reap; the device holds its data until asked, nothing is lost.
 */

#define DWC2_ISO_CH		 1	  /* channels 1 and 2 */
#define DWC2_ISO_BUDGET	 256  /* transactions per reap */
#define DWC2_ISO_WAIT_US 2000 /* a transaction is over within its frame */
#define DWC2_BULK_TD_MAX 4096

struct usb_stream {
	int used;
	usb_device_t* dev;
	uint8_t ep;
	uint8_t iface;
	uint8_t bulk;
	uint16_t mps;
	uint32_t td_len;
	uint32_t interval; /* (micro)frames between transactions */
	/* channel buffers 0 and 1, then the one a kept transfer waits in */
	uint64_t phys[3];
	uint8_t* va[3];
	uint8_t armed;
	uint8_t parity[2];
	int next;
	uint32_t last_frame;
	uint8_t frame_known;
	uint8_t held;
	uint32_t held_len;
	uint64_t last_us;
};

static usb_stream dwc2_stream;

uint32_t usb_stream_max_iso(usb_device_t* dev) {
	return dev->speed == DWC2_SPEED_HIGH ? 1024 : 1023;
}

static inline uint32_t dwc2_frame() {
	return rd(HFNUM) & HFNUM_MAX_FRNUM;
}

static void dwc2_buf_inval(uint8_t* va, uint32_t len) {
	for (uint64_t a = (uint64_t)va & ~63ull; a < (uint64_t)va + len; a += 64)
		__asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/* stop an isochronous channel if it still runs */
static void dwc2_iso_halt(uint32_t ch) {
	uint32_t hcchar = rd(HCCHAR(ch));
	if (hcchar & HCCHAR_CHENA) {
		wr(HCCHAR(ch), (hcchar & ~HCCHAR_EPDIR) | HCCHAR_CHDIS | HCCHAR_CHENA);
		uint64_t start = dwc2_now_us();
		while (!(rd(HCINT(ch)) & HCINT_CHHLTD) && dwc2_now_us() - start < 1000)
			;
	}
	wr(HCINT(ch), 0x3FFF);
}

/* enable channel k for the next (micro)frame of its parity */
static void dwc2_iso_arm(usb_stream* s, int k) {
	uint32_t ch = DWC2_ISO_CH + (uint32_t)k;
	usb_device_t* dev = s->dev;
	wr(HCINT(ch), 0x3FFF);
	wr(HCINTMSK(ch), 0);
	wr(HCSPLT(ch), 0);
	wr(HCTSIZ(ch), s->td_len | (1u << HCTSIZ_PKTCNT_SHIFT) |
					   ((uint32_t)DWC2_PID_DATA0 << HCTSIZ_PID_SHIFT));
	dwc2_buf_inval(s->va[k], s->td_len);
	wr(HCDMA(ch), (uint32_t)s->phys[k] | DWC2_BUS_ALIAS);
	uint32_t hcchar = ((uint32_t)dev->address << HCCHAR_DEVADDR_SHIFT) |
					  ((uint32_t)s->ep << HCCHAR_EPNUM_SHIFT) | HCCHAR_EPDIR |
					  ((uint32_t)DWC2_EP_ISOC << HCCHAR_EPTYPE_SHIFT) |
					  (1u << HCCHAR_MULTICNT_SHIFT) | (s->mps & HCCHAR_MPS_MASK) |
					  (s->parity[k] ? HCCHAR_ODDFRM : 0) | HCCHAR_CHENA;
	wr(HCCHAR(ch), hcchar);
}

/* first arm: the two channels take the next two frames */
static void dwc2_iso_start(usb_stream* s) {
	uint32_t f = dwc2_frame();
	if (s->interval > 1) {
		/* due frames are multiples of the interval: arm just before one */
		uint64_t start = dwc2_now_us();
		while (((f + 1) % s->interval) != 0 && dwc2_now_us() - start < 20000)
			f = dwc2_frame();
		s->parity[0] = (uint8_t)((f + 1) & 1);
		dwc2_iso_arm(s, 0);
	} else {
		s->parity[0] = (uint8_t)((f + 1) & 1);
		s->parity[1] = (uint8_t)((f + 2) & 1);
		dwc2_iso_arm(s, 0);
		dwc2_iso_arm(s, 1);
	}
	s->next = 0;
	s->armed = 1;
	s->frame_known = 0;
}

/* wait for channel k's transaction: bytes received, or an error */
static int dwc2_iso_wait(usb_stream* s, int k, uint32_t* got) {
	uint32_t ch = DWC2_ISO_CH + (uint32_t)k;
	uint64_t start = dwc2_now_us();
	while (!(rd(HCINT(ch)) & HCINT_CHHLTD)) {
		if (dwc2_now_us() - start > DWC2_ISO_WAIT_US) {
			dwc2_iso_halt(ch);
			return USB_ETIME;
		}
	}
	uint32_t hcint = rd(HCINT(ch));
	uint32_t remaining = rd(HCTSIZ(ch)) & HCTSIZ_XFERSIZE_MASK;
	if (!(hcint & HCINT_XFERCOMPL))
		return USB_EIO; /* frame overrun, transaction or babble error */
	*got = remaining <= s->td_len ? s->td_len - remaining : 0;
	return USB_OK;
}

static int dwc2_iso_reap(usb_stream* s, usb_stream_fn fn, void* arg, int consumed) {
	if (!s->armed)
		dwc2_iso_start(s);
	int channels = s->interval > 1 ? 1 : 2;
	for (int n = 0; n < DWC2_ISO_BUDGET; n++) {
		int k = s->next;
		uint32_t got = 0;
		int ret = dwc2_iso_wait(s, k, &got);
		uint32_t f = dwc2_frame();
		/* a frame number further on than one interval: transactions lost */
		if (s->frame_known && ((f - s->last_frame) & HFNUM_MAX_FRNUM) > s->interval + 1)
			fn(arg, NULL, 0, USB_EIO);
		s->last_frame = f;
		s->frame_known = 1;
		int r;
		if (ret == USB_OK) {
			dwc2_buf_inval(s->va[k], got);
			r = fn(arg, s->va[k], got, USB_OK);
		} else {
			r = fn(arg, NULL, 0, ret);
		}
		if (r == USB_STREAM_KEEP) {
			memcpy(s->va[2], s->va[k], got);
			s->held = 1;
			s->held_len = got;
		} else {
			consumed++;
		}
		/* same parity again: 2 frames on with two channels */
		if (channels == 1) {
			uint64_t start = dwc2_now_us();
			uint32_t fr = dwc2_frame();
			while (((fr + 1) % s->interval) != 0 && dwc2_now_us() - start < 20000)
				fr = dwc2_frame();
			s->parity[0] = (uint8_t)((fr + 1) & 1);
		}
		dwc2_iso_arm(s, k);
		s->next = (k + 1) % channels;
		if (r != USB_STREAM_NEXT)
			break;
	}
	return consumed;
}

/* one bulk transfer, up to td_len: until a short packet or full */
static int dwc2_bulk_reap(usb_stream* s, usb_stream_fn fn, void* arg, int consumed) {
	uint32_t total = 0;
	uint64_t start = dwc2_now_us();
	for (;;) {
		uint32_t done = 0;
		dwc2_ch0_acquire();
		int ret = dwc2_endpoint_xfer(s->dev, s->ep, 1, DWC2_EP_BULK, s->mps, &s->dev->toggle_in[s->ep],
									 s->va[0] + total, s->td_len - total, &done);
		dwc2_ch0_release();
		total += done;
		if (ret != USB_OK && ret != USB_EAGAIN) {
			fn(arg, NULL, 0, ret);
			return consumed;
		}
		if (total == 0 && ret == USB_EAGAIN)
			return consumed; /* nothing yet */
		/* stopped mid transfer on a NAK: the rest follows shortly */
		if (ret == USB_EAGAIN && total < s->td_len && total % s->mps == 0 &&
			dwc2_now_us() - start < 20000)
			continue;
		break;
	}
	int r = fn(arg, s->va[0], total, USB_OK);
	if (r == USB_STREAM_KEEP) {
		memcpy(s->va[2], s->va[0], total);
		s->held = 1;
		s->held_len = total;
		return consumed;
	}
	return consumed + 1;
}

usb_stream_t* usb_stream_open(usb_device_t* dev, uint8_t iface, uint8_t alt,
							  const usb_endpoint_desc_t* ep, uint32_t xfer_len) {
	usb_stream* s = &dwc2_stream;
	uint8_t type = ep->bmAttributes & 3;
	if (s->used || dev->split || !(ep->bEndpointAddress & USB_DIR_IN) ||
		(type != DWC2_EP_ISOC && type != DWC2_EP_BULK))
		return NULL;
	uint16_t wmps = ep->wMaxPacketSize;
	if (type == DWC2_EP_ISOC && ((wmps >> 11) & 3))
		return NULL; /* high bandwidth */
	if (!s->va[0]) {
		for (int i = 0; i < 3; i++) {
			s->phys[i] = (uint64_t)AuPmmngrAllocPage(AURORA_PAGE_KERNEL);
			if (s->phys[i] == PMM_INVALID_PHYS) {
				s->va[0] = NULL;
				return NULL;
			}
			s->va[i] = (uint8_t*)P2V(s->phys[i]);
		}
	}
	s->dev = dev;
	s->ep = ep->bEndpointAddress & 0xF;
	s->iface = iface;
	s->bulk = (type == DWC2_EP_BULK);
	s->mps = wmps & 0x7FF;
	if (!s->mps)
		return NULL;
	if (s->bulk) {
		s->td_len = xfer_len && xfer_len < DWC2_BULK_TD_MAX ? xfer_len : DWC2_BULK_TD_MAX;
		s->td_len -= s->td_len % s->mps;
		if (!s->td_len)
			s->td_len = s->mps;
		dev->toggle_in[s->ep] = DWC2_PID_DATA0;
	} else {
		s->td_len = s->mps;
		uint32_t b = ep->bInterval ? ep->bInterval : 1;
		if (b > 16)
			b = 16;
		s->interval = 1u << (b - 1);
	}
	s->armed = 0;
	s->held = 0;
	s->last_us = 0;
	if (usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_INTERFACE,
						11 /* SET_INTERFACE */, alt, iface, NULL, 0) < 0) {
		UARTDebugOut("[dwc2]: SET_INTERFACE %d alt %d failed \r\n", iface, alt);
		return NULL;
	}
	s->used = 1;
	UARTDebugOut("[dwc2]: stream on device %d ep %d: %s, %d bytes, interval %d \r\n",
				 dev->address, s->ep, s->bulk ? "bulk" : "isoch", s->td_len, s->interval);
	return s;
}

int usb_stream_reap(usb_stream_t* s, usb_stream_fn fn, void* arg) {
	if (!s || !s->used)
		return USB_ENODEV;
	int consumed = 0;
	if (s->held) {
		int r = fn(arg, s->va[2], s->held_len, USB_OK);
		if (r == USB_STREAM_KEEP)
			return 0;
		s->held = 0;
		consumed++;
		if (r == USB_STREAM_STOP)
			return consumed;
	}
	/* an isochronous stream is not polled between reaps: whatever the
	 * camera sent meanwhile is gone */
	uint64_t now = dwc2_now_us();
	if (!s->bulk && s->last_us && now - s->last_us > 1000)
		fn(arg, NULL, 0, USB_EIO);
	consumed = s->bulk ? dwc2_bulk_reap(s, fn, arg, consumed) : dwc2_iso_reap(s, fn, arg, consumed);
	s->last_us = dwc2_now_us();
	return consumed;
}

void usb_stream_close(usb_stream_t* s) {
	if (!s || !s->used)
		return;
	if (!s->bulk) {
		dwc2_iso_halt(DWC2_ISO_CH);
		dwc2_iso_halt(DWC2_ISO_CH + 1);
		usb_control_msg(s->dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_INTERFACE,
						11 /* SET_INTERFACE */, 0, s->iface, NULL, 0);
	}
	s->armed = 0;
	s->used = 0;
}
