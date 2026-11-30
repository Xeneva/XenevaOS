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

#include "cyw43455.h"
#include <Mm/kmalloc.h>
#include <string.h>

/*
 * SDPCM: the framing between host and dongle on function 2 (brcmfmac
 * sdio.c). Every frame starts with a 4 byte hardware header (length and
 * its complement) and an 8 byte software header (sequence, channel,
 * data offset; on receive also flow control and the transmit window).
 *
 * No interrupts yet: cyw_poll reads the SDIO core's intstatus over the
 * backplane, as brcmfmac does in its polling mode.
 */

#define CYW_RX_BUF (CYW_DCMD_MAXLEN + 1024)

static uint8_t rx_buf[CYW_RX_BUF] __attribute__((aligned(8)));
static uint8_t ctl_buf[CYW_DCMD_MAXLEN + 64] __attribute__((aligned(8)));
static uint8_t tx_buf[2048] __attribute__((aligned(8)));
static int rx_pending;

uint8_t* cyw_ctl_buffer(void) {
	return ctl_buf;
}

static const CywCore* sdcore(Cyw43455* dev) {
	return cyw_chip_get_core(dev, BCMA_CORE_SDIO_DEV);
}

static int data_ok(Cyw43455* dev) {
	uint8_t w = (uint8_t)(dev->tx_max - dev->tx_seq);
	return w != 0 && !(w & 0x80);
}

/* ------------------------------------------------------------------
 * Shared area and the firmware console
 * ------------------------------------------------------------------ */

typedef struct _cyw_shared_ {
	uint32_t flags;
	uint32_t trap_addr;
	uint32_t assert_exp_addr;
	uint32_t assert_file_addr;
	uint32_t assert_line;
	uint32_t console_addr;
} CywShared;

static int read_shared(Cyw43455* dev, CywShared* sh) {
	uint8_t w[28];
	/* the last word of RAM points at the shared area; on save-restore
	 * chips (43430) it is the last word below the SR area */
	uint32_t addr = 0;
	int r = SDIO_ERR_NODEV;
	for (int pass = 0; pass < 2; pass++) {
		if (pass && !dev->srsize)
			break;
		uint32_t shaddr = dev->rambase + dev->ramsize - 4 - (pass ? dev->srsize : 0);
		r = cyw_bp_rw(dev, 0, shaddr, w, 4);
		if (r)
			return r;
		addr = cyw_le32(w);
		/* 0, or still the NVRAM length token: not written by the firmware */
		if (addr && ((~addr >> 16) & 0xFFFF) != (addr & 0xFFFF) && addr >= dev->rambase &&
			addr < dev->rambase + dev->ramsize)
			break;
		addr = 0;
	}
	if (!addr)
		return SDIO_ERR_NODEV;
	r = cyw_bp_rw(dev, 0, addr, w, sizeof(w));
	if (r)
		return r;
	sh->flags = cyw_le32(w);
	sh->trap_addr = cyw_le32(w + 4);
	sh->assert_exp_addr = cyw_le32(w + 8);
	sh->assert_file_addr = cyw_le32(w + 12);
	sh->assert_line = cyw_le32(w + 16);
	sh->console_addr = cyw_le32(w + 20);
	return SDIO_OK;
}

static void read_string(Cyw43455* dev, uint32_t addr, char* out, uint32_t size) {
	out[0] = 0;
	if (!addr || cyw_bp_rw(dev, 0, addr, (uint8_t*)out, size - 1))
		return;
	out[size - 1] = 0;
	for (uint32_t i = 0; i < size - 1; i++)
		if (out[i] && (out[i] < 0x20 || out[i] > 0x7E))
			out[i] = '?';
}

