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
#include <Fs/vfs.h>
#include <Net/ethernet.h>
#include <Mm/kmalloc.h>
#include <Sync/bkl.h>
#include <Cred/group.h>
#include <string.h>

/*
 * wlan0 (milestone 7). The ioctls and write() run in whoever calls them
 * (a syscall, the network stack) holding the BKL with IRQs masked: they
 * never touch the chip and never wait. They queue requests and frames
 * and read published state, all under dev->lock; the driver thread does
 * the SDIO work.
 *
 *   transmit: write() -> txq (8 frames) -> thread -> SDPCM data channel
 *   receive:  thread -> rxq (16 frames) -> AuEthernetHandle, under the
 *             BKL, from the thread or from the stack's rx poll hook
 *
 * Memory: the queues are 24 x 1.5 KiB, static; nothing is allocated per
 * frame.
 */

static Cyw43455* g_dev;
static CywFrame txq[CYW_TXQ_SLOTS];
static CywFrame rxq[CYW_RXQ_SLOTS];
static uint8_t tx_tmp[CYW_ETH_MAX];
/* AuEthernetHandle can re-enter the rx poll hook: one buffer per level */
#define DELIVER_DEPTH 4
static uint8_t deliver_buf[DELIVER_DEPTH][CYW_ETH_MAX];
static int deliver_depth;

static uint64_t lock(void) {
	return AuAcquireSpinlockIrqSave(g_dev->lock);
}

static void unlock(uint64_t f) {
	AuReleaseSpinlockIrqRestore(g_dev->lock, f);
}

/* ------------------------------------------------------------------
 * Frames
 * ------------------------------------------------------------------ */

static size_t net_write(AuVFSNode* node, AuVFSNode* file, uint64_t* buffer, uint32_t len) {
	(void)node;
	(void)file;
	Cyw43455* dev = g_dev;
	if (!dev || !dev->connected || !buffer || len < 14 || len > CYW_ETH_MAX)
		return len;
	uint64_t f = lock();
	if (dev->txq_head - dev->txq_tail < CYW_TXQ_SLOTS) {
		CywFrame* fr = &txq[dev->txq_head % CYW_TXQ_SLOTS];
		memcpy(fr->data, buffer, len);
		fr->len = (uint16_t)len;
		dev->txq_head++;
	} else {
		dev->tx_drops++;
	}
	unlock(f);
	cyw_net_wake();
	return len;
}

/* thread: a received frame, queued for the stack */
void cyw_net_rx(Cyw43455* dev, const uint8_t* eth, uint32_t len) {
	if (len < 14 || len > CYW_ETH_MAX)
		return;
	uint64_t f = lock();
	if (dev->rxq_head - dev->rxq_tail < CYW_RXQ_SLOTS) {
		CywFrame* fr = &rxq[dev->rxq_head % CYW_RXQ_SLOTS];
		memcpy(fr->data, eth, len);
		fr->len = (uint16_t)len;
		dev->rxq_head++;
	} else {
		dev->rx_drops++;
	}
	unlock(f);
	dev->last_traffic_ms = cyw_now_ms();
}

/* BKL held: hand queued frames to the stack */
static void drain(void) {
	Cyw43455* dev = g_dev;
	if (!dev || !dev->nic || deliver_depth >= DELIVER_DEPTH)
		return;
	int d = deliver_depth++;
	for (;;) {
		uint64_t f = lock();
		if (dev->rxq_tail == dev->rxq_head) {
			unlock(f);
			break;
		}
		CywFrame* fr = &rxq[dev->rxq_tail % CYW_RXQ_SLOTS];
		uint32_t len = fr->len;
		memcpy(deliver_buf[d], fr->data, len);
		dev->rxq_tail++;
		unlock(f);
		AuEthernetHandle(deliver_buf[d], (int)len, dev->nic);
	}
	deliver_depth--;
}

/* the stack's rx poll hook (socket waits, TCP, ARP): BKL held */
static void net_rx_poll(void) {
	drain();
}

