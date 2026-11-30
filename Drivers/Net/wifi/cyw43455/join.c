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
 * Joining and leaving a network (milestone 6), as brcmfmac's
 * brcmf_cfg80211_connect does it for wpa_supplicant: security iovars,
 * our RSN IE ("wpaie"), the "join" iovar aimed at the BSS the scan
 * found, then the firmware's events. WPA2-PSK keys come from the host
 * supplicant (eapol.c) and go in with "wsec_key".
 */

#define JOIN_TIMEOUT_MS		15000

static void copy_str(char* dst, uint32_t size, const char* src) {
	uint32_t i = 0;
	for (; src && src[i] && i < size - 1; i++)
		dst[i] = src[i];
	dst[i] = 0;
}

/* the state the ioctls hand out (WIFI_GET_STATUS) */
void cyw_set_status(Cyw43455* dev, const char* state, const char* detail) {
	copy_str(dev->wstate, sizeof(dev->wstate), state);
	copy_str(dev->detail, sizeof(dev->detail), detail ? detail : "");
	if (!dev->lock)
		return;
	WifiStatus st;
	memset(&st, 0, sizeof(st));
	copy_str(st.state, sizeof(st.state), dev->wstate);
	copy_str(st.detail, sizeof(st.detail), dev->detail);
	copy_str(st.ssid, sizeof(st.ssid), dev->ssid);
	memcpy(st.bssid, dev->bssid, 6);
	st.link = dev->connected;
	st.rsn = dev->security != WIFI_SEC_OPEN;
	st.rssi = dev->rssi;
	uint64_t f = AuAcquireSpinlockIrqSave(dev->lock);
	dev->pub_status = st;
	AuReleaseSpinlockIrqRestore(dev->lock, f);
}

/*
 * cyw_install_key -- struct brcmf_wsec_key_le through "wsec_key": the
 * pairwise key against the AP's address, the group key as the primary
 * key of its index with the receive sequence counter it came with
 */
int cyw_install_key(Cyw43455* dev, int pairwise, int index, const uint8_t* key, uint32_t len, uint32_t algo,
	const uint8_t* rsc) {
	uint8_t k[WSEC_KEY_SIZE];
	if (len > 32)
		return SDIO_ERR_INVAL;
	memset(k, 0, sizeof(k));
	cyw_put_le32(k + 0, (uint32_t)index);
	cyw_put_le32(k + 4, len);
	/* a TKIP key goes in exactly as the EAPOL message carried it: TK, then
	 * the authenticator's Tx MIC key (what we check received frames with),
	 * then its Rx MIC key. Linux gets the same bytes to the firmware with
	 * two swaps that cancel: wpa_supplicant_install_gtk swaps the MIC halves
	 * for nl80211, brcmf_cfg80211_add_key swaps them back for a station.
	 * Swapping once here broke every broadcast frame (TKIP MIC failures, the
	 * AP's countermeasures deauthenticate us, ARP requests never arrive) */
	memcpy(k + 8, key, len);
	cyw_put_le32(k + 112, algo);
	cyw_put_le32(k + 116, pairwise ? 0 : BRCMF_PRIMARY_KEY);
	if (rsc) {
		cyw_put_le32(k + 132, 1); /* iv_initialized */
		cyw_put_le32(k + 140, (uint32_t)rsc[2] | ((uint32_t)rsc[3] << 8) | ((uint32_t)rsc[4] << 16) |
								  ((uint32_t)rsc[5] << 24));
		cyw_put_le16(k + 144, (uint16_t)(rsc[0] | (rsc[1] << 8)));
	}
	if (pairwise)
		memcpy(k + 156, dev->bssid, 6);
	int r = cyw_iovar_set(dev, "wsec_key", k, sizeof(k));
	if (r)
		CYW_LOG("[cyw43455]: %s key not installed \r\n", pairwise ? "pairwise" : "group");
	else if (!pairwise)
		CYW_LOG("[cyw43455]: group key %d installed (%s%s) \r\n", (uint64_t)index,
				algo == CRYPTO_ALGO_TKIP ? "TKIP" : "AES",
				algo == CRYPTO_ALGO_TKIP ? ", MIC keys in EAPOL order" : "");
	return r;
}

