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
 * ctrlwifi.cpp -- Wi-Fi page.
 *
 * Uses the non blocking station ioctls of /dev/net/wlan0 (Net/wifi.h):
 * WIFI_SCAN and WIFI_CONNECT queue work on the driver thread, the page polls
 * WIFI_GET_SCAN and WIFI_GET_STATUS. Once the link is up, netmngr is started
 * for wlan0 to get an address by DHCP.
 *
 * "Join automatically" keeps the network in wifi.cnf ("ssid NAME" and
 * "pass PASSPHRASE" lines). Init starts "wifictl auto" at boot when that file
 * exists, and copies the disk copy to the root file system first.
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/iocodes.h>
#include <sys/ctrlsettings.h>
#include <Net/wifi.h>

#define WIFI_DEVICE		  "/dev/net/wlan0"
#define WIFI_CONFIG_FILE  "wifi.cnf"
#define WIFI_POLL_MS	  400
#define WIFI_DHCP_WAIT_MS 30000
#define WIFI_LIST_ROW	  44
#define WIFI_EXPAND_H	  52

/* DHCP progress */
#define WIFI_DHCP_IDLE	  0
#define WIFI_DHCP_RUNNING 1
#define WIFI_DHCP_LEASED  2
#define WIFI_DHCP_FAILED  3

static ControlPage wifiPage;
static int wifiFd = -1;
static WifiScanResult wifiScan;
static WifiStatus wifiStatus;
static bool wifiScanning;
static int wifiDhcp;
static uint32_t wifiAddress;
static uint64_t wifiDhcpStart;
static uint64_t wifiLastPoll;
static int wifiSelected = -1;
static int wifiHoverRow = -1;
static bool wifiAutoJoin;
static char wifiSavedSsid[40];
/* credentials of the join in progress, written to wifi.cnf once it works */
static char wifiJoinSsid[40];
static char wifiJoinPass[64];
static bool wifiJoinPending;

static ChButton* wifiScanButton;
static ChButton* wifiDisconnectButton;
static ChOnOffButton* wifiAutoSwitch;
static ControlField* wifiPassField;
static ChButton* wifiConnectButton;
static ChButton* wifiCancelButton;

/* list geometry, page coordinates, set by ControlWifiPaint */
static int wifiRowY[WIFI_MAX_BSS];

/**
 * @brief ControlWifiConnected -- whether the station link is up
 */
static bool ControlWifiConnected() {
	return !strcmp(wifiStatus.state, "connected") || !strcmp(wifiStatus.state, "run");
}

/**
 * @brief ControlWifiJoining -- whether a join is in progress
 */
static bool ControlWifiJoining() {
	return !strcmp(wifiStatus.state, "joining") || !strcmp(wifiStatus.state, "handshake");
}

/**
 * @brief ControlWifiSsid -- network name of a scan entry
 */
static void ControlWifiSsid(int i, char* out) {
	int n = wifiScan.bss[i].ssid_len > 32 ? 32 : wifiScan.bss[i].ssid_len;
	memcpy(out, wifiScan.bss[i].ssid, n);
	out[n] = 0;
	if (!n)
		strcpy(out, "Hidden network");
}

/**
 * @brief ControlWifiSecurity -- readable name of a security type
 */
static const char* ControlWifiSecurity(uint8_t s) {
	switch (s) {
	case WIFI_SEC_OPEN:
		return "Open";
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
		return "Enterprise";
	default:
		return "";
	}
}

/**
 * @brief ControlWifiSupported -- security types the driver can join
 */
static bool ControlWifiSupported(uint8_t s) {
	return s == WIFI_SEC_OPEN || s == WIFI_SEC_WPA2 || s == WIFI_SEC_WPA2_WPA3;
}

/**
 * @brief ControlWifiIsCurrent -- whether a scan entry is the joined network
 */
