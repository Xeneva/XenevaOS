/**
 * AIPool -- "scan to chat": a QR code for this device's chat page.
 *
 * llmchat --serve runs the model and the web page (Process/llmchat/serve.c);
 * this window shows a phone where to find it: the device's address as a QR
 * code (http://IP:PORT/), the Wi-Fi link, and what the model server says
 * about itself (/api/status, polled over loopback without ever blocking, so a
 * reply in progress never freezes the window).
 *
 * /aipool.cnf (written by the build: --serve on build_rpi5.sh/build_rpi3.sh):
 *   name rpi5
 *   port 8080
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */
#include <stdint.h>
#include <_xeneva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/iocodes.h>
#include <Net/wifi.h>
#include <chitralekha.h>
#include <font.h>
#include <draw.h>
#include <keycode.h>
#include <sys/mman.h>
#include <widgets/base.h>
#include <widgets/window.h>
extern "C" {
#include "../../Libs/XEQr/xeqr.h"
}

#define WIN_W 360
#define WIN_H 560
#define QR_BOX 280
#define POLL_MS 1000
#define STATUS_TIMEOUT_MS 4000

#define COL_BG    0xFF1B1E22u
#define COL_FG    0xFFE9E6DFu
#define COL_MUTED 0xFF9A958Bu
#define COL_OK    0xFF7FC98Fu
#define COL_WARN  0xFFE0B860u

extern void ChWindowPaintTitlebar(ChWindow* win);
extern void ChWindowPaintMainActivity(ChWindow* win);

static ChitralekhaApp* app;
static ChWindow* mainWin;
static ChFont* font;

static char g_name[32] = "xeneva";
static int g_port = 8080;
/* "role worker": this device holds layers for the chat page device;
 * the window shows its address to add there (Add device) */
static bool g_worker;

/* what is on screen; repainted only when one of these changes */
typedef struct {
	char ip[24];
	char wifi[80];
	uint32_t wifi_col;
	char model[64];
	char speed[64];
	char phones[48];
	char dev[4][56];   /* "1a2b3c4d  Android Chrome  3 msgs" */
} View;
static View g_view, g_shown;
static int g_painted;

static uint8_t g_qr[XEQR_MAX_SIZE * XEQR_MAX_SIZE];
static int g_qr_size;
static char g_url[64];