/* strongest scan entry with this SSID */
static const CywBss* find_bss(Cyw43455* dev, const char* ssid) {
	const CywBss* best = 0;
	uint32_t n = (uint32_t)strlen(ssid);
	for (uint32_t i = 0; i < dev->nbss; i++) {
		const CywBss* b = &dev->bss[i];
		if (b->ssid_len == n && !memcmp(b->ssid, ssid, n) && (!best || b->rssi > best->rssi))
			best = b;
	}
	return best;
}

static void disassoc(Cyw43455* dev) {
	uint8_t scb[12];
	memset(scb, 0, sizeof(scb));
	cyw_put_le32(scb, WLAN_REASON_DEAUTH_LEAVING);
	memcpy(scb + 4, dev->bssid, 6);
	int32_t fwerr = 0;
	cyw_dcmd(dev, BRCMF_C_DISASSOC, scb, sizeof(scb), 1, &fwerr);
}

static void link_down(Cyw43455* dev) {
	dev->connected = 0;
	dev->link_up = 0;
	dev->supp.active = 0;
	if (dev->ndev) {
		dev->ndev->linkStatus = 0;
		/* a new network hands out a new address */
		dev->ndev->ipv4addr = 0;
		dev->ndev->ipv4gateway = 0;
		dev->ndev->ipv4subnet = 0;
	}
}

/* cyw_leave -- disassociate (brcmf_link_down) */
void cyw_leave(Cyw43455* dev, const char* why) {
	if (dev->connected || dev->link_up || dev->assoc_status >= 0)
		disassoc(dev);
	link_down(dev);
	dev->assoc_status = -1;
	memset(&dev->supp, 0, sizeof(dev->supp));
	cyw_set_status(dev, "idle", why);
	CYW_LOG("[cyw43455]: left the network (%s) \r\n", why ? why : "");
}

static int fail(Cyw43455* dev, const char* why) {
	CYW_LOG("[cyw43455]: join failed: %s \r\n", why);
	if (dev->assoc_status >= 0 || dev->link_up)
		disassoc(dev);
	link_down(dev);
	memset(&dev->supp, 0, sizeof(dev->supp));
	/* wifictl and the launcher stop waiting at "failed" */
	cyw_set_status(dev, dev->join_retrying ? "joining" : "failed", why);
	return SDIO_ERR_IO;   /* worth another try: radio trouble looks like this */
}

/* a failure another try can't fix (bad input, cancelled, a MIC failure) */
static int fail_final(Cyw43455* dev, const char* why) {
	fail(dev, why);
	cyw_set_status(dev, "failed", why);
	return SDIO_ERR_INVAL;
}

/* keys ready from the supplicant: in, then the port is open */
static int install_pending_keys(Cyw43455* dev) {
	int r = SDIO_OK;
	if (dev->supp.ptk_pending) {
		/* message 4 goes out in the clear: give it a moment before the
		 * pairwise key exists (brcmf_netdev_wait_pend8021x) */
		/* the dongle may still hold it in its queue (busy channel, AP
		 * slow to ack): installed too early, M4 leaves encrypted, the AP
		 * drops it and later deauths us with reason 15 */
		cyw_sleep_ms(120);
		r = cyw_install_key(dev, 1, 0, dev->supp.ptk + 32, 16, CRYPTO_ALGO_AES_CCM, 0);
		dev->supp.ptk_pending = 0;
	}
	if (!r && dev->supp.gtk_pending) {
		uint32_t algo = dev->supp.group_cipher == RSN_CIPHER_TKIP ? CRYPTO_ALGO_TKIP : CRYPTO_ALGO_AES_CCM;
		r = cyw_install_key(dev, 0, dev->supp.gtk_idx, dev->supp.gtk, dev->supp.gtk_len, algo, dev->supp.gtk_rsc);
		dev->supp.gtk_pending = 0;
	}
	return r;
}

