/**
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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

/*
 * ctrlbluetooth.cpp -- Bluetooth page.
 *
 * /dev/bt0 ioctls (Bt/bt.h). BT_SCAN, BT_CONNECT and BT_PAIR block for
 * seconds, so they run on the Control worker thread; the page shows a busy
 * line and polls for the result. BT_GET_INFO only copies state and runs on
 * the window thread while the worker is idle.
 *
 * Connecting follows "btctl pair": connect, pair (with a passkey to confirm
 * when the device asks for one), then open the audio stream, A2DP for a
 * classic device and LE Audio for a low energy one.
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <sys/_kefile.h>
#include <Bt/bt.h>

#define BT_DEVICE		 "/dev/bt0"
#define BT_LIST_ROW		 48
#define BT_EXPAND_H		 44
#define BT_REFRESH_MS	 2000

/* worker jobs */
#define BT_JOB_SCAN		  1
#define BT_JOB_PAIR		  2
#define BT_JOB_CONFIRM	  3
#define BT_JOB_DISCONNECT 4
#define BT_JOB_FORGET	  5

/* job results */
#define BT_RESULT_OK		   0
#define BT_RESULT_FAILED	   1
#define BT_RESULT_NEED_CONFIRM 2

typedef struct _bt_job_ {
	int op;
	int result;
	BtInfo info;
	char message[80];
} BtJob;

static ControlPage btPage;
static int btFd = -1;
static bool btAdapter;
static BtInfo btState;
static BtJob btJob;
static bool btJobActive;
static int btJobOp;
static char btBusyText[80];
static char btMessage[96];
static bool btNeedConfirm;
static uint32_t btPasskey;
static int btSelected = -1;
static int btHoverRow = -1;
static uint64_t btLastRefresh;

/* visible scan entries, indices into btState.scan */
static int btVisible[BT_MAX_SCAN];
static int btVisibleCount;
static int btRowY[BT_MAX_SCAN];

static ChButton* btScanButton;
static ChButton* btDisconnectButton;
static ChButton* btConnectButton;
static ChButton* btForgetButton;
static ChButton* btConfirmButton;
static ChButton* btRejectButton;

/**
 * @brief ControlBtFormatAddr -- "aa:bb:cc:dd:ee:ff", most significant first
 */
static void ControlBtFormatAddr(const uint8_t* a, char* out, int cap) {
	snprintf(out, cap, "%02x:%02x:%02x:%02x:%02x:%02x", a[5], a[4], a[3], a[2], a[1], a[0]);
}

/**
 * @brief ControlBtRebuildVisible -- named scan entries, the ones worth listing
 */
static void ControlBtRebuildVisible() {
	btVisibleCount = 0;
	int n = btState.nscan;
	if (n < 0)
		n = 0;
	if (n > BT_MAX_SCAN)
		n = BT_MAX_SCAN;
	for (int i = 0; i < n; i++) {
		if (btState.scan[i].name[0])
			btVisible[btVisibleCount++] = i;
	}
	if (btSelected >= btVisibleCount)
		btSelected = -1;
	btHoverRow = -1;
}

/**
 * @brief ControlBtRefresh -- adapter and link state, window thread
 */
static void ControlBtRefresh() {
	if (btFd < 0 || ControlWorkerBusy())
		return;
	BtInfo info;
	memset(&info, 0, sizeof(info));
	int st = _KeFileIoControl(btFd, BT_GET_INFO, &info);
	btAdapter = (st == BT_OK);
	int keep = btState.nscan;
	BtScanEnt keepScan[BT_MAX_SCAN];
	if (keep > 0 && info.nscan <= 0)
		memcpy(keepScan, btState.scan, sizeof(keepScan));
	btState = info;
	if (keep > 0 && info.nscan <= 0) {
		memcpy(btState.scan, keepScan, sizeof(keepScan));
		btState.nscan = keep;
	}
	ControlBtRebuildVisible();
}

/**
 * @brief ControlBtAudioStep -- open the audio stream after pairing
 */
