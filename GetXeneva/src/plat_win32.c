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
 * plat_win32.c -- Get Xeneva on Windows: a Win32 window painted with
 * SetDIBitsToDevice, disks from \\.\PhysicalDriveN and raw writes.
 *
 * The manifest (win32/getxeneva.manifest) asks for administrator rights
 * at start, which opening a physical drive for writing needs. Before
 * writing, every volume on the disk is locked and dismounted so Windows
 * lets the raw writes through.
 */

#include "gx.h"
#include "win32.h"
#include <stdlib.h>
#include <string.h>

extern int gx_main(int argc, char** argv);

int _fltused = 0x9875; /* the MSVC ABI's "floating point is used" marker */

/* ------------------------------------------------------------- strings */

static void _wide(const char* s, WCHAR* out, int n) {
	if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n))
		out[0] = 0;
}

static void _utf8(const WCHAR* s, char* out, int n) {
	if (!WideCharToMultiByte(CP_UTF8, 0, s, -1, out, n, NULL, NULL))
		out[0] = 0;
}

static void _last_error(char* err, size_t errn, const char* what) {
	WCHAR w[256];
	char m[512];
	DWORD code = GetLastError();
	if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, code, 0, w, 256, NULL))
		w[0] = 0;
	_utf8(w, m, sizeof(m));
	size_t l = strlen(m);
	while (l && (m[l - 1] == '\r' || m[l - 1] == '\n' || m[l - 1] == ' ' || m[l - 1] == '.'))
		m[--l] = 0;
	gx_fmt(err, errn, "%s: %s (error %u)", what, m, (unsigned)code);
}

/* --------------------------------------------------------------- window */

#define EVQ 64
static GxEvent _q[EVQ];
static int _qh, _qt;
static HWND _hwnd;
static uint32_t* _px;
static int _w, _h;
static int _hand;
static HCURSOR _cur_arrow, _cur_hand;
static BITMAPINFO _bmi;

static void _push(const GxEvent* e) {
	int next = (_qt + 1) % EVQ;
	if (next == _qh)
		return; /* full: drop */
	_q[_qt] = *e;
	_qt = next;
}

static void _blit(HDC dc) {
	SetDIBitsToDevice(dc, 0, 0, (DWORD)_w, (DWORD)_h, 0, 0, 0, (UINT)_h, _px, &_bmi, DIB_RGB_COLORS);
}

static LRESULT _wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
	GxEvent e;
	memset(&e, 0, sizeof(e));
	switch (msg) {
	case WM_PAINT: {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(h, &ps);
		_blit(dc);
		EndPaint(h, &ps);
		return 0;
	}
	case WM_ERASEBKGND:
		return 1;
	case WM_SETCURSOR:
		if ((lp & 0xFFFF) == HTCLIENT) {
			SetCursor(_hand ? _cur_hand : _cur_arrow);
			return 1;
		}
		break;
	case WM_CLOSE:
		e.type = GX_EV_QUIT;
		_push(&e);
		return 0;
	case WM_DESTROY:
		PostQuitMessage(0);
		return 0;
	case WM_MOUSEMOVE:
	case WM_LBUTTONDOWN:
	case WM_LBUTTONUP:
		e.type = msg == WM_MOUSEMOVE ? GX_EV_MOVE : (msg == WM_LBUTTONDOWN ? GX_EV_DOWN : GX_EV_UP);
		e.x = (short)(lp & 0xFFFF);
		e.y = (short)((lp >> 16) & 0xFFFF);
		if (msg == WM_LBUTTONDOWN)
			SetCapture(h);
		else if (msg == WM_LBUTTONUP)
			ReleaseCapture();
		/* collapse runs of moves */
		if (msg == WM_MOUSEMOVE && _qt != _qh && _q[(_qt + EVQ - 1) % EVQ].type == GX_EV_MOVE) {
			_q[(_qt + EVQ - 1) % EVQ] = e;
			return 0;
		}
		_push(&e);
		return 0;
	case WM_MOUSEWHEEL:
		e.type = GX_EV_WHEEL;
		e.wheel = (short)((wp >> 16) & 0xFFFF) > 0 ? 1 : -1;
		_push(&e);
		return 0;
	case WM_KEYDOWN:
		switch (wp) {
		case VK_LEFT: e.key = GX_KEY_LEFT; break;
		case VK_RIGHT: e.key = GX_KEY_RIGHT; break;
		case VK_UP: e.key = GX_KEY_UP; break;
		case VK_DOWN: e.key = GX_KEY_DOWN; break;
		case VK_HOME: e.key = GX_KEY_HOME; break;
		case VK_END: e.key = GX_KEY_END; break;
		case VK_BACK: e.key = GX_KEY_BACKSPACE; break;
		case VK_DELETE: e.key = GX_KEY_DELETE; break;
		case VK_RETURN: e.key = GX_KEY_ENTER; break;
		case VK_ESCAPE: e.key = GX_KEY_ESCAPE; break;
		case VK_TAB: e.key = GX_KEY_TAB; break;
		}
		if (e.key) {
			e.type = GX_EV_KEY;
			_push(&e);
			return 0;
		}
		break;
	case WM_CHAR:
		if (wp >= 0x20 && wp != 0x7F) {
			e.type = GX_EV_CHAR;
			e.ch = (uint32_t)wp;
			_push(&e);
		}
		return 0;
	}
	return DefWindowProcW(h, msg, wp, lp);
}