/* thread: deliver what arrived */
void cyw_net_deliver(Cyw43455* dev) {
	if (dev->rxq_tail == dev->rxq_head)
		return;
	AuBKLLock();
	drain();
	AuBKLUnlock();
}

/* thread: send queued frames while the dongle takes them */
int cyw_net_tx_pump(Cyw43455* dev) {
	int sent = 0;
	while (cyw_tx_ready(dev)) {
		uint64_t f = lock();
		if (dev->txq_tail == dev->txq_head) {
			unlock(f);
			break;
		}
		CywFrame* fr = &txq[dev->txq_tail % CYW_TXQ_SLOTS];
		uint32_t len = fr->len;
		memcpy(tx_tmp, fr->data, len);
		dev->txq_tail++;
		unlock(f);
		if (dev->connected)
			cyw_send_data(dev, tx_tmp, len);
		sent++;
	}
	return sent;
}

/* ------------------------------------------------------------------
 * Requests and published state
 * ------------------------------------------------------------------ */

int cyw_net_take_request(Cyw43455* dev, CywRequest* out) {
	uint64_t f = lock();
	*out = dev->req;
	memset(&dev->req, 0, sizeof(dev->req));
	unlock(f);
	return out->scan || out->connect || out->disconnect;
}

void cyw_net_publish_scan(Cyw43455* dev, int scanning) {
	static WifiScanResult r;
	memset(&r, 0, sizeof(r));
	uint32_t n = dev->nbss < WIFI_MAX_BSS ? dev->nbss : WIFI_MAX_BSS;
	for (uint32_t i = 0; i < n; i++) {
		const CywBss* b = &dev->bss[i];
		WifiBssInfo* o = &r.bss[i];
		memcpy(o->ssid, b->ssid, b->ssid_len);
		o->ssid_len = b->ssid_len;
		memcpy(o->bssid, b->bssid, 6);
		o->channel = b->channel;
		o->rssi = (int8_t)(b->rssi < -127 ? -127 : (b->rssi > 0 ? 0 : b->rssi));
		o->security = b->security;
		o->rsn = b->security != WIFI_SEC_OPEN;
	}
	r.count = n;
	r.scanning = (uint32_t)scanning;
	uint64_t f = lock();
	dev->pub_scan = r;
	unlock(f);
}

static void copy_n(char* dst, const char* src, uint32_t size) {
	uint32_t i = 0;
	for (; src[i] && i < size - 1; i++)
		dst[i] = src[i];
	dst[i] = 0;
}