static void ControlBtAudioStep(BtJob* job) {
	int st;
	if (job->info.peer_type == BT_ADDR_BREDR)
		st = _KeFileIoControl(btFd, BT_A2DP, &job->info);
	else
		st = _KeFileIoControl(btFd, BT_AUDIO, &job->info);
	if (st == BT_NO_AUDIO || job->info.status == BT_NO_AUDIO)
		snprintf(job->message, sizeof(job->message), "Connected, the device has no audio stream");
	else if (job->info.card_id >= 0)
		snprintf(job->message, sizeof(job->message), "Connected, playing on sound card %d", job->info.card_id);
	else
		snprintf(job->message, sizeof(job->message), "Connected");
	job->result = BT_RESULT_OK;
}

/**
 * @brief ControlBtJobRun -- runs on the worker thread
 */
static void ControlBtJobRun(void* arg) {
	BtJob* job = (BtJob*)arg;
	int st;
	job->message[0] = 0;
	job->info.msg[0] = 0;
	switch (job->op) {
	case BT_JOB_SCAN:
		_KeFileIoControl(btFd, BT_SCAN, &job->info);
		job->result = BT_RESULT_OK;
		break;
	case BT_JOB_PAIR:
		st = _KeFileIoControl(btFd, BT_CONNECT, &job->info);
		if (st != BT_OK && job->info.status != BT_OK) {
			snprintf(job->message, sizeof(job->message), "Could not connect%s%s", job->info.msg[0] ? ": " : "",
					 job->info.msg);
			job->result = BT_RESULT_FAILED;
			break;
		}
		st = _KeFileIoControl(btFd, BT_PAIR, &job->info);
		if (st == BT_NEED_CONFIRM || job->info.status == BT_NEED_CONFIRM) {
			job->result = BT_RESULT_NEED_CONFIRM;
			break;
		}
		ControlBtAudioStep(job);
		break;
	case BT_JOB_CONFIRM:
		_KeFileIoControl(btFd, BT_CONFIRM, &job->info);
		ControlBtAudioStep(job);
		break;
	case BT_JOB_DISCONNECT:
		_KeFileIoControl(btFd, BT_DISCONNECT, &job->info);
		snprintf(job->message, sizeof(job->message), "Disconnected");
		job->result = BT_RESULT_OK;
		break;
	case BT_JOB_FORGET:
		st = _KeFileIoControl(btFd, BT_FORGET, &job->info);
		if (st == BT_OK)
			snprintf(job->message, sizeof(job->message), "Device forgotten");
		else
			snprintf(job->message, sizeof(job->message), "This device was not paired");
		job->result = st == BT_OK ? BT_RESULT_OK : BT_RESULT_FAILED;
		break;
	}
}

/**
 * @brief ControlBtStartJob -- hand a job to the worker
 * @param op -- BT_JOB_*
 * @param entry -- scan index of the target device, -1 for none
 * @param busy -- line shown while the job runs
 */
static void ControlBtStartJob(int op, int entry, const char* busy) {
	if (btJobActive || btFd < 0)
		return;
	memset(&btJob, 0, sizeof(btJob));
	btJob.op = op;
	btJob.info = btState;
	if (entry >= 0) {
		memcpy(btJob.info.peer, btState.scan[entry].addr, 6);
		btJob.info.peer_type = btState.scan[entry].addr_type;
	}
	if (op == BT_JOB_CONFIRM)
		btJob.info.passkey = btPasskey;
	if (!ControlWorkerSubmit(ControlBtJobRun, &btJob))
		return;
	btJobActive = true;
	btJobOp = op;
	snprintf(btBusyText, sizeof(btBusyText), "%s", busy);
	btMessage[0] = 0;
}

/**
 * @brief ControlBtFinishJob -- take the worker result on the window thread
 */
static void ControlBtFinishJob() {
	btJobActive = false;
	btBusyText[0] = 0;
	if (btJobOp == BT_JOB_SCAN) {
		btState = btJob.info;
		ControlBtRebuildVisible();
		snprintf(btMessage, sizeof(btMessage), "%s", btVisibleCount ? "" : "No devices found");
		return;
	}
	btNeedConfirm = (btJob.result == BT_RESULT_NEED_CONFIRM);
	btPasskey = btJob.info.passkey;
	snprintf(btMessage, sizeof(btMessage), "%s", btJob.message);
	btSelected = -1;
	ControlBtRefresh();
}

/**
 * @brief ControlBtPaint -- everything on the page except the widgets
 */