int plat_open(const char* title, int w, int h) {
	HINSTANCE inst = GetModuleHandleW(NULL);
	WCHAR wt[256];
	_wide(title, wt, 256);
	_w = w;
	_h = h;
	_px = (uint32_t*)calloc((size_t)w * h, 4);
	memset(&_bmi, 0, sizeof(_bmi));
	_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	_bmi.bmiHeader.biWidth = w;
	_bmi.bmiHeader.biHeight = -h; /* top down */
	_bmi.bmiHeader.biPlanes = 1;
	_bmi.bmiHeader.biBitCount = 32;
	_bmi.bmiHeader.biCompression = BI_RGB;
	_cur_arrow = LoadCursorW(NULL, IDC_ARROW);
	_cur_hand = LoadCursorW(NULL, IDC_HAND);

	WNDCLASSEXW wc;
	memset(&wc, 0, sizeof(wc));
	wc.cbSize = sizeof(wc);
	wc.style = CS_HREDRAW | CS_VREDRAW;
	wc.lpfnWndProc = _wndproc;
	wc.hInstance = inst;
	wc.hIcon = LoadIconW(inst, (LPCWSTR)(uintptr_t)1);
	wc.hIconSm = wc.hIcon;
	wc.hCursor = _cur_arrow;
	wc.lpszClassName = L"GetXeneva";
	if (!RegisterClassExW(&wc))
		return -1;
	DWORD style = WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
	RECT r = { 0, 0, w, h };
	AdjustWindowRectEx(&r, style, 0, 0);
	_hwnd = CreateWindowExW(0, L"GetXeneva", wt, style, CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top,
							NULL, NULL, inst, NULL);
	if (!_hwnd)
		return -1;
	ShowWindow(_hwnd, SW_SHOW);
	UpdateWindow(_hwnd);
	return 0;
}

uint32_t* plat_pixels(void) {
	return _px;
}

void plat_present(void) {
	HDC dc = GetDC(_hwnd);
	_blit(dc);
	ReleaseDC(_hwnd, dc);
}

void plat_cursor(int hand) {
	if (hand != _hand) {
		_hand = hand;
		SetCursor(hand ? _cur_hand : _cur_arrow);
	}
}

static void _pump(void) {
	MSG m;
	while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
		if (m.message == WM_QUIT) {
			GxEvent e;
			memset(&e, 0, sizeof(e));
			e.type = GX_EV_QUIT;
			_push(&e);
			continue;
		}
		TranslateMessage(&m);
		DispatchMessageW(&m);
	}
}

int plat_next_event(GxEvent* ev, int timeout_ms) {
	_pump();
	if (_qh == _qt) {
		MsgWaitForMultipleObjects(0, NULL, 0, (DWORD)timeout_ms, QS_ALLINPUT);
		_pump();
	}
	if (_qh == _qt)
		return 0;
	*ev = _q[_qh];
	_qh = (_qh + 1) % EVQ;
	return 1;
}

uint64_t plat_ms(void) {
	return GetTickCount64();
}

void plat_sleep(int ms) {
	Sleep((DWORD)ms);
}

typedef struct {
	void (*fn)(void*);
	void* arg;
} _ThreadStart;

static DWORD _thread_tramp(void* p) {
	_ThreadStart s = *(_ThreadStart*)p;
	free(p);
	s.fn(s.arg);
	return 0;
}

void plat_thread(void (*fn)(void*), void* arg) {
	_ThreadStart* s = (_ThreadStart*)malloc(sizeof(*s));
	s->fn = fn;
	s->arg = arg;
	HANDLE t = CreateThread(NULL, 0, _thread_tramp, s, 0, NULL);
	if (t)
		CloseHandle(t);
}