static bool ControlWifiIsCurrent(int i) {
	char name[40];
	ControlWifiSsid(i, name);
	return (ControlWifiConnected() || ControlWifiJoining()) && !strcmp(name, wifiStatus.ssid);
}

/**
 * @brief ControlWifiSignal -- signal bars from the received strength
 */
static int ControlWifiSignal(int rssi) {
	if (rssi >= -55)
		return 4;
	if (rssi >= -65)
		return 3;
	if (rssi >= -75)
		return 2;
	return 1;
}

/**
 * @brief ControlWifiLoadSaved -- read the network kept in wifi.cnf
 */
static void ControlWifiLoadSaved() {
	char cnf[256];
	wifiSavedSsid[0] = 0;
	wifiAutoJoin = false;
	if (ControlSettingsReadFile(WIFI_CONFIG_FILE, cnf, sizeof(cnf)) < 0)
		return;
	const char* p = cnf;
	while (p && *p) {
		if (!strncmp(p, "ssid ", 5)) {
			p += 5;
			int i = 0;
			while (*p && *p != '\r' && *p != '\n' && i < (int)sizeof(wifiSavedSsid) - 1)
				wifiSavedSsid[i++] = *p++;
			wifiSavedSsid[i] = 0;
		}
		p = strchr(p, '\n');
		if (p)
			p++;
	}
	wifiAutoJoin = wifiSavedSsid[0] != 0;
	memset(cnf, 0, sizeof(cnf));
}

/**
 * @brief ControlWifiRemember -- keep a network in wifi.cnf for joining at boot
 */
static void ControlWifiRemember(const char* ssid, const char* pass) {
	char cnf[128];
	int len;
	if (pass && pass[0])
		len = snprintf(cnf, sizeof(cnf), "ssid %s\npass %s\n", ssid, pass);
	else
		len = snprintf(cnf, sizeof(cnf), "ssid %s\n", ssid);
	ControlSettingsWriteFile(WIFI_CONFIG_FILE, cnf, (size_t)len);
	memset(cnf, 0, sizeof(cnf));
	snprintf(wifiSavedSsid, sizeof(wifiSavedSsid), "%s", ssid);
	ControlSettingsSetInt(CONTROL_KEY_WIFI_AUTO, 1);
	ControlSettingsSet("wifi.ssid", ssid);
	ControlSaveSettings();
}

/**
 * @brief ControlWifiForget -- stop joining at boot
 */
static void ControlWifiForget() {
	ControlSettingsRemoveFile(WIFI_CONFIG_FILE);
	wifiSavedSsid[0] = 0;
	ControlSettingsSetInt(CONTROL_KEY_WIFI_AUTO, 0);
	ControlSaveSettings();
}

/**
 * @brief ControlWifiStartDhcp -- netmngr in its one shot mode for wlan0,
 * started by Init
 */
static void ControlWifiStartDhcp() {
	if (!ControlStartNetManager("wlan0")) {
		wifiDhcp = WIFI_DHCP_FAILED;
		return;
	}
	wifiDhcp = WIFI_DHCP_RUNNING;
	wifiDhcpStart = ControlNowMs();
}

/**
 * @brief ControlWifiRescan -- ask the driver for a new scan
 */
static void ControlWifiRescan() {
	if (wifiFd < 0 || wifiScanning)
		return;
	_KeFileIoControl(wifiFd, WIFI_SCAN, 0);
	wifiScanning = true;
	wifiLastPoll = 0;
}

/**
 * @brief ControlWifiClearPassword -- wipe the typed password
 */
static void ControlWifiClearPassword() {
	memset(wifiPassField->text, 0, sizeof(wifiPassField->text));
}

/**
 * @brief ControlWifiConnect -- start joining a scan entry
 */