/*
 * cyw_join -- connect to a network by SSID: open or WPA2-PSK (WPA2/WPA3
 * transition networks join as WPA2). Blocks the driver thread until the
 * link is up or the attempt failed; the status tells which
 */
int cyw_join(Cyw43455* dev, const char* ssid, const char* pass) {
	if (dev->connected || dev->link_up)
		cyw_leave(dev, "switching networks");
	copy_str(dev->ssid, sizeof(dev->ssid), ssid);
	dev->ssid_len = (uint8_t)strlen(dev->ssid);
	if (!dev->ssid_len)
		return fail_final(dev, "no network name");
	cyw_set_status(dev, "joining", "looking for the network");

	const CywBss* b = find_bss(dev, dev->ssid);
	if (!b) {
		cyw_wlan_scan(dev, 10000);
		cyw_net_publish_scan(dev, 0);
		b = find_bss(dev, dev->ssid);
	}
	dev->security = b ? b->security : (pass && pass[0] ? WIFI_SEC_WPA2 : WIFI_SEC_OPEN);
	memset(dev->bssid, 0xFF, 6);
	if (b)
		memcpy(dev->bssid, b->bssid, 6);

	int secure = 0;
	switch (dev->security) {
	case WIFI_SEC_OPEN:
		break;
	case WIFI_SEC_WPA2:
	case WIFI_SEC_WPA2_WPA3:
		secure = 1;
		break;
	case WIFI_SEC_WPA3:
		return fail_final(dev, "WPA3-only networks are not supported yet");
	default:
		return fail_final(dev, "this kind of security is not supported");
	}
	uint8_t group = RSN_CIPHER_CCMP;
	if (secure) {
		if (!pass || !pass[0])
			return fail_final(dev, "this network needs a password");
		if (b && b->rsn_group && !b->rsn_ccmp)
			return fail_final(dev, "TKIP-only networks are not supported");
		if (b && b->rsn_group == RSN_CIPHER_TKIP)
			group = RSN_CIPHER_TKIP; /* WPA/WPA2 mixed: TKIP broadcast */
		if (cyw_supp_start(dev, pass))
			return fail_final(dev, "a password has 8 to 63 characters");
		dev->supp.group_cipher = group;
		dev->supp.ie_len = (uint8_t)cyw_rsn_ie(dev->supp.ie, group);
	} else {
		memset(&dev->supp, 0, sizeof(dev->supp));
	}

	cyw_set_status(dev, "joining", b ? "associating" : "associating (not seen by the scan)");
	cyw_iovar_set_int(dev, "wpa_auth", secure ? WPA2_AUTH_PSK : WPA_AUTH_DISABLED);
	cyw_iovar_set_int(dev, "auth", 0);
	/* brcmf_set_wsec_mode: pairwise | group cipher */
	cyw_iovar_set_int(dev, "wsec", secure ? (AES_ENABLED | (group == RSN_CIPHER_TKIP ? TKIP_ENABLED : 0)) : 0);
	/* (no "sup_wpa": this firmware has no in-dongle supplicant) */
	if (secure)
		cyw_iovar_set(dev, "wpaie", dev->supp.ie, dev->supp.ie_len);

	dev->assoc_status = -1;
	dev->lost = 0;
	dev->lost_reason = 0;
	dev->link_up = 0;
	dev->connected = 0;

	/* struct brcmf_ext_join_params_le: SSID, join scan parameters (all
	 * default), then the BSSID and channel the scan saw */
	uint8_t p[72];
	memset(p, 0, sizeof(p));
	cyw_put_le32(p, dev->ssid_len);
	memcpy(p + 4, dev->ssid, dev->ssid_len);
	p[36] = 0xFF; /* scan_type: default */
	cyw_put_le32(p + 40, 0xFFFFFFFFu);
	cyw_put_le32(p + 44, 0xFFFFFFFFu);
	cyw_put_le32(p + 48, 0xFFFFFFFFu);
	cyw_put_le32(p + 52, 0xFFFFFFFFu);
	memcpy(p + 56, dev->bssid, 6);
	uint32_t size = 68;
	if (b && b->chanspec) {
		cyw_put_le32(p + 64, 1);
		cyw_put_le16(p + 68, b->chanspec);
		size = 70;
	}
	if (cyw_iovar_set(dev, "join", p, size)) {
		/* older firmware: plain WLC_SET_SSID with the SSID */
		int32_t fwerr = 0;
		if (cyw_dcmd(dev, BRCMF_C_SET_SSID, p, 36, 1, &fwerr) || fwerr)
			return fail(dev, "the firmware refused the join");
	}
	CYW_LOG("[cyw43455]: joining \"%s\" (%s, group cipher %s) \r\n", dev->ssid, cyw_security_name(dev->security),
		!secure ? "none" : (group == RSN_CIPHER_TKIP ? "TKIP" : "CCMP"));

	uint64_t start = cyw_now_ms();
	while (cyw_now_ms() - start < JOIN_TIMEOUT_MS) {
		cyw_service(dev);
		/* a disconnect or another network asked for meanwhile wins */
		uint64_t f = AuAcquireSpinlockIrqSave(dev->lock);
		int newer = dev->req.disconnect || dev->req.connect;
		AuReleaseSpinlockIrqRestore(dev->lock, f);
		if (newer)
			return fail_final(dev, "cancelled");
		if (dev->assoc_status > 0) {
			if (dev->assoc_status == BRCMF_E_STATUS_NO_NETWORKS)
				return fail(dev, "network not found");
			if (dev->assoc_status == BRCMF_E_STATUS_TIMEOUT)
				return fail(dev, "no answer from the access point");
			return fail(dev, "the access point refused us");
		}
		if (dev->lost) {
			if (secure && dev->supp.m1_count)
				return fail(dev, "wrong password?");
			return fail(dev, "the access point dropped us");
		}
		if (!secure && dev->link_up) {
			dev->connected = 1;
			break;
		}
		if (secure && dev->supp.ptk_pending) {
			if (install_pending_keys(dev))
				return fail(dev, "could not install the keys");
			dev->connected = 1;
			break;
		}
		cyw_sleep_ms(5);
	}
	if (!dev->connected) {
		if (secure && dev->supp.m1_count && dev->supp.mic_failures)
			return fail_final(dev, "wrong password");
		if (secure && dev->supp.m1_count)
			return fail(dev, "handshake timed out (wrong password?)");
		if (dev->link_up)
			return fail(dev, "no handshake from the access point");
		return fail(dev, "join timed out");
	}
	dev->ndev->linkStatus = 1;
	dev->last_traffic_ms = cyw_now_ms();
	/* remembered for a rejoin when the link drops */
	copy_str(dev->rejoin_ssid, sizeof(dev->rejoin_ssid), ssid);
	copy_str(dev->rejoin_pass, sizeof(dev->rejoin_pass), pass ? pass : "");
	dev->rejoin_left = 0;
	cyw_set_status(dev, "connected", "");
	CYW_LOG("[cyw43455]: connected to \"%s\" \r\n", dev->ssid);
	return SDIO_OK;
}