/* print a firmware trap or assert, if the shared area reports one */
void cyw_check_trap(Cyw43455* dev) {
	CywShared sh;
	if (read_shared(dev, &sh))
		return;
	if (sh.flags & SDPCM_SHARED_ASSERT) {
		char file[64], expr[64];
		read_string(dev, sh.assert_file_addr, file, sizeof(file));
		read_string(dev, sh.assert_exp_addr, expr, sizeof(expr));
		CYW_LOG("[cyw43455]: firmware ASSERT %s:%d (%s) \r\n", file, (uint64_t)sh.assert_line, expr);
	}
	if (sh.flags & SDPCM_SHARED_TRAP) {
		uint8_t t[80];
		if (!cyw_bp_rw(dev, 0, sh.trap_addr, t, sizeof(t)))
			CYW_LOG("[cyw43455]: firmware TRAP type %x epc %x cpsr %x lr %x pc %x \r\n", (uint64_t)cyw_le32(t),
				(uint64_t)cyw_le32(t + 4), (uint64_t)cyw_le32(t + 8), (uint64_t)cyw_le32(t + 72),
				(uint64_t)cyw_le32(t + 76));
	}
}

static char con_line[160];
static uint32_t con_len;

static void con_byte(uint8_t ch) {
	if (ch == '\n' || con_len >= sizeof(con_line) - 1) {
		while (con_len && con_line[con_len - 1] == '\r')
			con_len--;
		con_line[con_len] = 0;
		if (con_len)
			CYW_LOG("[cyw43455-fw]: %s \r\n", con_line);
		con_len = 0;
		if (ch == '\n')
			return;
	}
	if (ch >= 0x20 && ch < 0x7F)
		con_line[con_len++] = (char)ch;
}

static int con_read(Cyw43455* dev, uint32_t from, uint32_t to) {
	while (from < to) {
		uint8_t tmp[256];
		uint32_t n = to - from;
		if (n > sizeof(tmp))
			n = sizeof(tmp);
		int r = cyw_bp_rw(dev, 0, dev->console_buf + from, tmp, n);
		if (r)
			return r;
		for (uint32_t i = 0; i < n; i++)
			con_byte(tmp[i]);
		from += n;
	}
	return SDIO_OK;
}

/*
 * cyw_console_poll -- print what the firmware logged since the last call
 * (brcmf_sdio_readconsole). The console is struct rte_console: two words,
 * then the log ring { buf, buf_size, idx }
 */
void cyw_console_poll(Cyw43455* dev) {
	if (!dev->console_addr) {
		CywShared sh;
		if (read_shared(dev, &sh) || !sh.console_addr)
			return;
		dev->console_addr = sh.console_addr;
	}
	uint8_t w[12];
	if (cyw_bp_rw(dev, 0, dev->console_addr + 8, w, sizeof(w)))
		return;
	uint32_t buf = cyw_le32(w), size = cyw_le32(w + 4), idx = cyw_le32(w + 8);
	if (!buf || !size || size > 64 * 1024 || idx >= size)
		return;
	if (buf != dev->console_buf || size != dev->console_size) {
		dev->console_buf = buf;
		dev->console_size = size;
		dev->console_last = 0;
	}
	if (idx == dev->console_last)
		return;
	if (idx > dev->console_last) {
		con_read(dev, dev->console_last, idx);
	} else {
		con_read(dev, dev->console_last, size);
		con_read(dev, 0, idx);
	}
	dev->console_last = idx;
}

/* ------------------------------------------------------------------
 * Receive
 * ------------------------------------------------------------------ */