static void ControlWifiConnect(int i) {
	WifiConnectReq req;
	memset(&req, 0, sizeof(req));
	ControlWifiSsid(i, req.ssid);
	if (!wifiScan.bss[i].ssid_len)
		return;
	strncpy(req.pass, wifiPassField->text, sizeof(req.pass) - 1);
	snprintf(wifiJoinSsid, sizeof(wifiJoinSsid), "%s", req.ssid);
	snprintf(wifiJoinPass, sizeof(wifiJoinPass), "%s", req.pass);
	wifiJoinPending = true;
	_KeFileIoControl(wifiFd, WIFI_CONNECT, &req);
	memset(&req, 0, sizeof(req));
	ControlWifiClearPassword();
	wifiSelected = -1;
	wifiDhcp = WIFI_DHCP_IDLE;
	wifiAddress = 0;
	_KeFileIoControl(wifiFd, WIFI_GET_STATUS, &wifiStatus);
	wifiLastPoll = 0;
}

/**
 * @brief ControlWifiStatusText -- one line describing the link
 */
static void ControlWifiStatusText(char* out, int cap) {
	if (ControlWifiConnected()) {
		if (wifiDhcp == WIFI_DHCP_LEASED || wifiAddress) {
			snprintf(out, cap, "Connected to %s, address %u.%u.%u.%u", wifiStatus.ssid, wifiAddress & 0xFF,
					 (wifiAddress >> 8) & 0xFF, (wifiAddress >> 16) & 0xFF, wifiAddress >> 24);
		} else if (wifiDhcp == WIFI_DHCP_FAILED) {
			snprintf(out, cap, "Connected to %s, no address from the network", wifiStatus.ssid);
		} else {
			snprintf(out, cap, "Connected to %s, getting an address", wifiStatus.ssid);
		}
	} else if (ControlWifiJoining()) {
		snprintf(out, cap, "Joining %s", wifiStatus.ssid);
	} else if (!strcmp(wifiStatus.state, "failed")) {
		snprintf(out, cap, "Could not join: %s", wifiStatus.detail[0] ? wifiStatus.detail : "unknown reason");
	} else {
		snprintf(out, cap, "Not connected");
	}
}

/**
 * @brief ControlWifiPaint -- everything on the page except the widgets
 */