static int ControlBtPaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int right = x + w - 16;
	int y = ControlDrawPageHeader(canv, page);
	bool busy = btJobActive;

	ControlPageShowChild(page, (ChWidget*)btConfirmButton, false);
	ControlPageShowChild(page, (ChWidget*)btRejectButton, false);
	if (btFd < 0 || !btAdapter) {
		ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT);
		ControlDrawRowLabel(canv, y, "No Bluetooth adapter found", "Bluetooth hardware was not detected on this device");
		ControlPageShowChild(page, (ChWidget*)btScanButton, false);
		ControlPageShowChild(page, (ChWidget*)btDisconnectButton, false);
		ControlPageShowChild(page, (ChWidget*)btConnectButton, false);
		ControlPageShowChild(page, (ChWidget*)btForgetButton, false);
		return y + CONTROL_ROW_HEIGHT + CONTROL_PAGE_MARGIN;
	}

	/* this device */
	/* XEClib formats nothing into a buffer shorter than the format string */
	char addr[32], detail[96];
	ControlBtFormatAddr(btState.bd_addr, addr, sizeof(addr));
	y = ControlDrawSection(canv, "This device", y);
	ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * 2);
	snprintf(detail, sizeof(detail), "Address %s", addr);
	ControlDrawRowLabel(canv, y, "Bluetooth adapter", detail);
	ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT);
	if (btState.connected) {
		char peer[32];
		ControlBtFormatAddr(btState.peer, peer, sizeof(peer));
		snprintf(detail, sizeof(detail), "%s%s", peer, btState.encrypted ? ", encrypted" : "");
		ControlDrawRowLabel(canv, y + CONTROL_ROW_HEIGHT, btState.peer_name[0] ? btState.peer_name : "Connected device",
							detail);
	} else {
		ControlDrawRowLabel(canv, y + CONTROL_ROW_HEIGHT, "Not connected", NULL);
	}
	ControlPageShowChild(page, (ChWidget*)btDisconnectButton, btState.connected && !busy);
	btDisconnectButton->base.x = right - btDisconnectButton->base.w;
	btDisconnectButton->base.y = y + CONTROL_ROW_HEIGHT + (CONTROL_ROW_HEIGHT - btDisconnectButton->base.h) / 2;
	y += CONTROL_ROW_HEIGHT * 2 + 16;

	/* pairing code */
	if (btNeedConfirm && !busy) {
		char code[32];
		snprintf(code, sizeof(code), "Pairing code %06u", (unsigned)btPasskey);
		ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT + 8);
		ControlDrawRowLabel(canv, y + 4, code, "Check that the other device shows the same code");
		btRejectButton->base.x = right - btRejectButton->base.w;
		btRejectButton->base.y = y + 4 + (CONTROL_ROW_HEIGHT - btRejectButton->base.h) / 2;
		btConfirmButton->base.x = btRejectButton->base.x - 8 - btConfirmButton->base.w;
		btConfirmButton->base.y = btRejectButton->base.y;
		ControlPageShowChild(page, (ChWidget*)btConfirmButton, true);
		ControlPageShowChild(page, (ChWidget*)btRejectButton, true);
		y += CONTROL_ROW_HEIGHT + 8 + 16;
	}

	/* busy line or last result */
	const char* line = busy ? btBusyText : btMessage;
	if (line[0]) {
		ControlDrawText(canv, line, x + 4, y + 14, CONTROL_FONT_SMALL + 1,
						busy ? CONTROL_COLOR_ACCENT : CONTROL_COLOR_TEXT_DIM);
		y += 28;
	}

	/* devices */
	int sectionY = y;
	y = ControlDrawSection(canv, "Devices", y);
	ControlPageShowChild(page, (ChWidget*)btScanButton, true);
	bool scanning = busy && btJobOp == BT_JOB_SCAN;
	ControlButtonSetText(btScanButton, scanning ? "Scanning" : "Scan");
	btScanButton->styleFlags = busy ? CH_BUTTON_DISABLED : 0;
	btScanButton->base.x = x + w - btScanButton->base.w;
	btScanButton->base.y = sectionY - 6;

	int listH = 0;
	for (int r = 0; r < btVisibleCount; r++)
		listH += BT_LIST_ROW + (r == btSelected ? BT_EXPAND_H : 0);
	if (!btVisibleCount)
		listH = CONTROL_ROW_HEIGHT;
	ControlDrawCard(canv, x, y, w, listH);
	if (!btVisibleCount)
		ControlDrawRowLabel(canv, y, scanning ? "Searching for devices" : "Press Scan to look for devices", NULL);

	bool expanded = false;
	int ry = y;
	for (int r = 0; r < btVisibleCount; r++) {
		BtScanEnt* e = &btState.scan[btVisible[r]];
		btRowY[r] = ry;
		if (r == btHoverRow && r != btSelected)
			ControlFillRect(canv, x + 1, ry + (r ? 0 : 1), w - 2, BT_LIST_ROW - (r ? 0 : 1), CONTROL_COLOR_HOVER);
		if (r)
			ControlDrawDivider(canv, ry);
		ControlBtFormatAddr(e->addr, addr, sizeof(addr));
		snprintf(detail, sizeof(detail), "%s, %s", e->addr_type == BT_ADDR_BREDR ? "Classic" : "Low energy", addr);
		ControlDrawText(canv, e->name, x + 16, ry + 21, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT);
		ControlDrawText(canv, detail, x + 16, ry + 38, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
		bool current = btState.connected && !memcmp(btState.peer, e->addr, 6);
		if (current) {
			ControlDrawTextRight(canv, "Connected", right, ry + 29, CONTROL_FONT_SMALL, CONTROL_COLOR_SUCCESS);
		} else {
			int level = e->rssi >= -60 ? 4 : e->rssi >= -70 ? 3 : e->rssi >= -80 ? 2 : 1;
			ControlDrawSignal(canv, right - 18, ry + 31, level, CONTROL_COLOR_ACCENT);
		}
		if (r == btSelected) {
			expanded = true;
			int by = ry + BT_LIST_ROW + 4;
			btConnectButton->base.x = x + 16;
			btConnectButton->base.y = by;
			btForgetButton->base.x = btConnectButton->base.x + btConnectButton->base.w + 8;
			btForgetButton->base.y = by;
			btConnectButton->styleFlags = busy ? CH_BUTTON_DISABLED : CONTROL_BUTTON_PRIMARY;
			btForgetButton->styleFlags = busy ? CH_BUTTON_DISABLED : 0;
		}
		ry += BT_LIST_ROW + (r == btSelected ? BT_EXPAND_H : 0);
	}
	ControlPageShowChild(page, (ChWidget*)btConnectButton, expanded);
	ControlPageShowChild(page, (ChWidget*)btForgetButton, expanded);
	y += listH;
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlBtRowAt -- visible device row under a page point, -1 for none
 */
static int ControlBtRowAt(int px, int py) {
	int x = ControlCardX();
	if (px < x || px >= x + ControlCardW(&btPage))
		return -1;
	for (int r = 0; r < btVisibleCount; r++)
		if (py >= btRowY[r] && py < btRowY[r] + BT_LIST_ROW)
			return r;
	return -1;
}

/**
 * @brief ControlBtClick -- a device row clicked opens its actions
 */
static bool ControlBtClick(ControlPage* page, int px, int py) {
	(void)page;
	int r = ControlBtRowAt(px, py);
	if (r < 0)
		return false;
	btSelected = (btSelected == r) ? -1 : r;
	return true;
}

/**
 * @brief ControlBtHover -- highlight the row under the pointer
 */
static bool ControlBtHover(ControlPage* page, int px, int py) {
	(void)page;
	int r = (px < 0) ? -1 : ControlBtRowAt(px, py);
	if (r == btHoverRow)
		return false;
	btHoverRow = r;
	return true;
}

/**
 * @brief ControlBtScanAction -- Scan button
 */
static void ControlBtScanAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	btNeedConfirm = false;
	ControlBtStartJob(BT_JOB_SCAN, -1, "Searching for devices, this takes a few seconds");
	ControlPageRender(&btPage);
}

