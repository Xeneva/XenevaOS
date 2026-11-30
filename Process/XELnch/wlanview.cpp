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

/*
 * wlanview.cpp -- the wi-fi view of the launcher.
 *
 * Opened from the "wi-fi" masthead link. Talks to /dev/net/wlan0 with
 * the Net/wifi.h ioctls, which never block: WIFI_SCAN and WIFI_CONNECT
 * queue work for the driver thread, WIFI_GET_SCAN / WIFI_GET_STATUS read
 * what it published. Once connected the view starts "netmngr wlan0"
 * (DHCP) and shows the address it got.
 *
 * Layout inside the view rect: a status bar, then one row per network
 * (signal, name, security); the selected secured network opens a
 * password box with connect / cancel under its row.
 */

#include "launcher.h"
#include <stdio.h>
#include <string.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/iocodes.h>
#include <Net/wifi.h>

#define WLAN_DEV "/dev/net/wlan0"
#define POLL_MS 250
#define DHCP_WAIT_MS 30000

static int wfd = -1;
static WifiScanResult scan;
static WifiStatus st;
static int sel = -1;		  /* network whose password box is open */
static char pass[64];
static int passLen;
static bool scanning;
static int dhcp;			  /* 0 not started, 1 running, 2 leased, 3 failed */
static uint32_t ipaddr;
static uint64_t dhcpStart, lastPoll;
static char label[48];

static bool _connected() {
	return !strcmp(st.state, "connected") || !strcmp(st.state, "run");
}

static bool _joining() {
	return !strcmp(st.state, "joining") || !strcmp(st.state, "handshake");
}

bool XlWifiAvailable() {
	if (wfd < 0)
		wfd = _KeOpenFile((char*)WLAN_DEV, FILE_OPEN_READ_ONLY);
	return wfd >= 0;
}

static void _ssid(int i, char* out) {
	int n = scan.bss[i].ssid_len > 32 ? 32 : scan.bss[i].ssid_len;
	memcpy(out, scan.bss[i].ssid, n);
	out[n] = 0;
	if (!n)
		strcpy(out, "(hidden network)");
}

static const char* _sec(uint8_t s) {
	switch (s) {
	case WIFI_SEC_OPEN:
		return "open";
	case WIFI_SEC_WEP:
		return "wep";
	case WIFI_SEC_WPA:
		return "wpa";
	case WIFI_SEC_WPA2:
		return "wpa2";
	case WIFI_SEC_WPA2_WPA3:
		return "wpa2/wpa3";
	case WIFI_SEC_WPA3:
		return "wpa3";
	case WIFI_SEC_WPA2_EAP:
		return "enterprise";
	default:
		return "";
	}
}

/* what the driver can join: open, WPA2-PSK, WPA2/WPA3 transition */
static bool _supported(uint8_t s) {
	return s == WIFI_SEC_OPEN || s == WIFI_SEC_WPA2 || s == WIFI_SEC_WPA2_WPA3;
}

static bool _is_current(int i) {
	char name[40];
	_ssid(i, name);
	return (_connected() || _joining()) && !strcmp(name, st.ssid);
}

const char* XlWifiLinkLabel() {
	if (_connected() && st.ssid[0]) {
		char fit[32];
		XlTextFit(XL_GS_BODY, st.ssid, 140, fit, sizeof(fit));
		snprintf(label, sizeof(label), "wi-fi: %s", fit);
		return label;
	}
	return "wi-fi";
}

/* ------------------------------------------------------------ geometry */

static int _bar_h() {
	return xlnch.m.compact ? 30 : 36;
}

static int _row_h() {
	return xlnch.m.listRowH;
}

static int _box_h() {
	return _row_h() + 8;
}

int XlWifiContentH() {
	int n = (int)scan.count;
	int h = _bar_h() + 4 + (n ? n : 1) * _row_h();
	if (sel >= 0)
		h += _box_h();
	return h;
}

/* y of row i in canvas coords (scrolled) */
static int _row_y(int i) {
	const XlRect* v = &xlnch.m.view;
	int y = v->y + _bar_h() + 4 + i * _row_h() - xlnch.scrollWifi;
	if (sel >= 0 && i > sel)
		y += _box_h();
	return y;
}