static int ControlWifiPaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int right = x + w - 16;
	int y = ControlDrawPageHeader(canv, page);

	if (wifiFd < 0) {
		ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT);
		ControlDrawRowLabel(canv, y, "No Wi-Fi adapter found", "Wi-Fi hardware was not detected on this device");
		ControlPageShowChild(page, (ChWidget*)wifiScanButton, false);
		ControlPageShowChild(page, (ChWidget*)wifiDisconnectButton, false);
		ControlPageShowChild(page, (ChWidget*)wifiAutoSwitch, false);
		ControlPageShowChild(page, (ChWidget*)wifiPassField, false);
		ControlPageShowChild(page, (ChWidget*)wifiConnectButton, false);
		ControlPageShowChild(page, (ChWidget*)wifiCancelButton, false);
		return y + CONTROL_ROW_HEIGHT + CONTROL_PAGE_MARGIN;
	}

	/* status card */
	char status[96];
	ControlWifiStatusText(status, sizeof(status));
	y = ControlDrawSection(canv, "Status", y);
	ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * 2);
	ControlDrawRowLabel(canv, y, "Wi-Fi", status);
	bool linked = ControlWifiConnected() || ControlWifiJoining();
	ControlPageShowChild(page, (ChWidget*)wifiDisconnectButton, linked);
	wifiDisconnectButton->base.x = right - wifiDisconnectButton->base.w;
	wifiDisconnectButton->base.y = y + (CONTROL_ROW_HEIGHT - wifiDisconnectButton->base.h) / 2;

	ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT);
	char detail[80];
	if (wifiAutoJoin && wifiSavedSsid[0])
		snprintf(detail, sizeof(detail), "Joins %s when Xeneva starts", wifiSavedSsid);
	else if (wifiAutoJoin)
		snprintf(detail, sizeof(detail), "The next network joined is remembered");
	else
		snprintf(detail, sizeof(detail), "Off");
	ControlDrawRowLabel(canv, y + CONTROL_ROW_HEIGHT, "Join automatically at startup", detail);
	ControlPageShowChild(page, (ChWidget*)wifiAutoSwitch, true);
	wifiAutoSwitch->wid.x = right - wifiAutoSwitch->wid.w;
	wifiAutoSwitch->wid.y = y + CONTROL_ROW_HEIGHT + (CONTROL_ROW_HEIGHT - wifiAutoSwitch->wid.h) / 2;
	y += CONTROL_ROW_HEIGHT * 2 + 20;

	/* network list */
	int sectionY = y;
	y = ControlDrawSection(canv, "Available networks", y);
	ControlPageShowChild(page, (ChWidget*)wifiScanButton, true);
	ControlButtonSetText(wifiScanButton, wifiScanning ? "Scanning" : "Scan");
	wifiScanButton->styleFlags = wifiScanning ? CH_BUTTON_DISABLED : 0;
	wifiScanButton->base.x = x + w - wifiScanButton->base.w;
	wifiScanButton->base.y = sectionY - 6;

	int count = (int)wifiScan.count;
	if (count > WIFI_MAX_BSS)
		count = WIFI_MAX_BSS;
	int listH = 0;
	for (int i = 0; i < count; i++)
		listH += WIFI_LIST_ROW + (i == wifiSelected ? WIFI_EXPAND_H : 0);
	if (!count)
		listH = CONTROL_ROW_HEIGHT;
	ControlDrawCard(canv, x, y, w, listH);

	bool expanded = false;
	if (!count) {
		ControlDrawRowLabel(canv, y, wifiScanning ? "Searching for networks" : "No networks found", NULL);
	}
	int ry = y;
	for (int i = 0; i < count; i++) {
		char name[40];
		ControlWifiSsid(i, name);
		wifiRowY[i] = ry;
		int rowH = WIFI_LIST_ROW + (i == wifiSelected ? WIFI_EXPAND_H : 0);
		if (i == wifiHoverRow && i != wifiSelected)
			ControlFillRect(canv, x + 1, ry + (i ? 0 : 1), w - 2, WIFI_LIST_ROW - (i ? 0 : 1), CONTROL_COLOR_HOVER);
		if (i)
			ControlDrawDivider(canv, ry);
		bool current = ControlWifiIsCurrent(i);
		bool supported = ControlWifiSupported(wifiScan.bss[i].security);
		ControlDrawSignal(canv, x + 16, ry + 29, ControlWifiSignal(wifiScan.bss[i].rssi),
						  supported ? CONTROL_COLOR_ACCENT : CONTROL_COLOR_TEXT_DIM);
		ControlDrawText(canv, name, x + 46, ry + 27, CONTROL_FONT_BODY,
						supported ? CONTROL_COLOR_TEXT : CONTROL_COLOR_TEXT_DIM);
		if (current) {
			ControlDrawTextRight(canv, ControlWifiConnected() ? "Connected" : "Joining", right, ry + 27,
								 CONTROL_FONT_SMALL, CONTROL_COLOR_SUCCESS);
		} else {
			const char* sec = ControlWifiSecurity(wifiScan.bss[i].security);
			ControlDrawTextRight(canv, supported ? sec : "Not supported", right, ry + 27, CONTROL_FONT_SMALL,
								 CONTROL_COLOR_TEXT_DIM);
		}
		if (i == wifiSelected) {
			expanded = true;
			int ey = ry + WIFI_LIST_ROW + 4;
			int fieldW = w - 32 - 2 * 96 - 16;
			if (fieldW < 120)
				fieldW = 120;
			wifiPassField->base.x = x + 16;
			wifiPassField->base.y = ey;
			wifiPassField->base.w = fieldW;
			wifiConnectButton->base.x = x + 16 + fieldW + 8;
			wifiConnectButton->base.y = ey;
			wifiCancelButton->base.x = wifiConnectButton->base.x + wifiConnectButton->base.w + 8;
			wifiCancelButton->base.y = ey;
		}
		ry += rowH;
	}
	ControlPageShowChild(page, (ChWidget*)wifiPassField, expanded);
	ControlPageShowChild(page, (ChWidget*)wifiConnectButton, expanded);
	ControlPageShowChild(page, (ChWidget*)wifiCancelButton, expanded);
	y += listH + 16;

	const char* saveStatus = ControlSaveStatus();
	if (saveStatus[0]) {
		ControlDrawText(canv, saveStatus, x + 4, y + 14, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlWifiRowAt -- scan entry under a page point, -1 for none
 */
static int ControlWifiRowAt(int px, int py) {
	int x = ControlCardX();
	int w = ControlCardW(&wifiPage);
	if (px < x || px >= x + w)
		return -1;
	int count = (int)wifiScan.count;
	if (count > WIFI_MAX_BSS)
		count = WIFI_MAX_BSS;
	for (int i = 0; i < count; i++) {
		if (py >= wifiRowY[i] && py < wifiRowY[i] + WIFI_LIST_ROW)
			return i;
	}
	return -1;
}

/**
 * @brief ControlWifiClick -- a network row clicked
 */
static bool ControlWifiClick(ControlPage* page, int px, int py) {
	if (wifiFd < 0)
		return false;
	int i = ControlWifiRowAt(px, py);
	if (i < 0 || ControlWifiIsCurrent(i))
		return false;
	uint8_t s = wifiScan.bss[i].security;
	if (!ControlWifiSupported(s))
		return false;
	if (s == WIFI_SEC_OPEN) {
		ControlFieldSetText(wifiPassField, "");
		ControlWifiConnect(i);
		return true;
	}
	ControlWifiClearPassword();
	wifiSelected = (wifiSelected == i) ? -1 : i;
	/* the password box opens ready for typing */
	ControlPageShowChild(page, (ChWidget*)wifiPassField, wifiSelected >= 0);
	ControlViewFocusField(wifiSelected >= 0 ? (ChWidget*)wifiPassField : NULL);
	return true;
}

/**
 * @brief ControlWifiHover -- highlight the row under the pointer
 */
static bool ControlWifiHover(ControlPage* page, int px, int py) {
	(void)page;
	int i = (px < 0) ? -1 : ControlWifiRowAt(px, py);
	if (i == wifiHoverRow)
		return false;
	wifiHoverRow = i;
	return true;
}

/**
 * @brief ControlWifiScanAction -- Scan button
 */
static void ControlWifiScanAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	ControlWifiRescan();
	ControlPageRender(&wifiPage);
}

/**
 * @brief ControlWifiDisconnectAction -- Disconnect button
 */
static void ControlWifiDisconnectAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	_KeFileIoControl(wifiFd, WIFI_DISCONNECT, 0);
	wifiDhcp = WIFI_DHCP_IDLE;
	wifiAddress = 0;
	wifiJoinPending = false;
	wifiLastPoll = 0;
	_KeFileIoControl(wifiFd, WIFI_GET_STATUS, &wifiStatus);
	ControlPageRender(&wifiPage);
}