/* ---------------------------------------------------------------- files */

char plat_sep(void) {
	return '\\';
}

int plat_exe_dir(char* out, size_t n) {
	WCHAR w[GX_PATH_MAX];
	DWORD l = GetModuleFileNameW(NULL, w, GX_PATH_MAX);
	if (!l || l >= GX_PATH_MAX)
		return -1;
	_utf8(w, out, (int)n);
	char* s = strrchr(out, '\\');
	if (s)
		*s = 0;
	return 0;
}

int plat_home_dir(char* out, size_t n) {
	WCHAR w[GX_PATH_MAX];
	DWORD l = GetEnvironmentVariableW(L"USERPROFILE", w, GX_PATH_MAX);
	if (!l || l >= GX_PATH_MAX)
		return -1;
	_utf8(w, out, (int)n);
	return 0;
}

static int _attrs(const char* path, WIN32_FILE_ATTRIBUTE_DATA* a) {
	WCHAR w[GX_PATH_MAX];
	_wide(path, w, GX_PATH_MAX);
	return GetFileAttributesExW(w, 0, a) ? 0 : -1;
}

int plat_exists(const char* path) {
	WIN32_FILE_ATTRIBUTE_DATA a;
	return _attrs(path, &a) == 0;
}

int64_t plat_file_size(const char* path) {
	WIN32_FILE_ATTRIBUTE_DATA a;
	if (_attrs(path, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
		return -1;
	return ((int64_t)a.nFileSizeHigh << 32) | a.nFileSizeLow;
}

int plat_mkdirs(const char* path) {
	char p[GX_PATH_MAX];
	WCHAR w[GX_PATH_MAX];
	gx_strcpy(p, sizeof(p), path);
	for (char* s = p; *s; s++)
		if (*s == '/')
			*s = '\\';
	size_t l = strlen(p);
	for (size_t i = 3; i <= l; i++) { /* skip "C:\" */
		if (p[i] != '\\' && p[i] != 0)
			continue;
		char c = p[i];
		p[i] = 0;
		_wide(p, w, GX_PATH_MAX);
		if (!CreateDirectoryW(w, NULL) && GetLastError() != ERROR_ALREADY_EXISTS)
			return -1;
		p[i] = c;
	}
	return 0;
}

int plat_write_text(const char* path, const char* text, int executable) {
	WCHAR w[GX_PATH_MAX];
	_wide(path, w, GX_PATH_MAX);
	HANDLE f = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE)
		return -1;
	DWORD wr = 0, l = (DWORD)strlen(text);
	BOOL ok = WriteFile(f, text, l, &wr, NULL) && wr == l;
	CloseHandle(f);
	return ok ? 0 : -1;
}

int plat_have_program(const char* name) {
	WCHAR w[128], out[GX_PATH_MAX];
	char exe[128];
	gx_fmt(exe, sizeof(exe), "%s.exe", name);
	_wide(exe, w, 128);
	if (SearchPathW(NULL, w, NULL, GX_PATH_MAX, out, NULL))
		return 1;
	char p[GX_PATH_MAX];
	gx_fmt(p, sizeof(p), "C:\\Program Files\\qemu\\%s", exe);
	return plat_exists(p);
}

int plat_launch(const char* dir, const char* script) {
	WCHAR wdir[GX_PATH_MAX], cmd[GX_PATH_MAX + 64];
	char c[GX_PATH_MAX + 64];
	gx_fmt(c, sizeof(c), "cmd.exe /c \"%s\"", script);
	_wide(c, cmd, GX_PATH_MAX + 64);
	_wide(dir, wdir, GX_PATH_MAX);
	STARTUPINFOW si;
	PROCESS_INFORMATION pi;
	memset(&si, 0, sizeof(si));
	si.cb = sizeof(si);
	if (!CreateProcessW(NULL, cmd, NULL, NULL, 0, CREATE_NO_WINDOW, NULL, wdir, &si, &pi))
		return -1;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return 0;
}

#define COPY_CHUNK (4u << 20)

int plat_copy_file(const char* src, const char* dst, GxProgress* prog, char* err, size_t errn) {
	WCHAR ws[GX_PATH_MAX], wd[GX_PATH_MAX];
	_wide(src, ws, GX_PATH_MAX);
	_wide(dst, wd, GX_PATH_MAX);
	HANDLE in = CreateFileW(ws, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (in == INVALID_HANDLE_VALUE) {
		_last_error(err, errn, src);
		return -1;
	}
	HANDLE out = CreateFileW(wd, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (out == INVALID_HANDLE_VALUE) {
		_last_error(err, errn, dst);
		CloseHandle(in);
		return -1;
	}
	char* buf = (char*)malloc(COPY_CHUNK);
	int rc = 0;
	for (;;) {
		DWORD r = 0, w = 0;
		if (prog->cancel) {
			gx_fmt(err, errn, "Cancelled.");
			rc = -1;
			break;
		}
		if (!ReadFile(in, buf, COPY_CHUNK, &r, NULL)) {
			_last_error(err, errn, src);
			rc = -1;
			break;
		}
		if (!r)
			break;
		if (!WriteFile(out, buf, r, &w, NULL) || w != r) {
			_last_error(err, errn, dst);
			rc = -1;
			break;
		}
		prog->done += r;
	}
	free(buf);
	FlushFileBuffers(out);
	CloseHandle(out);
	CloseHandle(in);
	return rc;
}

/* --------------------------------------------------------------- drives */

static int _disk_number(HANDLE h) {
	STORAGE_DEVICE_NUMBER n;
	DWORD got;
	if (!DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, &n, sizeof(n), &got, NULL))
		return -1;
	return (int)n.DeviceNumber;
}

/* the disk Windows runs from (%SystemDrive%) */
static int _system_disk(void) {
	WCHAR sd[16], p[32];
	if (!GetEnvironmentVariableW(L"SystemDrive", sd, 16))
		return 0;
	memcpy(p, L"\\\\.\\", 8);
	memcpy(p + 4, sd, (wcslen(sd) + 1) * sizeof(WCHAR));
	HANDLE h = CreateFileW(p, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return 0;
	int n = _disk_number(h);
	CloseHandle(h);
	return n;
}

/*
 * Visit each volume with an extent on `disk`. With `lock`, open it for
 * writing, lock and dismount it and keep the handle in held[] (the lock
 * lasts until the handle closes). Returns the number of volumes, -1 if
 * one could not be locked.
 */
static int _volumes_on(int disk, int lock, HANDLE* held, int maxheld, char* err, size_t errn) {
	WCHAR name[GX_PATH_MAX];
	int count = 0;
	HANDLE fv = FindFirstVolumeW(name, GX_PATH_MAX);
	if (fv == INVALID_HANDLE_VALUE)
		return 0;
	do {
		size_t l = wcslen(name);
		if (l && name[l - 1] == L'\\')
			name[l - 1] = 0; /* open the volume, not its root directory */
		HANDLE h = CreateFileW(name, lock ? (GENERIC_READ | GENERIC_WRITE) : 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
							   OPEN_EXISTING, 0, NULL);
		if (h == INVALID_HANDLE_VALUE)
			continue;
		union {
			VOLUME_DISK_EXTENTS v;
			BYTE raw[sizeof(VOLUME_DISK_EXTENTS) + 16 * sizeof(DISK_EXTENT)];
		} ext;
		DWORD got;
		int on = 0;
		if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0, &ext, sizeof(ext), &got, NULL))
			for (DWORD i = 0; i < ext.v.NumberOfDiskExtents && i < 17; i++)
				if ((int)ext.v.Extents[i].DiskNumber == disk)
					on = 1;
		if (!on) {
			CloseHandle(h);
			continue;
		}
		count++;
		if (!lock) {
			CloseHandle(h);
			continue;
		}
		if (!DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &got, NULL)) {
			_last_error(err, errn, "A volume on the drive is in use (close Explorer windows and programs using it)");
			CloseHandle(h);
			FindVolumeClose(fv);
			return -1;
		}
		DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &got, NULL);
		if (count <= maxheld)
			held[count - 1] = h;
		else
			CloseHandle(h);
	} while (FindNextVolumeW(fv, name, GX_PATH_MAX));
	FindVolumeClose(fv);
	return count;
}