/* the actions on the status bar, right aligned: rescan [disconnect] */
static void _actions(XlRect* rescan, XlRect* disc) {
	const XlRect* v = &xlnch.m.view;
	int y = v->y - xlnch.scrollWifi;
	int x = v->x + v->w;
	int h = _bar_h();
	memset(disc, 0, sizeof(*disc));
	if (_connected()) {
		int w = XlTextWidth(XL_GS_BODY, "disconnect") + 4;
		x -= w;
		*disc = { x, y, w, h };
		x -= 22;
	}
	int w = XlTextWidth(XL_GS_BODY, "rescan") + 4;
	x -= w;
	*rescan = { x, y, w, h };
}

/* the password box under the selected row: field, connect, cancel */
static void _box(XlRect* field, XlRect* conn, XlRect* cancel) {
	const XlRect* v = &xlnch.m.view;
	int y = _row_y(sel) + _row_h() + 4;
	int h = _row_h() - 8;
	int cw = XlTextWidth(XL_GS_BODY, "connect") + 24;
	int xw = XlTextWidth(XL_GS_BODY, "cancel") + 12;
	int fx = v->x + 50;
	int fw = v->w - 50 - cw - xw - 24;
	if (fw < 120)
		fw = 120;
	*field = { fx, y, fw, h };
	*conn = { fx + fw + 12, y, cw, h };
	*cancel = { conn->x + cw + 12, y, xw, h };
}

/* ------------------------------------------------------------ painting */

static bool _hov(int kind, int index) {
	return xlnch.hover.kind == kind && xlnch.hover.index == index;
}

static void _bars(ChCanvas* c, int x, int cy, int rssi, uint32_t col, const XlRect* clip) {
	int lvl = rssi > -55 ? 4 : rssi > -67 ? 3 : rssi > -75 ? 2 : 1;
	for (int b = 0; b < 4; b++) {
		int h = 5 + b * 4;
		XlFill(c, x + b * 6, cy + 9 - h, 4, h, b < lvl ? col : XL_EDGE, clip);
	}
}

static void _status_text(char* out, int size) {
	char ip[24] = "";
	if (ipaddr)
		snprintf(ip, sizeof(ip), "%u.%u.%u.%u", ipaddr & 0xFF, (ipaddr >> 8) & 0xFF, (ipaddr >> 16) & 0xFF,
				 ipaddr >> 24);
	if (wfd < 0)
		snprintf(out, size, "wi-fi is not available");
	else if (_connected())
		snprintf(out, size, "connected to %s%s%s", st.ssid,
				 ipaddr ? "  -  " : (dhcp == 3 ? "  -  no address" : "  -  getting an address"), ip);
	else if (_joining())
		snprintf(out, size, "joining %s ...  %s", st.ssid, st.detail);
	else if (!strcmp(st.state, "failed"))
		snprintf(out, size, "could not join %s: %s", st.ssid, st.detail);
	else if (st.detail[0])
		snprintf(out, size, "not connected (%s)", st.detail);
	else
		snprintf(out, size, "not connected");
}

