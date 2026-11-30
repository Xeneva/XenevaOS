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
#include "../crypto.h"
#include <string.h>

/*
 * WPA2-PSK supplicant (IEEE 802.11-2020 12.7). The CYW43455 firmware
 * shipped for the Pi has no in-dongle supplicant (no "idsup" in its
 * feature list), so like wpa_supplicant over brcmfmac the host runs the
 * 4-way and group key handshakes over EAPOL data frames and installs the
 * keys with the "wsec_key" iovar.
 *
 * EAPOL-Key frame (after the 14 byte Ethernet header):
 *   0 version, 1 type (3 = key), 2 length (BE)
 *   4 descriptor type (2 = RSN), 5 key info (BE), 7 key length (BE),
 *   9 replay counter (8), 17 nonce (32), 49 IV (16), 65 RSC (8),
 *   73 reserved (8), 81 MIC (16), 97 key data length (BE), 99 key data
 * Descriptor version 2: HMAC-SHA1-128 MIC, AES key wrap for key data.
 */

#define KI_VERSION_MASK 0x0007
#define KI_VERSION_2	0x0002
#define KI_PAIRWISE		0x0008
#define KI_INSTALL		0x0040
#define KI_ACK			0x0080
#define KI_MIC			0x0100
#define KI_SECURE		0x0200
#define KI_ERROR		0x0400
#define KI_ENCRYPTED	0x1000

#define EAPOL_HDR 4
#define KEY_FIXED 95
#define EAPOL_MIN (EAPOL_HDR + KEY_FIXED)

static uint8_t out_frame[14 + EAPOL_MIN + 64];
static uint32_t nonce_ctr;

/** @brief cyw_rsn_ie -- RSN IE the firmware puts in the association request ("wpaie") and M2
 * repeats: version 1, the AP's group cipher (TKIP on WPA/WPA2 mixed
 * networks, else CCMP), CCMP pairwise, PSK 
 */
int cyw_rsn_ie(uint8_t* out, uint8_t group) {
	static const uint8_t ie[22] = {0x30, 20,   0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04,
								   0x01, 0x00, 0x00, 0x0F, 0xAC, 0x04, 0x01, 0x00,
								   0x00, 0x0F, 0xAC, 0x02, 0x00, 0x00};
	memcpy(out, ie, sizeof(ie));
	out[7] = group == RSN_CIPHER_TKIP ? RSN_CIPHER_TKIP : RSN_CIPHER_CCMP;
	return sizeof(ie);
}