static void _trim(char* s) {
	size_t l = strlen(s);
	while (l && s[l - 1] == ' ')
		s[--l] = 0;
	size_t i = 0;
	while (s[i] == ' ')
		i++;
	if (i)
		memmove(s, s + i, l - i + 1);
}

int plat_list_drives(GxDrive* out, int max) {
	int sys = _system_disk(), n = 0;
	for (int i = 0; i < 32 && n < max; i++) {
		WCHAR p[64];
		char ap[64];
		gx_fmt(ap, sizeof(ap), "\\\\.\\PhysicalDrive%d", i);
		_wide(ap, p, 64);
		HANDLE h = CreateFileW(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
		if (h == INVALID_HANDLE_VALUE)
			continue;
		GxDrive* d = &out[n];
		memset(d, 0, sizeof(*d));
		gx_strcpy(d->path, sizeof(d->path), ap);

		GET_LENGTH_INFORMATION len;
		DWORD got;
		if (!DeviceIoControl(h, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &got, NULL) || len.Length.QuadPart <= 0) {
			CloseHandle(h); /* card reader without a card */
			continue;
		}
		d->size = (uint64_t)len.Length.QuadPart;

		STORAGE_PROPERTY_QUERY q;
		memset(&q, 0, sizeof(q));
		union {
			STORAGE_DEVICE_DESCRIPTOR d;
			BYTE raw[1024];
		} desc;
		memset(&desc, 0, sizeof(desc));
		int bus = 0;
		if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), &desc, sizeof(desc), &got, NULL)) {
			char vendor[128] = "", product[128] = "";
			if (desc.d.VendorIdOffset && desc.d.VendorIdOffset < sizeof(desc))
				gx_strcpy(vendor, sizeof(vendor), (const char*)desc.raw + desc.d.VendorIdOffset);
			if (desc.d.ProductIdOffset && desc.d.ProductIdOffset < sizeof(desc))
				gx_strcpy(product, sizeof(product), (const char*)desc.raw + desc.d.ProductIdOffset);
			_trim(vendor);
			_trim(product);
			gx_fmt(d->name, sizeof(d->name), "%s%s%s", vendor, vendor[0] && product[0] ? " " : "", product);
			bus = desc.d.BusType;
			d->removable = desc.d.RemovableMedia != 0;
		}
		switch (bus) {
		case BusTypeUsb: gx_strcpy(d->bus, sizeof(d->bus), "USB"); d->removable = 1; break;
		case BusTypeSd:
		case BusTypeMmc: gx_strcpy(d->bus, sizeof(d->bus), "SD card"); d->removable = 1; break;
		case BusTypeNvme: gx_strcpy(d->bus, sizeof(d->bus), "NVMe"); break;
		case BusTypeSata: gx_strcpy(d->bus, sizeof(d->bus), "SATA"); break;
		default: gx_strcpy(d->bus, sizeof(d->bus), d->removable ? "Removable" : "Disk"); break;
		}
		int num = _disk_number(h);
		CloseHandle(h);
		if (num < 0)
			num = i;
		d->system = num == sys;
		d->mounted = _volumes_on(num, 0, NULL, 0, NULL, 0) > 0;
		n++;
	}
	return n;
}