static void read_config(void) {
	int fd = _KeOpenFile((char*)"/aipool.cnf", FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return;
	char buf[256];
	memset(buf, 0, sizeof(buf));
	_KeReadFile(fd, buf, sizeof(buf) - 1);
	_KeCloseFile(fd);
	for (char* line = buf; line && *line;) {
		char* next = strchr(line, '\n');
		if (next)
			*next++ = 0;
		char* cr = strchr(line, '\r');
		if (cr)
			*cr = 0;
		if (!strncmp(line, "name ", 5) && line[5]) {
			strncpy(g_name, line + 5, sizeof(g_name) - 1);
			g_name[sizeof(g_name) - 1] = 0;
		} else if (!strcmp(line, "role worker")) {
			g_worker = true;
		} else if (!strncmp(line, "port ", 5)) {
			int p = atoi(line + 5);
			if (p > 0 && p < 65536)
				g_port = p;
		}
		line = next;
	}
}

/* ---- this device's address and Wi-Fi link ---- */

static void poll_network(void) {
	static const char* const ifs[] = {"/dev/net/wlan0", "/dev/net/eth0", "/dev/net/virtio-net"};
	g_view.ip[0] = 0;
	for (unsigned i = 0; i < sizeof(ifs) / sizeof(ifs[0]) && !g_view.ip[0]; i++) {
		int fd = _KeOpenFile((char*)ifs[i], FILE_OPEN_READ_ONLY);
		if (fd < 0)
			continue;
		uint32_t a = 0;
		if (_KeFileIoControl(fd, NET_GET_IPV4_ADDRESS, &a) == 0 && a)
			snprintf(g_view.ip, sizeof(g_view.ip), "%u.%u.%u.%u", a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF,
					 a >> 24);
		_KeCloseFile(fd);
	}
	int fd = _KeOpenFile((char*)"/dev/net/wlan0", FILE_OPEN_READ_ONLY);
	if (fd < 0) {
		snprintf(g_view.wifi, sizeof(g_view.wifi), "Wi-Fi: no adapter yet");
		g_view.wifi_col = COL_WARN;
		return;
	}
	WifiStatus st;
	memset(&st, 0, sizeof(st));
	int r = _KeFileIoControl(fd, WIFI_GET_STATUS, &st);
	_KeCloseFile(fd);
	if (r != 0) {
		snprintf(g_view.wifi, sizeof(g_view.wifi), "Wi-Fi: status unavailable");
		g_view.wifi_col = COL_WARN;
	} else if (!strcmp(st.state, "connected") || !strcmp(st.state, "run")) {
		snprintf(g_view.wifi, sizeof(g_view.wifi), "Wi-Fi: %s  %d dBm", st.ssid, (int)st.rssi);
		g_view.wifi_col = g_view.ip[0] ? COL_OK : COL_WARN;
	} else if (!strcmp(st.state, "failed")) {
		snprintf(g_view.wifi, sizeof(g_view.wifi), "Wi-Fi: failed: %s", st.detail[0] ? st.detail : "?");
		g_view.wifi_col = COL_WARN;
	} else {
		snprintf(g_view.wifi, sizeof(g_view.wifi), "Wi-Fi: %s", st.state[0] ? st.state : "idle");
		g_view.wifi_col = COL_WARN;
	}
}

/* ---- llmchat's /api/status over loopback, one step per tick ---- */

static int s_fd = -1, s_connecting;
static uint64_t s_deadline;
static char s_buf[4096];
static int s_have;

static void status_close(void) {
	if (s_fd >= 0)
		_KeCloseFile(s_fd);
	s_fd = -1;
	s_connecting = 0;
}

static int json_field(const char* js, const char* key, char* out, int cap) {
	char pat[32];
	snprintf(pat, sizeof(pat), "\"%s\":", key);
	const char* p = strstr(js, pat);
	if (!p)
		return 0;
	p += strlen(pat);
	if (*p == '"')
		p++;
	int i = 0;
	while (*p && *p != '"' && *p != ',' && *p != '}' && i + 1 < cap)
		out[i++] = *p++;
	out[i] = 0;
	return 1;
}

static void status_parse(void) {
	const char* body = strstr(s_buf, "\r\n\r\n");
	char model[48], tps[16], tokens[16];
	if (!body || !json_field(body, "model", model, sizeof(model))) {
		snprintf(g_view.model, sizeof(g_view.model), "Model: answer not understood");
		return;
	}
	snprintf(g_view.model, sizeof(g_view.model), "Model: %s, ready", model);
	if (json_field(body, "tps", tps, sizeof(tps)) && json_field(body, "tokens", tokens, sizeof(tokens)) &&
		atoi(tokens) > 0)
		snprintf(g_view.speed, sizeof(g_view.speed), "Last reply: %s tokens, %s tok/s", tokens, tps);
	else
		g_view.speed[0] = 0;
	/* phones using the page: "clients":N and "dlist":"id kind msgs|..." */
	char n[8], list[512];
	memset(g_view.dev, 0, sizeof(g_view.dev));
	int clients = json_field(body, "clients", n, sizeof(n)) ? atoi(n) : 0;
	if (clients > 0)
		snprintf(g_view.phones, sizeof(g_view.phones), "%d phone%s connected", clients, clients > 1 ? "s" : "");
	else
		snprintf(g_view.phones, sizeof(g_view.phones), "No phone connected yet");
	if (json_field(body, "dlist", list, sizeof(list))) {
		char* p = list;
		for (int i = 0; i < 4 && p && *p; i++) {
			char* bar = strchr(p, '|');
			if (bar)
				*bar = 0;
			/* "id kind words msgs": the last word is the message count */
			char* sp = strrchr(p, ' ');
			if (sp) {
				*sp = 0;
				int m = atoi(sp + 1);
				char* k = strchr(p, ' ');
				if (k)
					*k++ = 0;
				snprintf(g_view.dev[i], sizeof(g_view.dev[i]), "%s  %s  %d msg%s", p, k ? k : "", m, m == 1 ? "" : "s");
			}
			p = bar ? bar + 1 : NULL;
		}
	}
}

static void status_tick(void) {
	uint64_t now = _KeGetCurrentMS();
	sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)g_port);
	a.sin_addr.s_addr = htonl(0x7F000001u);
	if (s_fd < 0) {
		s_fd = socket(AF_INET, SOCK_STREAM, 0);
		if (s_fd < 0)
			return;
		int one = 1;
		setsockopt(s_fd, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
		s_connecting = 1;
		s_have = 0;
		s_deadline = now + STATUS_TIMEOUT_MS;
	}
	if (s_connecting) {
		int rc = connect(s_fd, (sockaddr_*)&a, sizeof(a));   /* polls a started handshake */
		if (rc == -EINPROGRESS || rc == -EALREADY) {
			if (now > s_deadline) {
				status_close();
				snprintf(g_view.model, sizeof(g_view.model), "Model: no answer yet (loading?)");
			}
			return;
		}
		if (rc != 0 && rc != -EISCONN) {
			status_close();
			snprintf(g_view.model, sizeof(g_view.model), "Model: server not running yet");
			g_view.speed[0] = 0;
			return;
		}
		s_connecting = 0;
		static const char req[] = "GET /api/status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
		iovec iov;
		iov.iov_base = (void*)req;
		iov.iov_len = sizeof(req) - 1;
		msghdr m;
		memset(&m, 0, sizeof(m));
		m.msg_iov = &iov;
		m.msg_iovlen = 1;
		sendmsg(s_fd, &m, 0);
	}
	for (;;) {
		long n = (long)recvfrom(s_fd, s_buf + s_have, sizeof(s_buf) - 1 - s_have, 0, NULL, NULL);
		if (n == -EAGAIN) {
			/* the server answers between replies: a long reply is not an error */
			if (now > s_deadline + 60000) {
				status_close();
				snprintf(g_view.model, sizeof(g_view.model), "Model: busy");
			}
			return;
		}
		if (n > 0) {
			s_have += (int)n;
			s_buf[s_have] = 0;
			if (s_have < (int)sizeof(s_buf) - 1)
				continue;
		}
		/* closed (n == 0), an error, or the buffer is full: what we have is the answer */
		s_buf[s_have] = 0;
		if (s_have)
			status_parse();
		status_close();
		return;
	}
}

