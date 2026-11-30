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
#include <string.h>

/*
 * Firmware setup, events and scanning (milestones 4 and 5).
 * brcmfmac common.c brcmf_c_preinit_dcmds, fweh.c / fweh.h, cfg80211.c
 * brcmf_run_escan and brcmf_cfg80211_escan_handler.
 */

static void trim(char* s, uint32_t size) {
	s[size - 1] = 0;
	for (uint32_t i = 0; i < size && s[i]; i++)
		if (s[i] == '\n' || s[i] == '\r')
			s[i] = ' ';
}

/* "aa:bb:cc:dd:ee:ff" */
static void mac_str(const uint8_t* m, char out[18]) {
	static const char hex[] = "0123456789abcdef";
	for (int i = 0; i < 6; i++) {
		out[i * 3] = hex[m[i] >> 4];
		out[i * 3 + 1] = hex[m[i] & 15];
		out[i * 3 + 2] = i < 5 ? ':' : 0;
	}
}

static void log_mac(const char* what, const uint8_t* m) {
	char s[18];
	mac_str(m, s);
	CYW_LOG("[cyw43455]: %s %s \r\n", what, s);
}

/* brcmf_c_download_blob: the CLM (regulatory) blob in 1400 byte pieces */
static int clm_load(Cyw43455* dev) {
	static uint8_t chunk[12 + CLM_CHUNK_LEN];
	uint32_t left = dev->clm.len, done = 0;
	uint16_t flag = DL_BEGIN;
	while (left) {
		uint32_t n = left > CLM_CHUNK_LEN ? CLM_CHUNK_LEN : left;
		if (n == left)
			flag |= DL_END;
		cyw_put_le16(chunk, flag | (DLOAD_HANDLER_VER << DLOAD_FLAG_VER_SHIFT));
		cyw_put_le16(chunk + 2, DL_TYPE_CLM);
		cyw_put_le32(chunk + 4, n);
		cyw_put_le32(chunk + 8, 0);
		memcpy(chunk + 12, dev->clm.data + done, n);
		int r = cyw_iovar_set(dev, "clmload", chunk, 12 + n);
		if (r) {
			uint32_t status = 0;
			if (!cyw_iovar_get_int(dev, "clmload_status", &status))
				CYW_LOG("[cyw43455]: clmload_status %d \r\n", (uint64_t)status);
			return r;
		}
		flag &= ~DL_BEGIN;
		done += n;
		left -= n;
	}
	return SDIO_OK;
}

static void setbit(uint8_t* mask, uint32_t bit) {
	mask[bit / 8] |= (uint8_t)(1u << (bit % 8));
}

/*
 * cyw_wlan_init -- what brcmfmac does once the bus is up: no device to
 * host glomming, the board MAC, version strings, the CLM blob, the
 * events we handle, then the interface up
 */
int cyw_wlan_init(Cyw43455* dev) {
	char text[256];
	int r;

	/* frames from the dongle one by one: no superframes to unpack */
	cyw_iovar_set_int(dev, "bus:txglom", 0);

	r = cyw_iovar_set(dev, "cur_etheraddr", dev->mac, 6);
	if (r)
		CYW_LOG("[cyw43455]: MAC not accepted, keeping the firmware's \r\n");
	uint8_t mac[6] = { 0 };
	r = cyw_iovar_get(dev, "cur_etheraddr", mac, 6);
	if (r) {
		CYW_LOG("[cyw43455]: the firmware does not answer commands \r\n");
		return r;
	}
	memcpy(dev->mac, mac, 6);
	log_mac("MAC address", mac);

	memset(text, 0, sizeof(text));
	if (!cyw_iovar_get(dev, "ver", text, sizeof(text))) {
		trim(text, sizeof(text));
		CYW_LOG("[cyw43455]: firmware: %s \r\n", text);
	}

	if (dev->clm.data) {
		r = clm_load(dev);
		CYW_LOG("[cyw43455]: CLM blob (%d bytes) %s \r\n", (uint64_t)dev->clm.len, r ? "rejected" : "loaded");
	} else {
		CYW_LOG("[cyw43455]: no CLM blob: channels may be limited \r\n");
	}
	memset(text, 0, sizeof(text));
	if (!cyw_iovar_get(dev, "clmver", text, sizeof(text))) {
		trim(text, 96);
		CYW_LOG("[cyw43455]: CLM: %s \r\n", text);
	}

	cyw_iovar_set_int(dev, "mpc", 1);

	uint8_t mask[CYW_EVENT_MASK_LEN];
	uint32_t mlen = sizeof(mask);
	memset(mask, 0, sizeof(mask));
	if (cyw_iovar_get(dev, "event_msgs", mask, mlen)) {
		mlen = 16;
		memset(mask, 0, sizeof(mask));
		cyw_iovar_get(dev, "event_msgs", mask, mlen);
	}
	setbit(mask, BRCMF_E_IF);
	setbit(mask, BRCMF_E_ESCAN_RESULT);
	setbit(mask, BRCMF_E_SET_SSID);
	setbit(mask, BRCMF_E_LINK);
	setbit(mask, BRCMF_E_DEAUTH);
	setbit(mask, BRCMF_E_DEAUTH_IND);
	setbit(mask, BRCMF_E_DISASSOC_IND);
	setbit(mask, BRCMF_E_PSK_SUP);
	r = cyw_iovar_set(dev, "event_msgs", mask, mlen);
	if (r)
		CYW_LOG("[cyw43455]: event mask not set \r\n");

	cyw_cmd_set_int(dev, BRCMF_C_SET_INFRA, 1);

	r = cyw_cmd_set_int(dev, BRCMF_C_UP, 0);
	if (r) {
		CYW_LOG("[cyw43455]: interface up failed \r\n");
		return r;
	}
	CYW_LOG("[cyw43455]: interface up \r\n");
	return SDIO_OK;
}