/* brcmf_sdio_rxfail: drop the frame in the FIFO, optionally NAK it */
static void rx_fail(Cyw43455* dev, int abort, int rtx) {
	dev->rx_errors++;
	if (abort)
		AuSdioWriteByte(&dev->card, 0, SDIO_CCCR_ABORT, CYW_FUNC_WLAN);
	cyw_f1_writeb(dev, SBSDIO_FUNC1_FRAMECTRL, SFC_RF_TERM);
	for (int i = 0; i < 1000; i++) {
		uint8_t hi = 0, lo = 0;
		cyw_f1_readb(dev, SBSDIO_FUNC1_RFRAMEBCHI, &hi);
		cyw_f1_readb(dev, SBSDIO_FUNC1_RFRAMEBCLO, &lo);
		if (!hi && !lo)
			break;
	}
	if (rtx) {
		const CywCore* sd = sdcore(dev);
		if (sd && !cyw_core_write32(dev, sd, SD_REG_TOSBMAILBOX, SMB_NAK))
			dev->rxskip = 1;
	}
	if (dev->rx_errors <= 8)
		CYW_LOG("[cyw43455]: receive error %d (abort %d, nak %d) \r\n", (uint64_t)dev->rx_errors, (uint64_t)abort,
			(uint64_t)rtx);
}

static void dispatch(Cyw43455* dev, uint8_t chan, uint8_t* payload, uint32_t len) {
	switch (chan) {
	case SDPCM_CONTROL_CHANNEL:
		if (len > sizeof(ctl_buf))
			len = sizeof(ctl_buf);
		memcpy(ctl_buf, payload, len);
		dev->ctl_len = len;
		dev->ctl_ready = 1;
		break;
	case SDPCM_EVENT_CHANNEL:
		dev->rx_events++;
		cyw_event_rx(dev, payload, len);
		break;
	case SDPCM_DATA_CHANNEL: {
		/* BCDC header, then the Ethernet frame the firmware made of the
		 * 802.11 one */
		dev->rx_data++;
		if (len < BCDC_HEADER_LEN)
			break;
		uint32_t off = BCDC_HEADER_LEN + (uint32_t)payload[3] * 4;
		if (off + 14 > len)
			break;
		uint8_t* eth = payload + off;
		uint32_t elen = len - off;
		if (cyw_be16(eth + 12) == ETH_P_PAE)
			cyw_supp_rx(dev, eth, elen);
		else if (dev->connected)
			cyw_net_rx(dev, eth, elen);
		break;
	}
	default:
		break;
	}
}

/* brcmf_sdio_readframes, without read-ahead or glomming: header first,
 * then the rest of the frame */
static int read_frames(Cyw43455* dev, int max) {
	int count = 0;
	rx_pending = 1;
	for (int i = 0; i < max; i++) {
		if (dev->rxskip)
			break;
		int r = cyw_f2_read(dev, rx_buf, CYW_FIRSTREAD);
		if (r) {
			rx_fail(dev, 1, 1);
			continue;
		}
		uint16_t len = cyw_le16(rx_buf), chk = cyw_le16(rx_buf + 2);
		if (!(len | chk)) {
			rx_pending = 0;
			break;
		}
		if ((uint16_t)~(len ^ chk)) {
			rx_fail(dev, 0, 0);
			continue;
		}
		if (len < SDPCM_HDRLEN)
			continue;
		uint32_t sw = cyw_le32(rx_buf + 4);
		uint8_t seq = (uint8_t)sw;
		uint8_t chan = (uint8_t)((sw >> 8) & 0x0F);
		uint8_t doff = (uint8_t)(sw >> 24);
		if ((chan != SDPCM_CONTROL_CHANNEL && len > CYW_MAX_RX_DATASZ) || doff < SDPCM_HDRLEN || doff > len) {
			rx_fail(dev, 0, 0);
			continue;
		}
		uint32_t sw2 = cyw_le32(rx_buf + 8);
		uint8_t txmax = (uint8_t)(sw2 >> 8);
		if ((uint8_t)(txmax - dev->tx_seq) > 0x40)
			txmax = (uint8_t)(dev->tx_seq + 2);
		dev->tx_max = txmax;
		dev->flowcontrol = (uint8_t)sw2;
		dev->rx_seq = (uint8_t)(seq + 1);

		if (len > CYW_FIRSTREAD) {
			uint32_t rdlen = len - CYW_FIRSTREAD;
			if (rdlen > SDIO_FUNC2_BLOCKSIZE) {
				uint32_t pad = SDIO_FUNC2_BLOCKSIZE - (rdlen % SDIO_FUNC2_BLOCKSIZE);
				if (pad < SDIO_FUNC2_BLOCKSIZE)
					rdlen += pad;
			} else {
				rdlen = (rdlen + CYW_HEAD_ALIGN - 1) & ~(CYW_HEAD_ALIGN - 1u);
			}
			if (CYW_FIRSTREAD + rdlen > sizeof(rx_buf)) {
				rx_fail(dev, 0, 0);
				continue;
			}
			r = cyw_f2_read(dev, rx_buf + CYW_FIRSTREAD, rdlen);
			if (r) {
				rx_fail(dev, 1, 1);
				continue;
			}
		}
		dev->rx_frames++;
		count++;
		if (chan == SDPCM_GLOM_CHANNEL) {
			CYW_LOG("[cyw43455]: glommed frame dropped (bus:txglom should be off) \r\n");
			continue;
		}
		dispatch(dev, chan, rx_buf + doff, len - doff);
	}
	return count;
}