/*
 * one part of what goes to the drive: len bytes from in (or zeros when in
 * is INVALID_HANDLE_VALUE); the first sector of the image gets the
 * store's partition when store_span is set
 */
static int _write_part(HANDLE in, HANDLE out, char* buf, uint64_t len, const char* what, const GxDrive* d, uint64_t* doneb,
				 GxProgress* prog, uint64_t store_off, uint64_t store_span, char* err, size_t errn) {
	uint64_t left = len;
	while (left) {
		DWORD r = 0, w = 0;
		if (prog->cancel) {
			gx_fmt(err, errn, "Cancelled. The drive is only partly written.");
			return -1;
		}
		DWORD want = left < COPY_CHUNK ? (DWORD)left : COPY_CHUNK;
		if (in == INVALID_HANDLE_VALUE) {
			memset(buf, 0, want);
			r = want;
		} else {
			if (!ReadFile(in, buf, want, &r, NULL)) {
				_last_error(err, errn, what);
				return -1;
			}
			if (!r) {
				gx_fmt(err, errn, "Reading %s failed: short file", what);
				return -1;
			}
		}
		if (*doneb == 0 && store_span) {
			if (r < 512 || gx_mbr_add_store((uint8_t*)buf, store_off, store_span)) {
				gx_fmt(err, errn, "%s has no free partition slot for the model.", what);
				return -1;
			}
		}
		DWORD padded = (r + 4095u) & ~4095u;
		if (padded != r)
			memset(buf + r, 0, padded - r);
		if (!WriteFile(out, buf, padded, &w, NULL) || w != padded) {
			char at[96];
			gx_fmt(at, sizeof(at), "Writing %s at %llu MB", d->path, (unsigned long long)(*doneb >> 20));
			_last_error(err, errn, at);
			return -1;
		}
		*doneb += r;
		left -= r;
		prog->done = *doneb;
	}
	return 0;
}