static void put_be16(uint8_t* p, uint16_t v) {
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static uint64_t ticks(void) {
	uint64_t t;
	__asm__ volatile("isb\n mrs %0, cntpct_el0" : "=r"(t));
	return t;
}

/* @brief make_nonce -- SNonce: SHA-1 over a counter, the free running counter, both MACs and
 * the ANonce, twice (32 bytes) */
static void make_nonce(Cyw43455* dev, uint8_t out[32]) {
	uint8_t seed[64];
	uint8_t h[20];
	for (int half = 0; half < 2; half++) {
		uint64_t t = ticks();
		nonce_ctr++;
		memcpy(seed, &t, 8);
		memcpy(seed + 8, &nonce_ctr, 4);
		memcpy(seed + 12, dev->mac, 6);
		memcpy(seed + 18, dev->bssid, 6);
		memcpy(seed + 24, dev->supp.anonce, 32);
		seed[56] = (uint8_t)half;
		memcpy(seed + 57, &t, 7);
		wifi_sha1(seed, sizeof(seed), h);
		memcpy(out + half * 16, h, 16);
	}
}

static void derive_ptk(Cyw43455* dev) {
	uint8_t data[76];
	const uint8_t* aa = dev->bssid;
	const uint8_t* spa = dev->mac;
	int m = memcmp(aa, spa, 6) < 0;
	memcpy(data, m ? aa : spa, 6);
	memcpy(data + 6, m ? spa : aa, 6);
	int n = memcmp(dev->supp.anonce, dev->supp.snonce, 32) < 0;
	memcpy(data + 12, n ? dev->supp.anonce : dev->supp.snonce, 32);
	memcpy(data + 44, n ? dev->supp.snonce : dev->supp.anonce, 32);
	wifi_sha1_prf(dev->supp.pmk, 32, "Pairwise key expansion", data, 76, dev->supp.ptk, 48);
}

static int mic_ok(const uint8_t* eapol, uint32_t len, const uint8_t kck[16]) {
	static uint8_t tmp[1024];
	uint8_t mic[20];
	if (len > sizeof(tmp))
		return 0;
	memcpy(tmp, eapol, len);
	memset(tmp + 81, 0, 16);
	wifi_hmac_sha1(kck, 16, tmp, (int)len, mic);
	return memcmp(mic, eapol + 81, 16) == 0;
}

/* @brief send_key -- build and send an EAPOL-Key reply to the AP */
static int send_key(
	Cyw43455* dev, uint16_t info, const uint8_t* nonce, const uint8_t* data, uint32_t data_len) {
	uint8_t* eth = out_frame;
	uint8_t* f = eth + 14;
	if (data_len > 64)
		return SDIO_ERR_INVAL;
	memset(out_frame, 0, sizeof(out_frame));
	memcpy(eth, dev->bssid, 6);
	memcpy(eth + 6, dev->mac, 6);
	put_be16(eth + 12, ETH_P_PAE);
	f[0] = dev->supp.eapol_ver ? dev->supp.eapol_ver : 1;
	f[1] = 3;
	put_be16(f + 2, (uint16_t)(KEY_FIXED + data_len));
	f[4] = 2;
	put_be16(f + 5, info);
	put_be16(f + 7, 0); /* key length: 0 in M2 and M4 (RSN) */
	memcpy(f + 9, dev->supp.replay, 8);
	if (nonce)
		memcpy(f + 17, nonce, 32);
	put_be16(f + 97, (uint16_t)data_len);
	if (data_len)
		memcpy(f + 99, data, data_len);
	uint32_t elen = EAPOL_MIN + data_len;
	uint8_t mic[20];
	wifi_hmac_sha1(dev->supp.ptk, 16, f, (int)elen, mic);
	memcpy(f + 81, mic, 16);
	return cyw_send_data(dev, eth, 14 + elen);
}

/* find the GTK KDE (dd len 00-0F-AC 01) in decrypted key data */
static int take_gtk(Cyw43455* dev, const uint8_t* kd, uint32_t len, const uint8_t* rsc) {
	uint32_t pos = 0;
	while (pos + 2 <= len) {
		uint8_t id = kd[pos], l = kd[pos + 1];
		if (id == 0xDD && l == 0)
			break; /* padding */
		if (pos + 2 + l > len)
			break;
		if (id == 0xDD && l >= 6 && kd[pos + 2] == 0x00 && kd[pos + 3] == 0x0F &&
			kd[pos + 4] == 0xAC && kd[pos + 5] == 0x01) {
			/* OUI, type, key id, reserved, then the key: l = 6 + key */
			uint32_t glen = l - 6;
			if (glen < 5 || glen > sizeof(dev->supp.gtk))
				return -1;
			dev->supp.gtk_idx = kd[pos + 6] & 0x03;
			dev->supp.gtk_len = (uint8_t)glen;
			memcpy(dev->supp.gtk, kd + pos + 8, dev->supp.gtk_len);
			memcpy(dev->supp.gtk_rsc, rsc, 8);
			dev->supp.gtk_pending = 1;
			return 0;
		}
		pos += 2 + l;
	}
	return -1;
}

static int
unwrap_key_data(Cyw43455* dev, const uint8_t* f, uint32_t elen, uint8_t* out, uint32_t* out_len) {
	uint32_t dlen = cyw_be16(f + 97);
	if (99 + dlen > elen || dlen < 24 || dlen > 256 || (dlen % 8))
		return -1;
	if (wifi_aes_unwrap(dev->supp.ptk + 16, f + 99, (int)dlen, out) < 0)
		return -1;
	*out_len = dlen - 8;
	return 0;
}

/** 
 * cyw_supp_start -- a WPA2 join begins: PMK from the passphrase (PBKDF2,
 * 4096 rounds over the SSID), or a 64 digit hex PSK as is
 */
int cyw_supp_start(Cyw43455* dev, const char* pass) {
	memset(&dev->supp, 0, sizeof(dev->supp));
	uint32_t n = (uint32_t)strlen(pass);
	if (n == 64) {
		for (uint32_t i = 0; i < 32; i++) {
			uint8_t v = 0;
			for (int k = 0; k < 2; k++) {
				char c = pass[i * 2 + k];
				v <<= 4;
				if (c >= '0' && c <= '9')
					v |= (uint8_t)(c - '0');
				else if (c >= 'a' && c <= 'f')
					v |= (uint8_t)(c - 'a' + 10);
				else if (c >= 'A' && c <= 'F')
					v |= (uint8_t)(c - 'A' + 10);
				else
					return SDIO_ERR_INVAL;
			}
			dev->supp.pmk[i] = v;
		}
	} else {
		if (n < 8 || n > 63)
			return SDIO_ERR_INVAL;
		wifi_pbkdf2_sha1((const uint8_t*)pass,
						 (int)n,
						 (const uint8_t*)dev->ssid,
						 dev->ssid_len,
						 4096,
						 dev->supp.pmk,
						 32);
	}
	dev->supp.active = 1;
	return SDIO_OK;
}

/** 
 * @brief cyw_supp_rx -- an EAPOL frame from the AP (Ethernet header included):
 * message 1 and 3 of the 4-way handshake, or message 1 of a group key
 * handshake. Replies go out at once; keys are left for the thread
 */
void cyw_supp_rx(Cyw43455* dev, const uint8_t* eth, uint32_t len) {
	if (!dev->supp.active || len < 14 + EAPOL_MIN)
		return;
	const uint8_t* f = eth + 14;
	uint32_t elen = EAPOL_HDR + cyw_be16(f + 2);
	if (f[1] != 3 || elen > len - 14 || elen < EAPOL_MIN || (f[4] != 2 && f[4] != 254))
		return;
	uint16_t info = cyw_be16(f + 5);
	if ((info & KI_VERSION_MASK) != KI_VERSION_2) {
		CYW_LOG("[cyw43455]: EAPOL descriptor version %d not supported \r\n",
				(uint64_t)(info & KI_VERSION_MASK));
		return;
	}
	if (!(info & KI_ACK))
		return;
	/* replay counters must grow (message 1 may repeat with a new one) */
	if (dev->supp.have_replay && memcmp(f + 9, dev->supp.replay, 8) <= 0 && (info & KI_MIC))
		return;
	dev->supp.eapol_ver = f[0];

	if ((info & KI_PAIRWISE) && !(info & KI_MIC)) {
		/* message 1: ANonce -> SNonce, PTK, message 2 with our RSN IE.
		 * The authenticator address is whoever sent it: the scan's BSSID
		 * may be missing (all FF) or another radio of the same AP */
		if (memcmp(dev->bssid, eth + 6, 6)) {
			CYW_LOG("[cyw43455]: EAPOL from %x:%x:%x:%x:%x:%x, not the BSSID joined: using it \r\n",
					(uint64_t)eth[6],
					(uint64_t)eth[7],
					(uint64_t)eth[8],
					(uint64_t)eth[9],
					(uint64_t)eth[10],
					(uint64_t)eth[11]);
			memcpy(dev->bssid, eth + 6, 6);
		}
		memcpy(dev->supp.replay, f + 9, 8);
		dev->supp.have_replay = 1;
		memcpy(dev->supp.anonce, f + 17, 32);
		make_nonce(dev, dev->supp.snonce);
		derive_ptk(dev);
		dev->supp.ptk_ok = 1;
		dev->supp.m1_count++;
		cyw_set_status(dev, "handshake", "4-way handshake");
		send_key(dev,
				 KI_VERSION_2 | KI_PAIRWISE | KI_MIC,
				 dev->supp.snonce,
				 dev->supp.ie,
				 dev->supp.ie_len);
		CYW_LOG("[cyw43455]: EAPOL 1/4 received, 2/4 sent \r\n");
		return;
	}
	if (!dev->supp.ptk_ok || !(info & KI_MIC))
		return;
	if (!mic_ok(f, elen, dev->supp.ptk)) {
		dev->supp.mic_failures++;
		CYW_LOG("[cyw43455]: EAPOL MIC check failed \r\n");
		return;
	}
	memcpy(dev->supp.replay, f + 9, 8);

	uint8_t kd[256];
	uint32_t kdlen = 0;
	if (info & KI_PAIRWISE) {
		/* message 3: GTK in the encrypted key data, then message 4 */
		if (memcmp(f + 17, dev->supp.anonce, 32)) {
			CYW_LOG("[cyw43455]: EAPOL 3/4 ANonce changed, ignored \r\n");
			return;
		}
		if ((info & KI_ENCRYPTED) &&
			(unwrap_key_data(dev, f, elen, kd, &kdlen) || take_gtk(dev, kd, kdlen, f + 65))) {
			CYW_LOG("[cyw43455]: EAPOL 3/4 key data unusable \r\n");
			return;
		}
		send_key(dev, KI_VERSION_2 | KI_PAIRWISE | KI_MIC | KI_SECURE, 0, 0, 0);
		dev->supp.ptk_pending = 1;
		dev->supp.done = 1;
		CYW_LOG("[cyw43455]: EAPOL 3/4 received, 4/4 sent: keys ready \r\n");
	} else {
		/* group key message 1: new GTK, answer with message 2 */
		if (!(info & KI_ENCRYPTED) || unwrap_key_data(dev, f, elen, kd, &kdlen) ||
			take_gtk(dev, kd, kdlen, f + 65)) {
			CYW_LOG("[cyw43455]: group key message unusable \r\n");
			return;
		}
		send_key(dev, KI_VERSION_2 | KI_MIC | KI_SECURE, 0, 0, 0);
		CYW_LOG("[cyw43455]: group key renewed (index %d) \r\n", (uint64_t)dev->supp.gtk_idx);
	}
}