void XlWifiPaint(ChCanvas* c) {
	const XlRect* v = &xlnch.m.view;
	XlFill(c, v->x, v->y, v->w, v->h, XL_BG, NULL);

	/* status bar */
	XlRect rescan, disc;
	_actions(&rescan, &disc);
	int by = v->y - xlnch.scrollWifi;
	int base = by + _bar_h() / 2 + 6;
	char text[128], fit[128];
	_status_text(text, sizeof(text));
	uint32_t scol = _connected() ? XL_INK : (!strcmp(st.state, "failed") ? XL_RED_DEEP : XL_INK_SOFT);
	XlTextFit(XL_GS_MID, text, rescan.x - v->x - 16, fit, sizeof(fit));
	XlText(c, XL_GS_MID, fit, v->x, base, scol, 255, v);
	const char* rs = scanning ? "scanning" : "rescan";
	bool hr = !scanning && _hov(XL_HIT_WIFI_ACTION, XL_WIFI_ACT_RESCAN);
	int w = XlText(c, XL_GS_BODY, rs, rescan.x, base, scanning ? XL_INK_SOFT : (hr ? XL_RED_DEEP : XL_RED), 255, v);
	if (hr)
		XlFill(c, rescan.x, base + 3, w, 1, XL_RED_DEEP, v);
	if (disc.w) {
		bool hd = _hov(XL_HIT_WIFI_ACTION, XL_WIFI_ACT_DISCONNECT);
		w = XlText(c, XL_GS_BODY, "disconnect", disc.x, base, hd ? XL_RED_DEEP : XL_RED, 255, v);
		if (hd)
			XlFill(c, disc.x, base + 3, w, 1, XL_RED_DEEP, v);
		XlLozenge(c, disc.x - 11, base - 5, 2, XL_INK_SOFT, v);
	}
	XlFill(c, v->x, by + _bar_h(), v->w, 1, XL_EDGE, v);

	/* networks */
	if (!scan.count) {
		XlText(c, XL_GS_MID, scanning ? "looking for networks ..." : "no networks found", v->x + 6,
			   _row_y(0) + _row_h() / 2 + 6, XL_INK_SOFT, 255, v);
		return;
	}
	for (int i = 0; i < (int)scan.count && i < WIFI_MAX_BSS; i++) {
		int y = _row_y(i);
		int h = _row_h();
		if (y + h < v->y || y >= v->y + v->h)
			continue;
		bool hov = _hov(XL_HIT_WIFI_ROW, i);
		bool cur = _is_current(i);
		XlFill(c, v->x, y, v->w, h, (hov || i == sel) ? XL_HOVER : XL_BG, v);
		_bars(c, v->x + 8, y + h / 2, scan.bss[i].rssi, cur ? XL_RED : XL_INK, v);
		char name[40], nfit[48];
		_ssid(i, name);
		const char* right = cur ? (_connected() ? "connected" : "joining") : _sec(scan.bss[i].security);
		int rw = XlTextWidth(XL_GS_BODY, right);
		XlTextFit(XL_GS_MID, name, v->w - 50 - rw - 24, nfit, sizeof(nfit));
		XlText(c, XL_GS_MID, nfit, v->x + 44, y + h / 2 + 6, XL_INK, 255, v);
		uint32_t rc = cur ? XL_RED : (_supported(scan.bss[i].security) ? XL_INK_SOFT : XL_EDGE);
		XlText(c, XL_GS_BODY, right, v->x + v->w - 8 - rw, y + h / 2 + 5, rc, 255, v);
		XlFill(c, v->x + 44, y + h - 1, v->w - 44, 1, 0xFFF0E8DC, v);

		if (i != sel)
			continue;
		/* the password box */
		XlRect field, conn, cancel;
		_box(&field, &conn, &cancel);
		XlFill(c, v->x, y + h, v->w, _box_h(), XL_HOVER, v);
		XlFill(c, field.x, field.y, field.w, field.h, XL_PAPER, v);
		XlFrame(c, field.x, field.y, field.w, field.h, 1, XL_INK_SOFT, v);
		int fb = field.y + field.h / 2 + 5;
		if (passLen) {
			char stars[64];
			int n = passLen < 63 ? passLen : 63;
			memset(stars, '*', n);
			stars[n] = 0;
			char sfit[64];
			XlTextFit(XL_GS_BODY, stars, field.w - 20, sfit, sizeof(sfit));
			int tw = XlText(c, XL_GS_BODY, sfit, field.x + 8, fb, XL_INK, 255, v);
			XlFill(c, field.x + 10 + tw, field.y + 5, 1, field.h - 10, XL_RED, v);
		} else {
			XlText(c, XL_GS_BODY, "password", field.x + 8, fb, XL_INK_SOFT, 255, v);
			XlFill(c, field.x + 6, field.y + 5, 1, field.h - 10, XL_RED, v);
		}
		bool hc = _hov(XL_HIT_WIFI_ACTION, XL_WIFI_ACT_CONNECT);
		XlFill(c, conn.x, conn.y, conn.w, conn.h, hc ? XL_RED_DEEP : XL_RED, v);
		XlText(c, XL_GS_BODY, "connect", conn.x + 12, fb, XL_WHITE, 255, v);
		bool hx = _hov(XL_HIT_WIFI_ACTION, XL_WIFI_ACT_CANCEL);
		w = XlText(c, XL_GS_BODY, "cancel", cancel.x + 6, fb, hx ? XL_INK : XL_INK_SOFT, 255, v);
		if (hx)
			XlFill(c, cancel.x + 6, fb + 3, w, 1, XL_INK, v);
	}
}