/**
 * @brief ControlWifiConnectSelected -- Connect button or Enter in the field
 */
static void ControlWifiConnectSelected() {
	if (wifiSelected < 0 || !wifiPassField->text[0])
		return;
	ControlWifiConnect(wifiSelected);
	control.focusedField = NULL;
	wifiPassField->focused = false;
	ControlPageRender(&wifiPage);
}

/**
 * @brief ControlWifiConnectAction -- Connect button
 */
static void ControlWifiConnectAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	ControlWifiConnectSelected();
}

/**
 * @brief ControlWifiFieldEnter -- Enter pressed in the password field
 */
static void ControlWifiFieldEnter(ControlField* field) {
	(void)field;
	ControlWifiConnectSelected();
	ControlViewPresent();
}

/**
 * @brief ControlWifiCancelAction -- Cancel button
 */
static void ControlWifiCancelAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	ControlWifiClearPassword();
	wifiSelected = -1;
	control.focusedField = NULL;
	wifiPassField->focused = false;
	ControlPageRender(&wifiPage);
}

/**
 * @brief ControlWifiAutoAction -- Join automatically switch
 */
static void ControlWifiAutoAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	wifiAutoJoin = ChOnOffGetValue(wifiAutoSwitch) != 0;
	if (!wifiAutoJoin) {
		ControlWifiForget();
	} else if (ControlWifiConnected() && wifiStatus.ssid[0]) {
		/* the password is known when the network was joined from this page */
		if (!strcmp(wifiJoinSsid, wifiStatus.ssid))
			ControlWifiRemember(wifiStatus.ssid, wifiJoinPass);
		else if (strcmp(wifiSavedSsid, wifiStatus.ssid) != 0)
			ControlWifiRemember(wifiStatus.ssid, NULL);
	} else {
		ControlSettingsSetInt(CONTROL_KEY_WIFI_AUTO, 1);
		ControlSaveSettings();
	}
	ControlPageRender(&wifiPage);
}