/* ---- drawing ---- */

static void text_center(ChWindow* win, const char* s, int y, int size, uint32_t col) {
	if (!font || !s[0])
		return;
	ChFontSetSize(font, size);
	int w = (int)ChFontGetWidth(font, (char*)s);
	int x = (win->info->width - w) / 2;
	if (x < 6)
		x = 6;
	ChFontDrawText(win->canv, font, (char*)s, x, y, size, col);
}

static void AIPoolPaint(ChWindow* win) {
	int W = win->info->width;
	ChDrawRect(win->canv, 0, 0, W, win->info->height, COL_BG);
	ChWindowPaintTitlebar(win);

	int y = 58;
	text_center(win, g_worker ? "Model worker" : "Scan to chat", y, 20, COL_FG);
	y += 20;
	text_center(win, g_name, y, 13, COL_MUTED);
	y += 14;

	int bx = (W - QR_BOX) / 2;
	if (g_worker) {
		/* no page here: the address to add on the chat page */
		ChDrawRect(win->canv, bx, y, QR_BOX, QR_BOX, 0xFF2A2F35u);
		text_center(win, "Holds part of the model for", y + 60, 14, COL_MUTED);
		text_center(win, "the device with the chat page", y + 80, 14, COL_MUTED);
		text_center(win, g_view.ip[0] ? g_view.ip : "waiting for the network...", y + QR_BOX / 2 + 10, 26, COL_FG);
		text_center(win, "On the phone: Run on > Add device,", y + QR_BOX - 50, 12, COL_MUTED);
		text_center(win, "type this address", y + QR_BOX - 32, 12, COL_MUTED);
		y += QR_BOX + 24;
	} else if (g_view.ip[0] && g_qr_size > 0) {
		int scale = QR_BOX / (g_qr_size + 8);   /* 4 light modules each side */
		int side = scale * (g_qr_size + 8);
		int ox = (W - side) / 2;
		ChDrawRect(win->canv, ox, y, side, side, 0xFFFFFFFFu);
		for (int r = 0; r < g_qr_size; r++)
			for (int c = 0; c < g_qr_size; c++)
				if (g_qr[r * g_qr_size + c])
					ChDrawRect(win->canv, ox + (c + 4) * scale, y + (r + 4) * scale, scale, scale, 0xFF000000u);
		y += side + 24;
		text_center(win, g_url, y, 14, COL_FG);
	} else {
		ChDrawRect(win->canv, bx, y, QR_BOX, QR_BOX, 0xFF2A2F35u);
		text_center(win, "Waiting for the network...", y + QR_BOX / 2, 14, COL_MUTED);
		y += QR_BOX + 24;
		text_center(win, "Phone and this device need the same Wi-Fi", y, 12, COL_MUTED);
	}
	y += 26;
	text_center(win, g_view.wifi, y, 12, g_view.wifi_col);
	y += 18;
	text_center(win, g_view.model, y, 12, COL_FG);
	y += 18;
	text_center(win, g_view.speed, y, 12, COL_MUTED);
	if (!g_worker && g_view.phones[0]) {
		y += 28;
		text_center(win, g_view.phones, y, 14, g_view.dev[0][0] ? COL_OK : COL_MUTED);
		for (int i = 0; i < 4 && g_view.dev[i][0]; i++) {
			y += 17;
			text_center(win, g_view.dev[i], y, 12, COL_FG);
		}
	}

	ChWindowPaintMainActivity(win);
	ChWindowUpdate(win, 0, 0, win->info->width, win->info->height, 1, 0);
	g_shown = g_view;
	g_painted = 1;
}