/*
 * cyw_link_watch -- from the thread loop while connected: a lost link,
 * a renewed group key, the signal level now and then
 */
void cyw_link_watch(Cyw43455* dev) {
	static uint64_t last_rssi;
	if (!dev->connected)
		return;
	if (dev->lost) {
		char why[48];
		const char* text = "connection lost";
		if (dev->lost_reason == 15)
			text = "connection lost (handshake timeout)";
		copy_str(why, sizeof(why), text);
		CYW_LOG("[cyw43455]: link lost, reason %d \r\n", (uint64_t)dev->lost_reason);
		link_down(dev);
		dev->assoc_status = -1;
		cyw_set_status(dev, "idle", why);
		if (dev->rejoin_ssid[0]) {
			/* the user did not ask for this: join again by ourselves */
			dev->rejoin_left = 5;
			dev->rejoin_at = cyw_now_ms() + 1000;
			cyw_set_status(dev, "joining", "connection lost, joining again");
		}
		return;
	}
	if (dev->supp.gtk_pending)
		install_pending_keys(dev);
	uint64_t now = cyw_now_ms();
	if (now - last_rssi > 5000) {
		uint8_t scb[12];
		memset(scb, 0, sizeof(scb));
		int32_t fwerr = 0;
		if (!cyw_dcmd(dev, BRCMF_C_GET_RSSI, scb, sizeof(scb), 0, &fwerr) && !fwerr) {
			int32_t rssi = (int32_t)cyw_le32(scb);
			if (rssi != dev->rssi) {
				dev->rssi = rssi;
				cyw_set_status(dev, dev->wstate, dev->detail);
			}
		}
		last_rssi = now;
	}
}