/**
 * @brief ControlWifiTick -- poll the driver and follow the join and DHCP
 */
static void ControlWifiTick(ControlPage* page, uint64_t now) {
	if (wifiFd < 0 || now - wifiLastPoll < WIFI_POLL_MS)
		return;
	wifiLastPoll = now;
	bool changed = false;

	WifiStatus ns;
	memset(&ns, 0, sizeof(ns));
	if (!_KeFileIoControl(wifiFd, WIFI_GET_STATUS, &ns) && memcmp(&ns, &wifiStatus, sizeof(ns))) {
		wifiStatus = ns;
		changed = true;
	}
	if (wifiScanning) {
		WifiScanResult r;
		memset(&r, 0, sizeof(r));
		if (!_KeFileIoControl(wifiFd, WIFI_GET_SCAN, &r) && !r.scanning) {
			wifiScan = r;
			wifiScanning = false;
			if (wifiSelected >= (int)wifiScan.count)
				wifiSelected = -1;
			wifiHoverRow = -1;
			changed = true;
		}
	}
	if (ControlWifiConnected()) {
		if (!wifiAddress)
			_KeFileIoControl(wifiFd, NET_GET_IPV4_ADDRESS, &wifiAddress);
		if (!wifiAddress && !strcmp(wifiStatus.state, "run")) {
			/* QEMU simulation: its access point serves 192.168.50.0/24 */
			uint32_t addr = 2u << 24 | 50u << 16 | 168u << 8 | 192u;
			uint32_t mask = 0u << 24 | 255u << 16 | 255u << 8 | 255u;
			_KeFileIoControl(wifiFd, NET_SET_IPV4_ADDRESS, &addr);
			_KeFileIoControl(wifiFd, NET_SET_SUBNET_MASK, &mask);
			wifiAddress = addr;
		}
		if (wifiAddress && wifiDhcp != WIFI_DHCP_LEASED) {
			wifiDhcp = WIFI_DHCP_LEASED;
			changed = true;
		} else if (!wifiAddress && wifiDhcp == WIFI_DHCP_IDLE && !strcmp(wifiStatus.state, "connected")) {
			ControlWifiStartDhcp();
			changed = true;
		} else if (wifiDhcp == WIFI_DHCP_RUNNING && now - wifiDhcpStart > WIFI_DHCP_WAIT_MS) {
			wifiDhcp = WIFI_DHCP_FAILED;
			changed = true;
		}
		if (wifiJoinPending && wifiDhcp == WIFI_DHCP_LEASED && !strcmp(wifiStatus.ssid, wifiJoinSsid)) {
			wifiJoinPending = false;
			if (wifiAutoJoin)
				ControlWifiRemember(wifiJoinSsid, wifiJoinPass);
			changed = true;
		}
	} else if (wifiDhcp || wifiAddress) {
		wifiDhcp = WIFI_DHCP_IDLE;
		wifiAddress = 0;
		changed = true;
	}
	if (!strcmp(wifiStatus.state, "failed"))
		wifiJoinPending = false;
	if (changed)
		ControlPageRefresh(page);
}