/* ------------------------------------------------------------------
 * Events
 * ------------------------------------------------------------------ */

const char* cyw_security_name(uint8_t security) {
	switch (security) {
	case WIFI_SEC_OPEN:
		return "open";
	case WIFI_SEC_WEP:
		return "WEP";
	case WIFI_SEC_WPA:
		return "WPA";
	case WIFI_SEC_WPA2:
		return "WPA2";
	case WIFI_SEC_WPA2_WPA3:
		return "WPA2/WPA3";
	case WIFI_SEC_WPA3:
		return "WPA3";
	case WIFI_SEC_WPA2_EAP:
		return "WPA2-EAP";
	default:
		return "?";
	}
}

/* WPA3 (SAE), WPA2 (PSK / 802.1X), WPA, WEP, open: from the IEs */
static uint8_t bss_security(const uint8_t* ie, uint32_t len, uint16_t capability, CywBss* b) {
	int rsn = 0, wpa = 0, sae = 0, psk = 0;
	uint32_t pos = 0;
	while (pos + 2 <= len) {
		uint8_t id = ie[pos], l = ie[pos + 1];
		if (pos + 2 + l > len)
			break;
		const uint8_t* d = ie + pos + 2;
		if (id == 48 && l >= 8) {
			rsn = 1;
			/* version 2, group 4, pairwise count + suites, AKM count + suites */
			if (d[2] == 0x00 && d[3] == 0x0F && d[4] == 0xAC)
				b->rsn_group = d[5];
			uint32_t o = 6;
			if (o + 2 <= l) {
				uint32_t pc = cyw_le16(d + o);
				for (uint32_t i = 0; i < pc && o + 2 + i * 4 + 4 <= l; i++) {
					const uint8_t* su = d + o + 2 + i * 4;
					if (su[0] == 0x00 && su[1] == 0x0F && su[2] == 0xAC && su[3] == RSN_CIPHER_CCMP)
						b->rsn_ccmp = 1;
				}
				o += 2 + pc * 4;
				if (o + 2 <= l) {
					uint32_t ac = cyw_le16(d + o);
					o += 2;
					for (uint32_t i = 0; i < ac && o + 4 <= l; i++, o += 4) {
						if (d[o] == 0x00 && d[o + 1] == 0x0F && d[o + 2] == 0xAC) {
							if (d[o + 3] == 8)
								sae = 1;
							if (d[o + 3] == 2 || d[o + 3] == 6)
								psk = 1;
						}
					}
				}
			}
		} else if (id == 221 && l >= 4 && d[0] == 0x00 && d[1] == 0x50 && d[2] == 0xF2 && d[3] == 1) {
			wpa = 1;
		}
		pos += 2 + l;
	}
	if (rsn && sae && psk)
		return WIFI_SEC_WPA2_WPA3;
	if (rsn && sae)
		return WIFI_SEC_WPA3;
	if (rsn)
		return psk ? WIFI_SEC_WPA2 : WIFI_SEC_WPA2_EAP;
	if (wpa)
		return WIFI_SEC_WPA;
	if (capability & 0x10)
		return WIFI_SEC_WEP;
	return WIFI_SEC_OPEN;
}