static void refresh(void) {
	poll_network();
	if (!g_worker)
		status_tick();
	else
		snprintf(g_view.model, sizeof(g_view.model), "llmchat --worker, port 47900");
	if (g_view.ip[0] && strcmp(g_view.ip, g_shown.ip)) {
		snprintf(g_url, sizeof(g_url), "http://%s:%d/", g_view.ip, g_port);
		g_qr_size = xeqr_encode((const uint8_t*)g_url, (int)strlen(g_url), XEQR_ECC_M, g_qr);
		_KePrint("[aipool] chat page at %s\r\n", g_url);
	}
	if (!g_painted || memcmp(&g_view, &g_shown, sizeof(View)))
		ChWindowPaint(mainWin);
}

static void WindowHandleMessage(PostEvent* e) {
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		int handle = e->dword4;
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* mouseWin = ChGetWindowByHandle(mainWin, handle);
			ChWindowHandleMouse(mouseWin, e->dword, e->dword2, e->dword3);
		} else if (e->dword5 == WINDOW_HANDLE_TYPE_POPUP) {
			ChWindow* pw = ChGetPopupWindowByHandle(mainWin, handle);
			ChPopupWindowHandleMouse(pw, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT:
		ChitralekhaProcessKey(e->dword);
		break;
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* focWin = ChGetWindowByHandle(mainWin, e->dword2);
		ChWindowHandleFocus(focWin, e->dword, e->dword2);
		break;
	}
	case DEODHAI_REPLY_DESTROY_BUFFER:
		ChWindowHandleDestroyBuffer(mainWin);
		break;
	case DEODHAI_REPLY_REINIT_BUFFER:
		ChWindowHandleReinitBuffer(mainWin, e->dword);
		break;
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

int main(int argc, char* argv[]) {
	read_config();
	/* Init starts this right behind the compositor: a window asked for
	 * before the compositor takes the display token is never answered */
	for (int i = 0; i < 600 && _KeProcessTokenGetThreadID(PROCESS_TOKEN_DISPLAY) <= 0; i++)
		_KeProcessSleep(100);
	_KeProcessSleep(1000);
	app = ChitralekhaStartApp(argc, argv);
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE | WINDOW_FLAG_STYLE_KNOT, (char*)"Xeneva AI", 40, 40, WIN_W,
							 WIN_H);
	mainWin->ChWinPaint = AIPoolPaint;
	font = ChInitialiseFont((char*)XENEVA_DEFAULT_FONT);
	snprintf(g_view.model, sizeof(g_view.model), "Model: starting...");
	refresh();
	_KePrint("[aipool] '%s', chat server port %d\r\n", g_name, g_port);

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	uint64_t next = 0;
	setjmp(mainWin->jump);
	while (1) {
		int err = _KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e);
		WindowHandleMessage(&e);
		uint64_t now = _KeGetCurrentMS();
		if (now >= next) {
			next = now + POLL_MS;
			refresh();
		}
		if (err == POSTBOX_NO_EVENT)
			_KeProcessSleep(100);
	}
}