/**
 * @brief ControlBtConnectAction -- Connect button of the selected device
 */
static void ControlBtConnectAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	if (btSelected < 0)
		return;
	char busy[80];
	snprintf(busy, sizeof(busy), "Connecting to %s", btState.scan[btVisible[btSelected]].name);
	btNeedConfirm = false;
	ControlBtStartJob(BT_JOB_PAIR, btVisible[btSelected], busy);
	ControlPageRender(&btPage);
}

/**
 * @brief ControlBtForgetAction -- Forget button of the selected device
 */
static void ControlBtForgetAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	if (btSelected < 0)
		return;
	ControlBtStartJob(BT_JOB_FORGET, btVisible[btSelected], "Removing the pairing");
	ControlPageRender(&btPage);
}

/**
 * @brief ControlBtDisconnectAction -- Disconnect button
 */
static void ControlBtDisconnectAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	ControlBtStartJob(BT_JOB_DISCONNECT, -1, "Disconnecting");
	ControlPageRender(&btPage);
}

/**
 * @brief ControlBtConfirmAction -- the pairing codes match
 */
static void ControlBtConfirmAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	btNeedConfirm = false;
	ControlBtStartJob(BT_JOB_CONFIRM, -1, "Finishing pairing");
	ControlPageRender(&btPage);
}