/* brcmf_sdio_hostmail: mailbox data from the firmware */
static uint32_t host_mail(Cyw43455* dev) {
	const CywCore* sd = sdcore(dev);
	uint32_t hmb = 0, st = 0;
	if (cyw_core_read32(dev, sd, SD_REG_TOHOSTMAILBOXDATA, &hmb))
		return 0;
	cyw_core_write32(dev, sd, SD_REG_TOSBMAILBOX, SMB_INT_ACK);
	if (hmb & HMB_DATA_FWHALT) {
		CYW_LOG("[cyw43455]: firmware halted \r\n");
		cyw_check_trap(dev);
	}
	if (hmb & HMB_DATA_NAKHANDLED) {
		dev->rxskip = 0;
		st |= I_HMB_FRAME_IND;
	}
	if (hmb & (HMB_DATA_DEVREADY | HMB_DATA_FWREADY)) {
		dev->sdpcm_ver = (uint8_t)((hmb & HMB_DATA_VERSION_MASK) >> HMB_DATA_VERSION_SHIFT);
		if (!dev->fw_ready)
			CYW_LOG("[cyw43455]: firmware ready, SDPCM protocol v%d (mailbox %x) \r\n", (uint64_t)dev->sdpcm_ver,
				(uint64_t)hmb);
		dev->fw_ready = 1;
	}
	return st;
}

/*
 * cyw_poll -- one pass of brcmf_sdio_dpc: read and ack intstatus, handle
 * the mailbox, drain the receive FIFO. Returns frames read
 */
int cyw_poll(Cyw43455* dev) {
	const CywCore* sd = sdcore(dev);
	uint32_t st = 0;
	if (!sd || cyw_core_read32(dev, sd, SD_REG_INTSTATUS, &st))
		return 0;
	st &= dev->hostintmask;
	if (st)
		cyw_core_write32(dev, sd, SD_REG_INTSTATUS, st);
	if (st & I_HMB_HOST_INT)
		st |= host_mail(dev);
	if (dev->rxskip)
		st &= ~I_HMB_FRAME_IND;
	if ((st & I_HMB_FRAME_IND) || (rx_pending && !dev->rxskip))
		return read_frames(dev, 32);
	return 0;
}

/* ------------------------------------------------------------------
 * Transmit
 * ------------------------------------------------------------------ */

/*
 * send_frame -- one SDPCM frame (brcmf_sdio_tx_ctrlframe / txpkt): the
 * 12 byte header, an optional 4 byte BCDC header, the body; padded to
 * whole blocks above one block, to words below
 */