/* ------------------------------------------------------------ input */

static bool _in(const XlRect* r, int x, int y) {
	return r->w && x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}

XlHit XlWifiHit(int lx, int ly) {
	XlHit h = { XL_HIT_NONE, 0 };
	const XlRect* v = &xlnch.m.view;
	if (wfd < 0 || lx < v->x || ly < v->y || lx >= v->x + v->w || ly >= v->y + v->h)
		return h;
	XlRect rescan, disc;
	_actions(&rescan, &disc);
	if (_in(&rescan, lx, ly) && !scanning) {
		h.kind = XL_HIT_WIFI_ACTION;
		h.index = XL_WIFI_ACT_RESCAN;
		return h;
	}
	if (_in(&disc, lx, ly)) {
		h.kind = XL_HIT_WIFI_ACTION;
		h.index = XL_WIFI_ACT_DISCONNECT;
		return h;
	}
	if (sel >= 0) {
		XlRect field, conn, cancel;
		_box(&field, &conn, &cancel);
		if (_in(&conn, lx, ly)) {
			h.kind = XL_HIT_WIFI_ACTION;
			h.index = XL_WIFI_ACT_CONNECT;
			return h;
		}
		if (_in(&cancel, lx, ly)) {
			h.kind = XL_HIT_WIFI_ACTION;
			h.index = XL_WIFI_ACT_CANCEL;
			return h;
		}
		if (_in(&field, lx, ly)) {
			h.kind = XL_HIT_WIFI_FIELD;
			return h;
		}
	}
	for (int i = 0; i < (int)scan.count && i < WIFI_MAX_BSS; i++) {
		int y = _row_y(i);
		if (ly >= y && ly < y + _row_h()) {
			h.kind = XL_HIT_WIFI_ROW;
			h.index = (uint8_t)i;
			return h;
		}
	}
	return h;
}

static void _wipe_pass() {
	memset(pass, 0, sizeof(pass));
	passLen = 0;
}

static void _connect(int i) {
	WifiConnectReq req;
	memset(&req, 0, sizeof(req));
	_ssid(i, req.ssid);
	if (!scan.bss[i].ssid_len)
		return;
	memcpy(req.pass, pass, sizeof(req.pass) - 1);
	_KeFileIoControl(wfd, WIFI_CONNECT, &req);
	memset(&req, 0, sizeof(req));
	_wipe_pass();
	sel = -1;
	dhcp = 0;
	ipaddr = 0;
	/* the driver publishes "joining" at once: show it */
	_KeFileIoControl(wfd, WIFI_GET_STATUS, &st);
	lastPoll = 0;
}

static void _rescan() {
	if (wfd < 0 || scanning)
		return;
	_KeFileIoControl(wfd, WIFI_SCAN, 0);
	scanning = true;
	lastPoll = 0;
}