/* one brcmf_bss_info_le record (natural alignment, as the firmware lays
 * it out): BSSID 8, capability 16, SSID 18/19, chanspec 72, RSSI 78,
 * n_cap 81, ctl_ch 88, ie_offset 116, ie_length 120 */
static void bss_add(Cyw43455* dev, const uint8_t* bi, uint32_t len) {
	if (len < 124)
		return;
	CywBss b;
	memset(&b, 0, sizeof(b));
	memcpy(b.bssid, bi + 8, 6);
	uint16_t capability = cyw_le16(bi + 16);
	b.ssid_len = bi[18] > 32 ? 32 : bi[18];
	memcpy(b.ssid, bi + 19, b.ssid_len);
	for (uint32_t i = 0; i < b.ssid_len; i++)
		if ((uint8_t)b.ssid[i] < 0x20 || (uint8_t)b.ssid[i] > 0x7E)
			b.ssid[i] = '?';
	uint16_t chanspec = cyw_le16(bi + 72);
	b.chanspec = chanspec;
	b.rssi = (int16_t)cyw_le16(bi + 78);
	b.channel = bi[81] && bi[88] ? bi[88] : (uint8_t)(chanspec & 0xFF);
	uint16_t ie_off = cyw_le16(bi + 116);
	uint32_t ie_len = cyw_le32(bi + 120);
	b.security = (ie_off && ie_off + ie_len <= len) ? bss_security(bi + ie_off, ie_len, capability, &b)
												  : ((capability & 0x10) ? WIFI_SEC_WEP : WIFI_SEC_OPEN);

	for (uint32_t i = 0; i < dev->nbss; i++) {
		if (!memcmp(dev->bss[i].bssid, b.bssid, 6)) {
			if (b.rssi > dev->bss[i].rssi) {
				dev->bss[i].rssi = b.rssi;
				dev->bss[i].chanspec = b.chanspec;
				dev->bss[i].channel = b.channel;
			}
			return;
		}
	}
	if (dev->nbss < CYW_MAX_BSS)
		dev->bss[dev->nbss++] = b;
}

/*
 * cyw_event_rx -- a frame from the event channel: BCDC header, then an
 * Ethernet frame of type 0x886C carrying struct brcmf_event (big endian)
 */
void cyw_event_rx(Cyw43455* dev, uint8_t* frame, uint32_t len) {
	if (len < BCDC_HEADER_LEN)
		return;
	uint32_t off = BCDC_HEADER_LEN + (uint32_t)frame[3] * 4;
	if (off >= len)
		return;
	uint8_t* eth = frame + off;
	uint32_t elen = len - off;
	if (elen < 72 || cyw_be16(eth + 12) != ETH_P_LINK_CTL)
		return;
	if (eth[19] != 0x00 || eth[20] != 0x10 || eth[21] != 0x18 || cyw_be16(eth + 22) != BCMILCP_BCM_SUBTYPE_EVENT)
		return;
	uint8_t* m = eth + 24;
	uint32_t type = cyw_be32(m + 4);
	uint32_t status = cyw_be32(m + 8);
	uint32_t reason = cyw_be32(m + 12);
	uint32_t datalen = cyw_be32(m + 20);
	uint8_t* data = eth + 72;
	if (datalen > elen - 72)
		datalen = elen - 72;

	switch (type) {
	case BRCMF_E_ESCAN_RESULT:
		if (status == BRCMF_E_STATUS_PARTIAL) {
			if (datalen < 12 || cyw_le16(data + 8) != dev->scan_sync)
				break;
			uint32_t count = cyw_le16(data + 10);
			uint32_t pos = 12;
			for (uint32_t i = 0; i < count && pos + 8 <= datalen; i++) {
				uint32_t blen = cyw_le32(data + pos + 4);
				if (blen < 8 || pos + blen > datalen)
					break;
				bss_add(dev, data + pos, blen);
				pos += blen;
			}
		} else {
			if (status != BRCMF_E_STATUS_SUCCESS)
				CYW_LOG("[cyw43455]: scan ended with status %d \r\n", (uint64_t)status);
			dev->scan_done = 1;
		}
		break;
	case BRCMF_E_SET_SSID:
		/* the association result: 0 joined, else why not */
		dev->assoc_status = (int)status;
		CYW_LOG("[cyw43455]: event SET_SSID status %d \r\n", (uint64_t)status);
		break;
	case BRCMF_E_LINK: {
		int up = (cyw_be16(m + 2) & BRCMF_EVENT_MSG_LINK) != 0;
		if (!up && (dev->link_up || dev->connected)) {
			dev->lost = 1;
			dev->lost_reason = reason;
		}
		dev->link_up = up;
		CYW_LOG("[cyw43455]: event LINK %s (status %d, reason %d) \r\n", up ? "up" : "down", (uint64_t)status,
			(uint64_t)reason);
		break;
	}
	case BRCMF_E_DEAUTH:
	case BRCMF_E_DEAUTH_IND:
	case BRCMF_E_DISASSOC_IND:
		if (dev->link_up || dev->connected || dev->assoc_status == 0) {
			dev->lost = 1;
			dev->lost_reason = reason;
		}
		CYW_LOG("[cyw43455]: event %d (deauth/disassoc), reason %d \r\n", (uint64_t)type, (uint64_t)reason);
		break;
	case BRCMF_E_IF:
	case BRCMF_E_PSK_SUP:
		break;
	default:
		CYW_LOG("[cyw43455]: event %d status %d reason %d \r\n", (uint64_t)type, (uint64_t)status, (uint64_t)reason);
		break;
	}
}

