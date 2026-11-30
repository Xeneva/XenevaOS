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

#ifndef __BT_H__
#define __BT_H__

#include <stdint.h>

#define BT_GET_INFO  0x4201
#define BT_SCAN      0x4202
#define BT_CONNECT   0x4203
#define BT_DISCONNECT 0x4204
#define BT_READ_NAME 0x4205
#define BT_PAIR      0x4206
#define BT_PASSKEY   0x4207
#define BT_CONFIRM   0x4208
#define BT_AUDIO     0x4209
#define BT_A2DP      0x420A
#define BT_FORGET    0x420B

/* Maibra over Bluetooth (Process/maibrad): one L2CAP channel on PSM 0x1001
 * to another Xeneva device found by its LE advertisement. ENABLE, CONNECT
 * and CLOSE run on bthost (BtMbrCtl); PEERS, STATUS, SEND and RECV run on
 * the caller and never block. */
#define BT_MBR_ENABLE  0x4210   /* BtMbrCtl.name: advertise as a Maibra device, scan for others */
#define BT_MBR_PEERS   0x4211   /* BtMbrPeers: Maibra devices heard in the last 10 s          */
#define BT_MBR_CONNECT 0x4212   /* BtMbrCtl.addr: link + channel to that device               */
#define BT_MBR_CLOSE   0x4213   /* close the channel (and the link if it was ours)            */
#define BT_MBR_STATUS  0x4214   /* BtMbrStatus                                                */
#define BT_MBR_SEND    0x4215   /* BtMbrIo: queue bytes, done = how many fitted (may be 0)    */
#define BT_MBR_RECV    0x4216   /* BtMbrIo: take received bytes, done = how many              */

#define BT_MBR_NAME      16
#define BT_MBR_MAX_PEERS 8

#define BT_MBR_ST_IDLE    0
#define BT_MBR_ST_OPENING 1
#define BT_MBR_ST_OPEN    2
#define BT_MBR_DIR_OUT    1     /* we connected                                              */
#define BT_MBR_DIR_IN     2     /* the other device connected to us                         */

typedef struct _bt_mbr_peer_ {
	uint8_t addr[6];
	int8_t rssi;                  /* dBm, smoothed */
	uint8_t reserved;
	uint32_t age_ms;              /* since the last advertisement */
	char name[BT_MBR_NAME];
} BtMbrPeer;

typedef struct _bt_mbr_peers_ {
	uint32_t count;
	uint32_t reserved;
	BtMbrPeer peers[BT_MBR_MAX_PEERS];
} BtMbrPeers;

typedef struct _bt_mbr_ctl_ {
	uint8_t addr[6];
	uint16_t reserved;
	char name[BT_MBR_NAME];
	int32_t status;               /* BT_OK or BT_ERR */
	char msg[40];
} BtMbrCtl;

typedef struct _bt_mbr_status_ {
	uint32_t state;               /* BT_MBR_ST_* */
	uint32_t dir;                 /* BT_MBR_DIR_* */
	uint32_t gen;                 /* bumped whenever a channel opens */
	uint8_t peer[6];
	uint16_t mtu;
} BtMbrStatus;

typedef struct _bt_mbr_io_ {
	void* buf;
	uint32_t len;
	uint32_t gen;                 /* the channel this I/O is for (BtMbrStatus.gen) */
	uint32_t done;
	int32_t closed;               /* 1: that channel is gone, nothing more will come */
} BtMbrIo;

#define BT_OK            0
#define BT_ERR           1
#define BT_NEED_CONFIRM  2
#define BT_NO_AUDIO      3

#define BT_MAX_SCAN  64
/* Classic inquiry result. LE address types remain 0 (public) and 1 (random). */
#define BT_ADDR_BREDR 2
#define BT_NAME_LEN  32

typedef struct _bt_scan_ent_ {
	uint8_t addr[6];
	uint8_t addr_type;
	int8_t rssi;
	char name[BT_NAME_LEN];
} BtScanEnt;

typedef struct _bt_info_ {
	uint8_t bd_addr[6];
	uint8_t hci_ver;
	uint16_t acl_mtu;
	uint16_t iso_mtu;
	uint8_t iso;
	uint8_t connected;
	uint8_t encrypted;
	uint8_t peer[6];
	uint8_t peer_type;
	char peer_name[64];
	char msg[80];
	uint32_t passkey;
	int status;
	int nscan;
	int card_id;
	BtScanEnt scan[BT_MAX_SCAN];
} BtInfo;

typedef struct _au_bt_usb_ops_ {
	void* ctx;
	int (*control)(void* ctx, uint8_t bm, uint8_t req, uint16_t val, uint16_t idx, uint8_t* data,
				   uint16_t len, int data_in);
	int (*intr)(void* ctx, uint8_t* data, uint16_t cap);
	int (*bulk_out)(void* ctx, const uint8_t* data, uint16_t len);
	int (*bulk_in)(void* ctx, uint8_t* data, uint16_t cap);
	int (*iso_out)(void* ctx, const uint8_t* data, uint16_t len);
	int has_iso;
} AuBtUsbOps;

extern void AuBtUsbReady(const AuBtUsbOps* ops);
extern void AuBtUsbDetach(void);
extern void AuVirtioBtInitialize(uint64_t device, int bus, int dev, int func);

/* Kernel exports for Bluetooth driver modules (same linkage rules as
 * aurora.h's AU_EXTERN AU_EXPORT, spelled out so user space can keep
 * including this header for the ioctl definitions above). */
#ifdef __cplusplus
#define AU_BT_LINKAGE extern "C"
#else
#define AU_BT_LINKAGE extern
#endif
#ifdef __GNUC__
#define AU_BT_EXPORT __attribute__((visibility("default")))
#else
#define AU_BT_EXPORT __declspec(dllexport)
#endif

#define BT_LOCAL_NAME_MAX 32

/*
 * AuBtSetLocalName -- name the controller advertises once the host stack
 * brings it up: written with HCI Write Local Name, carried in the classic
 * EIR and LE advertising data, with inquiry + page scan enabled so other
 * devices discover it. Call before AuBtH4UartReady. Without a name
 * (the QEMU paths) the controller stays non-discoverable.
 */
AU_BT_LINKAGE AU_BT_EXPORT void AuBtSetLocalName(const char* name);

/*
 * AuBtSetAutoAudio -- for boards without a console: bthost pairs the first
 * headset found in pairing mode, starts A2DP on it and reconnects it when
 * the link drops. Call before AuBtH4UartReady.
 */
AU_BT_LINKAGE AU_BT_EXPORT void AuBtSetAutoAudio(int on);

/*
 * AuBtH4UartReady -- hand an already programmed PL011 (baud rate, flow
 * control, controller firmware loaded) to the host stack as an H4
 * transport. Runs controller bring-up on the calling thread (which must
 * be a kernel thread, after the scheduler started) and starts bthost.
 * Returns 0 on success, -1 if a transport is already attached.
 */
AU_BT_LINKAGE AU_BT_EXPORT int AuBtH4UartReady(volatile uint32_t* pl011);

/*
 * AuBtH4UartReadyNs16550 -- same, for a 16550-style UART with 32-bit
 * registers 4 bytes apart (Pi 5 "brcm,bcm7271-uart"), already programmed
 * with auto RTS/CTS flow control.
 */
AU_BT_LINKAGE AU_BT_EXPORT int AuBtH4UartReadyNs16550(volatile uint32_t* regs);

#endif