static int send_frame(Cyw43455* dev, uint8_t chan, const uint8_t* bdc, const uint8_t* body, uint32_t len) {
	uint32_t hdr = SDPCM_HDRLEN + (bdc ? BCDC_HEADER_LEN : 0);
	if (hdr + len + SDIO_FUNC2_BLOCKSIZE > sizeof(tx_buf))
		return SDIO_ERR_INVAL;
	uint64_t end = cyw_now_ms() + 2000;
	while (!data_ok(dev)) {
		cyw_poll(dev);
		if (cyw_now_ms() > end) {
			CYW_LOG("[cyw43455]: no transmit window (seq %d, max %d) \r\n", (uint64_t)dev->tx_seq,
				(uint64_t)dev->tx_max);
			return SDIO_ERR_TIMEOUT;
		}
	}
	uint32_t total = hdr + len;
	uint32_t pad;
	if (total > SDIO_FUNC2_BLOCKSIZE) {
		pad = SDIO_FUNC2_BLOCKSIZE - (total % SDIO_FUNC2_BLOCKSIZE);
		if (pad >= SDIO_FUNC2_BLOCKSIZE)
			pad = 0;
	} else {
		pad = (CYW_HEAD_ALIGN - (total % CYW_HEAD_ALIGN)) % CYW_HEAD_ALIGN;
	}
	memset(tx_buf, 0, SDPCM_HDRLEN);
	memset(tx_buf + total, 0, pad);
	cyw_put_le16(tx_buf, (uint16_t)total);
	cyw_put_le16(tx_buf + 2, (uint16_t)~total);
	cyw_put_le32(tx_buf + 4, (uint32_t)dev->tx_seq | ((uint32_t)chan << 8) | ((uint32_t)SDPCM_HDRLEN << 24));
	if (bdc)
		memcpy(tx_buf + SDPCM_HDRLEN, bdc, BCDC_HEADER_LEN);
	memcpy(tx_buf + hdr, body, len);

	int r = SDIO_ERR_IO;
	for (int tries = 0; tries < 3 && r; tries++) {
		r = cyw_f2_write(dev, tx_buf, total + pad);
		if (r) {
			/* brcmf_sdio_txfail: abort F2, terminate the write frame */
			AuSdioWriteByte(&dev->card, 0, SDIO_CCCR_ABORT, CYW_FUNC_WLAN);
			cyw_f1_writeb(dev, SBSDIO_FUNC1_FRAMECTRL, 1u << 1);
		}
	}
	if (!r)
		dev->tx_seq++;
	else
		CYW_LOG("[cyw43455]: frame write failed (channel %d, %d) \r\n", (uint64_t)chan, (int64_t)r);
	return r;
}

int cyw_send_ctrl(Cyw43455* dev, const uint8_t* msg, uint32_t len) {
	return send_frame(dev, SDPCM_CONTROL_CHANNEL, 0, msg, len);
}

/* the dongle can take a data frame now: window open, no flow control */
int cyw_tx_ready(Cyw43455* dev) {
	return data_ok(dev) && !dev->flowcontrol;
}

/* one Ethernet frame on the data channel, behind a BCDC header
 * (brcmf_proto_bcdc_hdrpush: version 2, priority 0, interface 0) */
int cyw_send_data(Cyw43455* dev, const uint8_t* eth, uint32_t len) {
	uint8_t bdc[BCDC_HEADER_LEN] = { BCDC_PROTO_VER << BCDC_FLAG_VER_SHIFT, 0, 0, 0 };
	if (len < 14 || len > CYW_ETH_MAX)
		return SDIO_ERR_INVAL;
	dev->last_traffic_ms = cyw_now_ms();
	return send_frame(dev, SDPCM_DATA_CHANNEL, bdc, eth, len);
}

/* ------------------------------------------------------------------
 * Bring-up after the download (brcmf_sdio_firmware_callback)
 * ------------------------------------------------------------------ */