/*
 * cyw_join_retry -- cyw_join up to three times. One lost EAPOL or probe
 * frame on a busy 2.4 GHz channel fails a single attempt ("4-way
 * handshake" then "wrong password?", "network not found"), so a failure
 * that another try can fix gets a fresh scan and another go
 */
int cyw_join_retry(Cyw43455* dev, const char* ssid, const char* pass) {
	int r = SDIO_ERR_IO;
	for (int attempt = 1; attempt <= 3; attempt++) {
		dev->join_retrying = attempt < 3;
		r = cyw_join(dev, ssid, pass);
		dev->join_retrying = 0;
		if (r != SDIO_ERR_IO || attempt == 3)
			break;
		char why[48];
		copy_str(why, sizeof(why), dev->detail);
		CYW_LOG("[cyw43455]: attempt %d failed (%s), trying again \r\n", (uint64_t)attempt, why);
		char d[48];
		copy_str(d, sizeof(d), attempt == 1 ? "trying again (2 of 3)" : "trying again (3 of 3)");
		cyw_set_status(dev, "joining", d);
		/* let the AP forget the half-done association, then look again:
		 * the scan cache may hold a stale BSSID or channel */
		uint64_t until = cyw_now_ms() + 1500;
		while (cyw_now_ms() < until) {
			cyw_service(dev);
			uint64_t f = AuAcquireSpinlockIrqSave(dev->lock);
			int newer = dev->req.disconnect || dev->req.connect;
			AuReleaseSpinlockIrqRestore(dev->lock, f);
			if (newer) {
				cyw_set_status(dev, "failed", why);
				return r;
			}
			cyw_sleep_ms(10);
		}
		dev->nbss = 0;
		cyw_wlan_scan(dev, 10000);
		cyw_net_publish_scan(dev, 0);
	}
	return r;
}

/* from the thread loop: rejoin the last network after a lost link */
void cyw_rejoin_poll(Cyw43455* dev) {
	if (dev->connected || !dev->rejoin_left || cyw_now_ms() < dev->rejoin_at)
		return;
	dev->rejoin_left--;
	CYW_LOG("[cyw43455]: rejoining \"%s\" (%d tries left) \r\n", dev->rejoin_ssid, (uint64_t)dev->rejoin_left);
	char ssid[33], pass[65];
	copy_str(ssid, sizeof(ssid), dev->rejoin_ssid);
	copy_str(pass, sizeof(pass), dev->rejoin_pass);
	int r = cyw_join_retry(dev, ssid, pass);
	memset(pass, 0, sizeof(pass));
	if (r == SDIO_ERR_INVAL)
		dev->rejoin_left = 0;   /* cancelled or a real wrong password */
	else if (r)
		dev->rejoin_at = cyw_now_ms() + 5000;
}

/* the user disconnected or chose another network */
void cyw_rejoin_forget(Cyw43455* dev) {
	memset(dev->rejoin_ssid, 0, sizeof(dev->rejoin_ssid));
	memset(dev->rejoin_pass, 0, sizeof(dev->rejoin_pass));
	dev->rejoin_left = 0;
}