/**
 * @brief ControlBtRejectAction -- the pairing codes differ
 */
static void ControlBtRejectAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	btNeedConfirm = false;
	ControlBtStartJob(BT_JOB_DISCONNECT, -1, "Cancelling pairing");
	ControlPageRender(&btPage);
}

/**
 * @brief ControlBtTick -- collect worker results, refresh the link state
 */
static void ControlBtTick(ControlPage* page, uint64_t now) {
	if (btJobActive) {
		if (!ControlWorkerBusy()) {
			ControlBtFinishJob();
			ControlPageRefresh(page);
		}
		return;
	}
	if (now - btLastRefresh >= BT_REFRESH_MS) {
		btLastRefresh = now;
		uint8_t wasConnected = btState.connected;
		uint8_t wasAdapter = btAdapter;
		ControlBtRefresh();
		if (wasConnected != btState.connected || wasAdapter != btAdapter)
			ControlPageRefresh(page);
	}
}

/**
 * @brief ControlBtBuild -- create the page widgets
 */
static void ControlBtBuild(ControlPage* page) {
	btScanButton = ControlCreateButton("Scan", 0, 0, 84, 28, false);
	btScanButton->base.ChActionHandler = ControlBtScanAction;
	ControlPageAdd(page, (ChWidget*)btScanButton);

	btDisconnectButton = ControlCreateButton("Disconnect", 0, 0, 100, 30, false);
	btDisconnectButton->base.ChActionHandler = ControlBtDisconnectAction;
	ControlPageAdd(page, (ChWidget*)btDisconnectButton);

	btConnectButton = ControlCreateButton("Connect", 0, 0, 96, 30, true);
	btConnectButton->base.ChActionHandler = ControlBtConnectAction;
	ControlPageAdd(page, (ChWidget*)btConnectButton);

	btForgetButton = ControlCreateButton("Forget", 0, 0, 96, 30, false);
	btForgetButton->base.ChActionHandler = ControlBtForgetAction;
	ControlPageAdd(page, (ChWidget*)btForgetButton);

	btConfirmButton = ControlCreateButton("Confirm", 0, 0, 90, 30, true);
	btConfirmButton->base.ChActionHandler = ControlBtConfirmAction;
	ControlPageAdd(page, (ChWidget*)btConfirmButton);

	btRejectButton = ControlCreateButton("Cancel", 0, 0, 90, 30, false);
	btRejectButton->base.ChActionHandler = ControlBtRejectAction;
	ControlPageAdd(page, (ChWidget*)btRejectButton);
}

/**
 * @brief ControlBtEnter -- open the adapter and show its state
 */
static void ControlBtEnter(ControlPage* page) {
	(void)page;
	if (btFd < 0)
		btFd = _KeOpenFile((char*)BT_DEVICE, FILE_OPEN_READ_ONLY | FILE_OPEN_WRITE);
	btHoverRow = -1;
	if (btJobActive && !ControlWorkerBusy())
		ControlBtFinishJob();
	ControlBtRefresh();
	btLastRefresh = ControlNowMs();
}

/**
 * @brief ControlBluetoothPage -- the Bluetooth page
 */
ControlPage* ControlBluetoothPage() {
	ControlPageInit(&btPage);
	btPage.title = "Bluetooth";
	btPage.subtitle = "Headphones, speakers and other nearby devices";
	btPage.flags = CONTROL_PAGE_TICKS;
	btPage.Build = ControlBtBuild;
	btPage.Paint = ControlBtPaint;
	btPage.Enter = ControlBtEnter;
	btPage.Tick = ControlBtTick;
	btPage.Click = ControlBtClick;
	btPage.Hover = ControlBtHover;
	return &btPage;
}