int cyw_sdpcm_start(Cyw43455* dev) {
	const CywCore* sd = sdcore(dev);
	dev->tx_seq = 0;
	dev->tx_max = 4;
	dev->rx_seq = 0;
	dev->hostintmask = 0;

	int r = cyw_clk_request(dev, 0);
	if (r)
		return r;
	/* force the backplane clock so the F2 enable reaches the core */
	uint8_t saveclk = 0;
	r = cyw_f1_readb(dev, SBSDIO_FUNC1_CHIPCLKCSR, &saveclk);
	if (!r)
		r = cyw_f1_writeb(dev, SBSDIO_FUNC1_CHIPCLKCSR, saveclk | SBSDIO_FORCE_HT);
	if (r)
		return r;
	cyw_core_write32(dev, sd, SD_REG_TOSBMAILBOXDATA, SDPCM_PROT_VERSION << SMB_DATA_VERSION_SHIFT);

	uint64_t t0 = cyw_now_ms();
	r = AuSdioEnableFunction(&dev->card, CYW_FUNC_WLAN, SDIO_WAIT_F2RDY_MS);
	if (r) {
		CYW_LOG("[cyw43455]: F2 did not come ready (%d): the firmware is not running \r\n", (int64_t)r);
		cyw_check_trap(dev);
		cyw_console_poll(dev);
		return r;
	}
	CYW_LOG("[cyw43455]: F2 ready after %d ms \r\n", (uint64_t)(cyw_now_ms() - t0));

	dev->hostintmask = HOSTINTMASK;
	cyw_core_write32(dev, sd, SD_REG_HOSTINTMASK, dev->hostintmask);
	uint8_t devctl = 0;
	/* brcmf_sdio_firmware_callback: the 43455's own watermark and bus
	 * busy control, the default watermark elsewhere */
	int is43455 = dev->chip == BRCM_CC_4345_CHIP_ID;
	cyw_f1_writeb(dev, SBSDIO_WATERMARK, is43455 ? CY_43455_F2_WATERMARK : DEFAULT_F2_WATERMARK);
	if (is43455) {
		if (!cyw_f1_readb(dev, SBSDIO_DEVICE_CTL, &devctl))
			cyw_f1_writeb(dev, SBSDIO_DEVICE_CTL, devctl | SBSDIO_DEVCTL_F2WM_ENAB);
		cyw_f1_writeb(dev, SBSDIO_FUNC1_MESBUSYCTRL, CY_43455_MESBUSYCTRL);
	}

	if (cyw_chip_sr_capable(dev)) {
		/* brcmf_sdio_sr_init: wake on HT, CMD14, keep HT forced */
		uint8_t v = 0;
		if (!cyw_f1_readb(dev, SBSDIO_FUNC1_WAKEUPCTRL, &v))
			cyw_f1_writeb(dev, SBSDIO_FUNC1_WAKEUPCTRL, v | (1u << SBSDIO_FUNC1_WCTRL_HTWAIT_SHIFT));
		AuSdioWriteByte(&dev->card, 0, SDIO_CCCR_BRCM_CARDCAP,
			SDIO_CCCR_BRCM_CARDCAP_CMD14_SUPPORT | SDIO_CCCR_BRCM_CARDCAP_CMD14_EXT);
		cyw_f1_writeb(dev, SBSDIO_FUNC1_CHIPCLKCSR, SBSDIO_FORCE_HT);
		dev->sr_enabled = 1;
		CYW_LOG("[cyw43455]: save-restore enabled \r\n");
	} else {
		cyw_f1_writeb(dev, SBSDIO_FUNC1_CHIPCLKCSR, saveclk);
	}

	/* the firmware announces itself through the mailbox */
	uint64_t end = cyw_now_ms() + 3000;
	while (!dev->fw_ready && cyw_now_ms() < end) {
		cyw_poll(dev);
		cyw_sleep_ms(5);
	}
	cyw_console_poll(dev);
	if (!dev->fw_ready) {
		/* Linux does not wait for it either: F2 ready means the firmware
		 * runs; the first command shows whether it answers */
		CYW_LOG("[cyw43455]: no ready message from the firmware yet, carrying on \r\n");
		cyw_check_trap(dev);
		dev->fw_ready = 1;
	}
	return SDIO_OK;
}
