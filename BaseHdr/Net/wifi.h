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

#ifndef __WIFI_H__
#define __WIFI_H__

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* virtio-net registers its Ethernet transmit. wifi.dll sends through it. */
void AuWifiPortalSetTx(void (*fn)(void* frame, uint16_t len));
void AuWifiPortalTx(void* frame, uint16_t len);

/* wifi.dll registers this. virtio-net calls it before AuEthernetHandle.
 * Non-zero means the frame was consumed. */
void AuWifiPortalSetRx(int (*fn)(void* frame, int len));
int AuWifiPortalRx(void* frame, int len);

#define WIFI_SSID_MAX 32
#define WIFI_MAX_BSS  24

/* WifiBssInfo.security */
#define WIFI_SEC_OPEN		0
#define WIFI_SEC_WEP		1
#define WIFI_SEC_WPA		2
#define WIFI_SEC_WPA2		3
#define WIFI_SEC_WPA2_WPA3	4
#define WIFI_SEC_WPA3		5
#define WIFI_SEC_WPA2_EAP	6

typedef struct _wifi_bss_info_ {
	uint8_t ssid[WIFI_SSID_MAX];
	uint8_t ssid_len;
	uint8_t bssid[6];
	uint8_t channel;
	int8_t rssi;
	uint8_t rsn;		/* non-zero: needs a password */
	uint8_t security;	/* WIFI_SEC_* */
} WifiBssInfo;

/* WIFI_SCAN starts a scan and returns at once; WIFI_GET_SCAN returns the
 * last finished one, scanning != 0 while a new one runs */
typedef struct _wifi_scan_result_ {
	uint32_t count;
	uint32_t scanning;
	WifiBssInfo bss[WIFI_MAX_BSS];
} WifiScanResult;

typedef struct _wifi_connect_req_ {
	char ssid[33];
	char pass[64];
} WifiConnectReq;

/*
 * WIFI_CONNECT may return before the link is up (real hardware joins on
 * the driver thread): poll WIFI_GET_STATUS. state is "idle", "scanning",
 * "joining", "handshake", "connected" or "failed" (detail says why); the
 * QEMU simulation reports "run" when connected
 */
typedef struct _wifi_status_ {
	char state[16];
	char ssid[33];
	uint8_t bssid[6];
	int32_t link;
	int32_t rsn;
	int32_t rssi;
	char detail[48];
} WifiStatus;

#ifdef __cplusplus
}
#endif

#endif