void XlWifiClick(XlHit h) {
	if (wfd < 0)
		return;
	switch (h.kind) {
	case XL_HIT_WIFI_ROW: {
		int i = h.index;
		if (i >= (int)scan.count || _is_current(i))
			break;
		uint8_t s = scan.bss[i].security;
		if (!_supported(s))
			break;
		if (s == WIFI_SEC_OPEN) {
			_connect(i);
			break;
		}
		_wipe_pass();
		sel = sel == i ? -1 : i;
		break;
	}
	case XL_HIT_WIFI_ACTION:
		if (h.index == XL_WIFI_ACT_RESCAN)
			_rescan();
		else if (h.index == XL_WIFI_ACT_DISCONNECT) {
			_KeFileIoControl(wfd, WIFI_DISCONNECT, 0);
			dhcp = 0;
			ipaddr = 0;
			lastPoll = 0;
		} else if (h.index == XL_WIFI_ACT_CONNECT && sel >= 0) {
			if (passLen)
				_connect(sel);
		} else if (h.index == XL_WIFI_ACT_CANCEL) {
			_wipe_pass();
			sel = -1;
		}
		break;
	default:
		return;
	}
	XlPaintMast();
	XlPaintView();
}

bool XlWifiKey(char c, int code) {
	if (code == 0x01) { /* esc: close the password box, else let it close the panel */
		if (sel < 0)
			return false;
		_wipe_pass();
		sel = -1;
		XlPaintView();
		return true;
	}
	if (sel < 0)
		return true; /* typing does not start a search here */
	if (c == 0x08) {
		if (passLen)
			pass[--passLen] = 0;
	} else if (c == '\n') {
		if (passLen)
			_connect(sel);
		XlPaintMast();
	} else if (c >= 32 && c < 127) {
		if (passLen < 63) {
			pass[passLen++] = c;
			pass[passLen] = 0;
		}
	} else {
		return true;
	}
	XlPaintView();
	return true;
}

/* ------------------------------------------------------------ polling */

void XlWifiEnter() {
	if (!XlWifiAvailable())
		return;
	_KeFileIoControl(wfd, WIFI_GET_STATUS, &st);
	_KeFileIoControl(wfd, WIFI_GET_SCAN, &scan);
	sel = -1;
	_wipe_pass();
	xlnch.scrollWifi = 0;
	scanning = false;
	_rescan();
}

/* DHCP for wlan0: netmngr's one shot mode, not waited for */
static void _start_dhcp() {
	char arg[] = "wlan0";
	char* argv[1] = { arg };
	int id = _KeCreateProcess(0, (char*)"netmngr");
	if (id == -1) {
		dhcp = 3;
		return;
	}
	_KeProcessLoadExec(id, (char*)"/netmngr.exe", 1, argv);
	dhcp = 1;
	dhcpStart = XlNowMs();
}

bool XlWifiBusy() {
	if (wfd < 0)
		return false;
	return scanning || _joining() || dhcp == 1 || (XlVisible() && xlnch.view == XL_VIEW_WIFI);
}

void XlWifiStep() {
	if (wfd < 0)
		return;
	uint64_t now = XlNowMs();
	if (now - lastPoll < POLL_MS)
		return;
	lastPoll = now;
	bool changed = false;

	WifiStatus ns;
	memset(&ns, 0, sizeof(ns));
	if (!_KeFileIoControl(wfd, WIFI_GET_STATUS, &ns) && memcmp(&ns, &st, sizeof(ns))) {
		st = ns;
		changed = true;
	}
	if (scanning) {
		WifiScanResult r;
		if (!_KeFileIoControl(wfd, WIFI_GET_SCAN, &r) && !r.scanning) {
			scan = r;
			scanning = false;
			if (sel >= (int)scan.count)
				sel = -1;
			changed = true;
		}
	}
	if (_connected()) {
		if (!ipaddr)
			_KeFileIoControl(wfd, NET_GET_IPV4_ADDRESS, &ipaddr);
		if (ipaddr && dhcp != 2) {
			dhcp = 2;
			changed = true;
		} else if (!ipaddr && dhcp == 0 && !strcmp(st.state, "connected")) {
			_start_dhcp();
			changed = true;
		} else if (dhcp == 1 && now - dhcpStart > DHCP_WAIT_MS) {
			dhcp = 3;
			changed = true;
		}
	} else if (dhcp || ipaddr) {
		dhcp = 0;
		ipaddr = 0;
		changed = true;
	}
	if (changed && XlVisible()) {
		XlPaintMast();
		if (xlnch.view == XL_VIEW_WIFI)
			XlPaintView();
	}
}