int plat_write_image(const char* img, const char* store, const GxDrive* d, GxProgress* prog, char* err, size_t errn) {
	WCHAR wimg[GX_PATH_MAX], wdev[128], wstore[GX_PATH_MAX];
	_wide(img, wimg, GX_PATH_MAX);
	_wide(d->path, wdev, 128);
	int with_store = store && store[0];
	if (with_store)
		_wide(store, wstore, GX_PATH_MAX);

	HANDLE probe = CreateFileW(wdev, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	if (probe == INVALID_HANDLE_VALUE) {
		_last_error(err, errn, d->path);
		return -1;
	}
	int disk = _disk_number(probe);
	CloseHandle(probe);
	if (disk < 0 || disk == _system_disk()) {
		gx_fmt(err, errn, "%s holds Windows; refusing to write it.", d->path);
		return -1;
	}

	HANDLE held[32];
	int nvol = _volumes_on(disk, 1, held, 32, err, errn);
	if (nvol < 0)
		return -1;
	if (nvol > 32)
		nvol = 32;

	int rc = -1;
	HANDLE in = CreateFileW(wimg, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	HANDLE sin = INVALID_HANDLE_VALUE;
	HANDLE out = INVALID_HANDLE_VALUE;
	char* buf = NULL;
	if (in == INVALID_HANDLE_VALUE) {
		_last_error(err, errn, img);
		goto done;
	}
	uint64_t img_size = (uint64_t)plat_file_size(img), store_size = 0, store_off = 0, store_span = 0;
	if (with_store) {
		sin = CreateFileW(wstore, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (sin == INVALID_HANDLE_VALUE) {
			_last_error(err, errn, store);
			goto done;
		}
		store_size = (uint64_t)plat_file_size(store);
		gx_store_layout(img_size, store_size, &store_off, &store_span);
	}
	out = CreateFileW(wdev, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
					  FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH, NULL);
	if (out == INVALID_HANDLE_VALUE) {
		_last_error(err, errn, d->path);
		goto done;
	}
	uint64_t total = with_store ? store_off + store_size : img_size;
	uint64_t need = with_store ? store_off + store_span : img_size;
	if (d->size && need > d->size) {
		gx_fmt(err, errn, "Xeneva%s needs %llu MB; the drive has %llu MB.", with_store ? " with the model" : "",
			   (unsigned long long)(need >> 20), (unsigned long long)(d->size >> 20));
		goto done;
	}
	prog->total = total;
	/* unbuffered writes need sector aligned buffers and lengths */
	buf = (char*)VirtualAlloc(NULL, COPY_CHUNK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
	if (!buf) {
		gx_fmt(err, errn, "Out of memory.");
		goto done;
	}
	uint64_t doneb = 0;
	if (_write_part(in, out, buf, img_size, img, d, &doneb, prog, store_off, with_store ? store_span : 0, err, errn))
		goto done;
	if (with_store) {
		if (_write_part(INVALID_HANDLE_VALUE, out, buf, store_off - img_size, "padding", d, &doneb, prog, 0, 0, err, errn) ||
			_write_part(sin, out, buf, store_size, store, d, &doneb, prog, 0, 0, err, errn))
			goto done;
	}
	FlushFileBuffers(out);
	DWORD got;
	DeviceIoControl(out, IOCTL_DISK_UPDATE_PROPERTIES, NULL, 0, NULL, 0, &got, NULL);
	rc = 0;
done:
	if (buf)
		VirtualFree(buf, 0, MEM_RELEASE);
	if (out != INVALID_HANDLE_VALUE)
		CloseHandle(out);
	if (in != INVALID_HANDLE_VALUE)
		CloseHandle(in);
	if (sin != INVALID_HANDLE_VALUE)
		CloseHandle(sin);
	for (int i = 0; i < nvol; i++)
		CloseHandle(held[i]);
	return rc;
}

int plat_helper_main(int argc, char** argv) {
	return 1; /* not used: the whole process is elevated */
}

/* ---------------------------------------------------------------- entry */

void GxWinMain(void) {
	static char* argv[] = { (char*)"GetXeneva", NULL };
	int rc = gx_main(1, argv);
	if (rc && !_hwnd)
		MessageBoxW(NULL, L"Get Xeneva could not start.", L"Get Xeneva", MB_ICONERROR);
	ExitProcess((UINT)rc);
}