/* ------------------------------------------------------------------
 * Scan
 * ------------------------------------------------------------------ */

/*
 * cyw_wlan_scan -- brcmf_run_escan with default parameters: every
 * channel, active, broadcast SSID. Results arrive as ESCAN_RESULT events
 * (status PARTIAL), the last one with SUCCESS
 */
int cyw_wlan_scan(Cyw43455* dev, uint32_t timeout_ms) {
	uint8_t p[72];
	memset(p, 0, sizeof(p));
	dev->scan_sync++;
	dev->scan_done = 0;
	dev->nbss = 0;
	cyw_put_le32(p, BRCMF_ESCAN_REQ_VERSION);
	cyw_put_le16(p + 4, WL_ESCAN_ACTION_START);
	cyw_put_le16(p + 6, dev->scan_sync);
	uint8_t* sp = p + 8;	/* brcmf_scan_params_le */
	memset(sp + 36, 0xFF, 6);		/* bssid: broadcast */
	sp[42] = DOT11_BSSTYPE_ANY;
	sp[43] = 0;						/* active */
	cyw_put_le32(sp + 44, 0xFFFFFFFFu);	/* nprobes: default */
	cyw_put_le32(sp + 48, 0xFFFFFFFFu);	/* active dwell */
	cyw_put_le32(sp + 52, 0xFFFFFFFFu);	/* passive dwell */
	cyw_put_le32(sp + 56, 0xFFFFFFFFu);	/* home dwell */
	cyw_put_le32(sp + 60, 0);			/* all channels */

	CYW_LOG("[cyw43455]: scanning... \r\n");
	uint64_t t0 = cyw_now_ms();
	int r = cyw_iovar_set(dev, "escan", p, sizeof(p));
	if (r) {
		CYW_LOG("[cyw43455]: escan refused (%d) \r\n", (int64_t)r);
		return r;
	}
	while (!dev->scan_done && cyw_now_ms() - t0 < timeout_ms) {
		cyw_service(dev);
		cyw_sleep_ms(10);
	}
	if (!dev->scan_done)
		CYW_LOG("[cyw43455]: scan did not finish in %d ms \r\n", (uint64_t)timeout_ms);

	/* strongest first */
	for (uint32_t i = 1; i < dev->nbss; i++) {
		CywBss t = dev->bss[i];
		uint32_t j = i;
		while (j > 0 && dev->bss[j - 1].rssi < t.rssi) {
			dev->bss[j] = dev->bss[j - 1];
			j--;
		}
		dev->bss[j] = t;
	}
	CYW_LOG("[cyw43455]: scan done in %d ms: %d network(s) \r\n", (uint64_t)(cyw_now_ms() - t0), (uint64_t)dev->nbss);
	for (uint32_t i = 0; i < dev->nbss; i++) {
		CywBss* b = &dev->bss[i];
		char bssid[18];
		mac_str(b->bssid, bssid);
		CYW_LOG("[cyw43455]:   %d dBm  ch %d  %s  %s  \"%s\" \r\n", (int64_t)b->rssi, (uint64_t)b->channel, bssid,
			cyw_security_name(b->security), b->ssid_len ? b->ssid : "(hidden)");
	}
	return dev->scan_done ? SDIO_OK : SDIO_ERR_TIMEOUT;
}