static int net_ioctl(AuVFSNode* file, int code, void* arg) {
	(void)file;
	Cyw43455* dev = g_dev;
	AuNetworkDevice* nd = dev ? dev->ndev : 0;
	if (!nd)
		return 1;
	uint64_t f;
	switch (code) {
	case AUNET_GET_HARDWARE_ADDRESS:
		if (!arg)
			return 1;
		memcpy(arg, nd->mac, 6);
		return 0;
	case AUNET_GET_IPV4_ADDRESS:
		if (!arg)
			return 1;
		memcpy(arg, &nd->ipv4addr, 4);
		return 0;
	case AUNET_SET_IPV4_ADDRESS:
		if (!arg)
			return 1;
		memcpy(&nd->ipv4addr, arg, 4);
		AuNetAddConnectedRoute4(dev->nic, "wlan0");
		return 0;
	case AUNET_GET_GATEWAY_ADDRESS:
		if (!arg)
			return 1;
		memcpy(arg, &nd->ipv4gateway, 4);
		return 0;
	case AUNET_SET_GATEWAY_ADDRESS:
		if (!arg)
			return 1;
		memcpy(&nd->ipv4gateway, arg, 4);
		AuNetAddDefaultRoute4(dev->nic, "wlan0");
		return 0;
	case AUNET_GET_SUBNET_MASK:
		if (!arg)
			return 1;
		memcpy(arg, &nd->ipv4subnet, 4);
		return 0;
	case AUNET_SET_SUBNET_MASK:
		if (!arg)
			return 1;
		memcpy(&nd->ipv4subnet, arg, 4);
		AuNetAddConnectedRoute4(dev->nic, "wlan0");
		return 0;
	case AUNET_GET_LINK_STATUS:
		if (!arg)
			return 1;
		memcpy(arg, &nd->linkStatus, sizeof(nd->linkStatus));
		return 0;
	case WIFI_SCAN:
		f = lock();
		dev->req.scan = 1;
		dev->pub_scan.scanning = 1;
		unlock(f);
		cyw_net_wake();
		return 0;
	case WIFI_GET_SCAN:
		if (!arg)
			return 1;
		f = lock();
		memcpy(arg, &dev->pub_scan, sizeof(WifiScanResult));
		unlock(f);
		return 0;
	case WIFI_CONNECT: {
		const WifiConnectReq* rq = (const WifiConnectReq*)arg;
		if (!rq || !rq->ssid[0])
			return 1;
		f = lock();
		copy_n(dev->req.ssid, rq->ssid, sizeof(dev->req.ssid));
		copy_n(dev->req.pass, rq->pass, sizeof(dev->req.pass));
		dev->req.connect = 1;
		dev->req.disconnect = 0;
		copy_n(dev->pub_status.state, "joining", sizeof(dev->pub_status.state));
		copy_n(dev->pub_status.detail, "", sizeof(dev->pub_status.detail));
		copy_n(dev->pub_status.ssid, rq->ssid, sizeof(dev->pub_status.ssid));
		unlock(f);
		cyw_net_wake();
		return 0;
	}
	case WIFI_DISCONNECT:
		f = lock();
		dev->req.disconnect = 1;
		dev->req.connect = 0;
		unlock(f);
		cyw_net_wake();
		return 0;
	case WIFI_GET_STATUS:
		if (!arg)
			return 1;
		f = lock();
		memcpy(arg, &dev->pub_status, sizeof(WifiStatus));
		unlock(f);
		return 0;
	case WIFI_UPLINK:
		return 0; /* the QEMU simulation's bridge; nothing to do here */
	default:
		return 1;
	}
}

/** 
 * @brief cyw_net_register -- create wlan0 once the firmware runs and the MAC is
 * known. The rx poll hook is the stack's only one: taken when no
 * virtio-net owns it (the Pi 5 has none)
 * @param dev -- Pointer to Cyw43455 device structure
 */
int cyw_net_register(Cyw43455* dev) {
	g_dev = dev;
	dev->lock = AuCreateSpinlock(false);
	dev->nic = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	dev->ndev = (AuNetworkDevice*)kmalloc(sizeof(AuNetworkDevice));
	if (!dev->lock || !dev->nic || !dev->ndev) {
		CYW_LOG("[cyw43455]: no memory for wlan0 \r\n");
		return SDIO_ERR_INVAL;
	}
	memset(dev->nic, 0, sizeof(AuVFSNode));
	memset(dev->ndev, 0, sizeof(AuNetworkDevice));
	memcpy(dev->ndev->mac, dev->mac, 6);
	dev->ndev->type = NETDEV_TYPE_802_11;
	strcpy(dev->nic->filename, "wlan0");
	dev->nic->flags = FS_FLAG_DEVICE;
	dev->nic->write = net_write;
	dev->nic->iocontrol = net_ioctl;
	dev->nic->device = dev->ndev;
	/* device nodes are permission checked on every open: the launcher's
	 * wi-fi view and the netmngr it starts run as the normal user, so the
	 * node belongs to the world group */
	dev->nic->uid = 0;
	dev->nic->gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD);
	dev->assoc_status = -1;
	cyw_set_status(dev, "idle", "");
	cyw_net_publish_scan(dev, 0);

	AuBKLLock();
	AuAddNetAdapter(dev->nic, (char*)"wlan0");
	int hook = AuGetNetworkAdapter((char*)"virtio-net") == 0;
	if (hook)
		AuNetRegisterRxPoll(net_rx_poll);
	AuBKLUnlock();
	CYW_LOG("[cyw43455]: wlan0 registered%s \r\n", hook ? ", rx poll hook installed" : "");
	return SDIO_OK;
}