/**
 * @brief ControlWifiBuild -- create the page widgets
 */
static void ControlWifiBuild(ControlPage* page) {
	wifiScanButton = ControlCreateButton("Scan", 0, 0, 84, 28, false);
	wifiScanButton->base.ChActionHandler = ControlWifiScanAction;
	ControlPageAdd(page, (ChWidget*)wifiScanButton);

	wifiDisconnectButton = ControlCreateButton("Disconnect", 0, 0, 100, 30, false);
	wifiDisconnectButton->base.ChActionHandler = ControlWifiDisconnectAction;
	ControlPageAdd(page, (ChWidget*)wifiDisconnectButton);

	wifiAutoSwitch = ControlCreateSwitch(0, 0, false);
	wifiAutoSwitch->wid.ChActionHandler = ControlWifiAutoAction;
	ControlPageAdd(page, (ChWidget*)wifiAutoSwitch);

	wifiPassField = ControlCreateField(0, 0, 200, "Password", true);
	wifiPassField->OnEnter = ControlWifiFieldEnter;
	ControlPageAdd(page, (ChWidget*)wifiPassField);

	wifiConnectButton = ControlCreateButton("Connect", 0, 0, 96, 32, true);
	wifiConnectButton->base.ChActionHandler = ControlWifiConnectAction;
	ControlPageAdd(page, (ChWidget*)wifiConnectButton);

	wifiCancelButton = ControlCreateButton("Cancel", 0, 0, 96, 32, false);
	wifiCancelButton->base.ChActionHandler = ControlWifiCancelAction;
	ControlPageAdd(page, (ChWidget*)wifiCancelButton);
}

/**
 * @brief ControlWifiEnter -- open the adapter and start a scan
 */
static void ControlWifiEnter(ControlPage* page) {
	(void)page;
	if (wifiFd < 0)
		wifiFd = _KeOpenFile((char*)WIFI_DEVICE, FILE_OPEN_READ_ONLY);
	ControlWifiLoadSaved();
	ControlSwitchSet(wifiAutoSwitch, wifiAutoJoin);
	if (wifiFd < 0)
		return;
	_KeFileIoControl(wifiFd, WIFI_GET_STATUS, &wifiStatus);
	_KeFileIoControl(wifiFd, WIFI_GET_SCAN, &wifiScan);
	wifiSelected = -1;
	wifiHoverRow = -1;
	wifiScanning = false;
	ControlWifiRescan();
}

/**
 * @brief ControlWifiLeave -- drop a typed password when the page closes
 */
static void ControlWifiLeave(ControlPage* page) {
	(void)page;
	ControlWifiClearPassword();
	wifiSelected = -1;
}

/**
 * @brief ControlWifiPage -- the Wi-Fi page
 */
ControlPage* ControlWifiPage() {
	ControlPageInit(&wifiPage);
	wifiPage.title = "Wi-Fi";
	wifiPage.subtitle = "Wireless networks around this device";
	wifiPage.flags = CONTROL_PAGE_TICKS;
	wifiPage.Build = ControlWifiBuild;
	wifiPage.Paint = ControlWifiPaint;
	wifiPage.Enter = ControlWifiEnter;
	wifiPage.Leave = ControlWifiLeave;
	wifiPage.Tick = ControlWifiTick;
	wifiPage.Click = ControlWifiClick;
	wifiPage.Hover = ControlWifiHover;
	return &wifiPage;
}
