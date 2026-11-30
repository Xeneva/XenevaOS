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
 * plat_linux.c -- Get Xeneva on Linux: an X11 window (XWayland on Wayland
 * desktops), block devices from /sys/block, and raw writes.
 *
 * The window runs as the user. Writing a device needs root, so
 * plat_write_image runs this same binary again as
 *     pkexec getxeneva --gx-write IMAGE DEVICE
 * which writes and reports "P done total" lines on stdout. Run as root
 * (sudo) and it writes in process instead.
 */

#define _GNU_SOURCE
#include "gx.h"
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/keysym.h>
#include <X11/cursorfont.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef BLKRRPART
#define BLKRRPART _IO(0x12, 95)
#endif
#ifndef BLKGETSIZE64
#define BLKGETSIZE64 _IOR(0x12, 114, size_t)
#endif

extern int gx_main(int argc, char** argv);

/* ---------------------------------------------------------------- window */

static Display* _dpy;
static Window _win;
static GC _gc;
static XImage* _img;
static uint32_t* _px;
static int _w, _h;
static Atom _wm_delete;
static Cursor _cur_arrow, _cur_hand;
static int _cur_is_hand = -1;

int plat_open(const char* title, int w, int h) {
	_dpy = XOpenDisplay(NULL);
	if (!_dpy) {
		fprintf(stderr, "getxeneva: cannot open the X display (is DISPLAY set?)\n");
		return -1;
	}
	int scr = DefaultScreen(_dpy);
	XVisualInfo vi;
	if (!XMatchVisualInfo(_dpy, scr, 24, TrueColor, &vi)) {
		fprintf(stderr, "getxeneva: needs a 24 bit TrueColor display\n");
		return -1;
	}
	_w = w;
	_h = h;
	XSetWindowAttributes wa;
	memset(&wa, 0, sizeof(wa));
	wa.background_pixel = 0xFAF7F0;
	wa.colormap = XCreateColormap(_dpy, RootWindow(_dpy, scr), vi.visual, AllocNone);
	wa.event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
					LeaveWindowMask | StructureNotifyMask;
	_win = XCreateWindow(_dpy, RootWindow(_dpy, scr), 0, 0, (unsigned)w, (unsigned)h, 0, 24, InputOutput, vi.visual,
						 CWBackPixel | CWColormap | CWEventMask, &wa);

	XSizeHints* sh = XAllocSizeHints();
	sh->flags = PMinSize | PMaxSize;
	sh->min_width = sh->max_width = w;
	sh->min_height = sh->max_height = h;
	XSetWMNormalHints(_dpy, _win, sh);
	XFree(sh);

	XStoreName(_dpy, _win, title);
	Atom utf8 = XInternAtom(_dpy, "UTF8_STRING", False);
	XChangeProperty(_dpy, _win, XInternAtom(_dpy, "_NET_WM_NAME", False), utf8, 8, PropModeReplace,
					(const unsigned char*)title, (int)strlen(title));
	XClassHint ch = { (char*)"getxeneva", (char*)"GetXeneva" };
	XSetClassHint(_dpy, _win, &ch);

	_wm_delete = XInternAtom(_dpy, "WM_DELETE_WINDOW", False);
	XSetWMProtocols(_dpy, _win, &_wm_delete, 1);

	_gc = XCreateGC(_dpy, _win, 0, NULL);
	_px = (uint32_t*)calloc((size_t)w * h, 4);
	_img = XCreateImage(_dpy, vi.visual, 24, ZPixmap, 0, (char*)_px, (unsigned)w, (unsigned)h, 32, w * 4);
	_cur_arrow = XCreateFontCursor(_dpy, XC_left_ptr);
	_cur_hand = XCreateFontCursor(_dpy, XC_hand2);

	XMapWindow(_dpy, _win);
	XFlush(_dpy);
	return 0;
}

uint32_t* plat_pixels(void) {
	return _px;
}

void plat_present(void) {
	XPutImage(_dpy, _win, _gc, _img, 0, 0, 0, 0, (unsigned)_w, (unsigned)_h);
	XFlush(_dpy);
}

void plat_cursor(int hand) {
	if (!_dpy || hand == _cur_is_hand)
		return;
	_cur_is_hand = hand;
	XDefineCursor(_dpy, _win, hand ? _cur_hand : _cur_arrow);
}

int plat_next_event(GxEvent* ev, int timeout_ms) {
	memset(ev, 0, sizeof(*ev));
	if (!XPending(_dpy)) {
		int fd = ConnectionNumber(_dpy);
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(fd, &fds);
		struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
		if (select(fd + 1, &fds, NULL, NULL, &tv) <= 0 && !XPending(_dpy))
			return 0;
		if (!XPending(_dpy))
			return 0;
	}
	XEvent e;
	XNextEvent(_dpy, &e);
	switch (e.type) {
	case Expose:
		ev->type = GX_EV_NONE;
		return 1;
	case ClientMessage:
		if ((Atom)e.xclient.data.l[0] == _wm_delete) {
			ev->type = GX_EV_QUIT;
			return 1;
		}
		return 1;
	case MotionNotify:
		/* only the latest position matters */
		while (XCheckTypedWindowEvent(_dpy, _win, MotionNotify, &e))
			;
		ev->type = GX_EV_MOVE;
		ev->x = e.xmotion.x;
		ev->y = e.xmotion.y;
		return 1;
	case LeaveNotify:
		ev->type = GX_EV_LEAVE;
		return 1;
	case ButtonPress:
	case ButtonRelease:
		if (e.xbutton.button == Button4 || e.xbutton.button == Button5) {
			ev->type = e.type == ButtonPress ? GX_EV_WHEEL : GX_EV_NONE;
			ev->wheel = e.xbutton.button == Button4 ? 1 : -1;
			return 1;
		}
		if (e.xbutton.button != Button1)
			return 1;
		ev->type = e.type == ButtonPress ? GX_EV_DOWN : GX_EV_UP;
		ev->x = e.xbutton.x;
		ev->y = e.xbutton.y;
		return 1;
	case KeyPress: {
		char buf[8] = { 0 };
		KeySym ks;
		int n = XLookupString(&e.xkey, buf, sizeof(buf) - 1, &ks, NULL);
		switch (ks) {
		case XK_Left: ev->key = GX_KEY_LEFT; break;
		case XK_Right: ev->key = GX_KEY_RIGHT; break;
		case XK_Up: ev->key = GX_KEY_UP; break;
		case XK_Down: ev->key = GX_KEY_DOWN; break;
		case XK_Home: ev->key = GX_KEY_HOME; break;
		case XK_End: ev->key = GX_KEY_END; break;
		case XK_BackSpace: ev->key = GX_KEY_BACKSPACE; break;
		case XK_Delete: ev->key = GX_KEY_DELETE; break;
		case XK_Return:
		case XK_KP_Enter: ev->key = GX_KEY_ENTER; break;
		case XK_Escape: ev->key = GX_KEY_ESCAPE; break;
		case XK_Tab: ev->key = GX_KEY_TAB; break;
		}
		if (ev->key) {
			ev->type = GX_EV_KEY;
			return 1;
		}
		if (n == 1 && (unsigned char)buf[0] >= 0x20) {
			ev->type = GX_EV_CHAR;
			ev->ch = (unsigned char)buf[0];
		}
		return 1;
	}
	}
	return 1;
}

uint64_t plat_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

void plat_sleep(int ms) {
	usleep((useconds_t)ms * 1000);
}

typedef struct {
	void (*fn)(void*);
	void* arg;
} _ThreadStart;

static void* _thread_tramp(void* p) {
	_ThreadStart s = *(_ThreadStart*)p;
	free(p);
	s.fn(s.arg);
	return NULL;
}

void plat_thread(void (*fn)(void*), void* arg) {
	pthread_t t;
	_ThreadStart* s = malloc(sizeof(*s));
	s->fn = fn;
	s->arg = arg;
	pthread_create(&t, NULL, _thread_tramp, s);
	pthread_detach(t);
}

/* ----------------------------------------------------------------- files */

char plat_sep(void) {
	return '/';
}

int plat_exe_dir(char* out, size_t n) {
	ssize_t l = readlink("/proc/self/exe", out, n - 1);
	if (l <= 0)
		return -1;
	out[l] = 0;
	char* s = strrchr(out, '/');
	if (s)
		*s = 0;
	return 0;
}

int plat_home_dir(char* out, size_t n) {
	const char* h = getenv("HOME");
	if (!h || !*h)
		return -1;
	gx_strcpy(out, n, h);
	return 0;
}

int plat_exists(const char* path) {
	struct stat st;
	return stat(path, &st) == 0;
}

int64_t plat_file_size(const char* path) {
	struct stat st;
	if (stat(path, &st) || !S_ISREG(st.st_mode))
		return -1;
	return (int64_t)st.st_size;
}

int plat_mkdirs(const char* path) {
	char p[GX_PATH_MAX];
	gx_strcpy(p, sizeof(p), path);
	for (char* s = p + 1; *s; s++) {
		if (*s != '/')
			continue;
		*s = 0;
		if (mkdir(p, 0755) && errno != EEXIST)
			return -1;
		*s = '/';
	}
	if (mkdir(p, 0755) && errno != EEXIST)
		return -1;
	return 0;
}

int plat_write_text(const char* path, const char* text, int executable) {
	FILE* f = fopen(path, "wb");
	if (!f)
		return -1;
	size_t l = strlen(text);
	int ok = fwrite(text, 1, l, f) == l;
	if (fclose(f))
		ok = 0;
	if (executable)
		chmod(path, 0755);
	return ok ? 0 : -1;
}

int plat_have_program(const char* name) {
	const char* path = getenv("PATH");
	char p[GX_PATH_MAX];
	if (!path)
		path = "/usr/local/bin:/usr/bin:/bin";
	while (*path) {
		const char* e = strchr(path, ':');
		size_t l = e ? (size_t)(e - path) : strlen(path);
		if (l && l < sizeof(p) - 64) {
			memcpy(p, path, l);
			gx_fmt(p + l, sizeof(p) - l, "/%s", name);
			if (access(p, X_OK) == 0)
				return 1;
		}
		path += l;
		if (*path == ':')
			path++;
	}
	return 0;
}

int plat_launch(const char* dir, const char* script) {
	pid_t pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		setsid();
		if (chdir(dir))
			_exit(127);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) {
			dup2(nul, 0);
			dup2(nul, 1);
			dup2(nul, 2);
		}
		/* double fork: the launcher is not our child once it runs */
		if (fork() == 0) {
			execl("/bin/sh", "sh", script, (char*)NULL);
			_exit(127);
		}
		_exit(0);
	}
	waitpid(pid, NULL, 0);
	return 0;
}

#define COPY_CHUNK (4u << 20)

int plat_copy_file(const char* src, const char* dst, GxProgress* prog, char* err, size_t errn) {
	int in = open(src, O_RDONLY | O_CLOEXEC);
	if (in < 0) {
		gx_fmt(err, errn, "Cannot open %s: %s", src, strerror(errno));
		return -1;
	}
	int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (out < 0) {
		gx_fmt(err, errn, "Cannot create %s: %s", dst, strerror(errno));
		close(in);
		return -1;
	}
	char* buf = malloc(COPY_CHUNK);
	int rc = 0;
	for (;;) {
		if (prog->cancel) {
			gx_fmt(err, errn, "Cancelled.");
			rc = -1;
			break;
		}
		ssize_t r = read(in, buf, COPY_CHUNK);
		if (r < 0) {
			gx_fmt(err, errn, "Reading %s failed: %s", src, strerror(errno));
			rc = -1;
			break;
		}
		if (r == 0)
			break;
		for (ssize_t o = 0; o < r;) {
			ssize_t w = write(out, buf + o, (size_t)(r - o));
			if (w <= 0) {
				gx_fmt(err, errn, "Writing %s failed: %s", dst, strerror(errno));
				rc = -1;
				break;
			}
			o += w;
		}
		if (rc)
			break;
		prog->done += (uint64_t)r;
	}
	free(buf);
	close(in);
	if (fsync(out) && !rc) {
		gx_fmt(err, errn, "Writing %s failed: %s", dst, strerror(errno));
		rc = -1;
	}
	close(out);
	return rc;
}

/* ---------------------------------------------------------------- drives */

static int _read_line(const char* path, char* out, size_t n) {
	FILE* f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(out, (int)n, f))
		out[0] = 0;
	fclose(f);
	size_t l = strlen(out);
	while (l && (out[l - 1] == '\n' || out[l - 1] == ' '))
		out[--l] = 0;
	return 0;
}

/* partition "sdb1" of disk "sdb"?  (sysfs lists partitions under the disk) */
static int _part_of(const char* disk, const char* dev) {
	char p[PATH_MAX];
	if (!strcmp(disk, dev))
		return 1;
	gx_fmt(p, sizeof(p), "/sys/block/%s/%s", disk, dev);
	return access(p, F_OK) == 0;
}

static const char* _system_mounts[] = { "/", "/boot", "/boot/efi", "/efi", "/usr", "/var", "/home", NULL };

/* 1 if a mount or swap on this disk; *sys set if it's one the OS needs */
static int _disk_mounted(const char* disk, int* sys) {
	char line[1024], src[512], mnt[512];
	int mounted = 0;
	FILE* f = fopen("/proc/mounts", "r");
	if (f) {
		while (fgets(line, sizeof(line), f)) {
			if (sscanf(line, "%511s %511s", src, mnt) != 2 || strncmp(src, "/dev/", 5))
				continue;
			if (!_part_of(disk, src + 5))
				continue;
			mounted = 1;
			for (int i = 0; _system_mounts[i]; i++)
				if (!strcmp(mnt, _system_mounts[i]))
					*sys = 1;
		}
		fclose(f);
	}
	f = fopen("/proc/swaps", "r");
	if (f) {
		while (fgets(line, sizeof(line), f))
			if (sscanf(line, "%511s", src) == 1 && !strncmp(src, "/dev/", 5) && _part_of(disk, src + 5))
				*sys = mounted = 1;
		fclose(f);
	}
	/* a partition held by device mapper / md (LUKS, LVM, RAID): in use */
	char p[PATH_MAX];
	gx_fmt(p, sizeof(p), "/sys/block/%s", disk);
	DIR* d = opendir(p);
	if (d) {
		struct dirent* e;
		while ((e = readdir(d))) {
			if (strncmp(e->d_name, disk, strlen(disk)))
				continue;
			char hp[PATH_MAX];
			gx_fmt(hp, sizeof(hp), "/sys/block/%s/%s/holders", disk, e->d_name);
			DIR* h = opendir(hp);
			if (!h)
				continue;
			struct dirent* he;
			while ((he = readdir(h)))
				if (he->d_name[0] != '.')
					*sys = 1;
			closedir(h);
		}
		closedir(d);
	}
	return mounted;
}

int plat_list_drives(GxDrive* out, int max) {
	static const char* skip[] = { "loop", "ram", "zram", "dm-", "md", "sr", "nbd", "fd", "zd", "mtd", NULL };
	DIR* d = opendir("/sys/block");
	int n = 0;
	if (!d)
		return 0;
	struct dirent* e;
	while ((e = readdir(d)) && n < max) {
		const char* name = e->d_name;
		if (name[0] == '.')
			continue;
		int bad = 0;
		for (int i = 0; skip[i]; i++)
			if (!strncmp(name, skip[i], strlen(skip[i])))
				bad = 1;
		if (bad)
			continue;
		char p[PATH_MAX], v[256], real[PATH_MAX];
		GxDrive* g = &out[n];
		memset(g, 0, sizeof(*g));
		gx_fmt(p, sizeof(p), "/sys/block/%s/size", name);
		if (_read_line(p, v, sizeof(v)))
			continue;
		g->size = strtoull(v, NULL, 10) * 512ull;
		if (!g->size)
			continue; /* card reader with no card */
		gx_fmt(g->path, sizeof(g->path), "/dev/%s", name);
		gx_fmt(p, sizeof(p), "/sys/block/%s/removable", name);
		if (!_read_line(p, v, sizeof(v)))
			g->removable = v[0] == '1';
		gx_fmt(p, sizeof(p), "/sys/block/%s", name);
		if (!realpath(p, real))
			real[0] = 0;
		if (strstr(real, "/usb")) {
			gx_strcpy(g->bus, sizeof(g->bus), "USB");
			g->removable = 1;
		} else if (!strncmp(name, "mmcblk", 6)) {
			gx_strcpy(g->bus, sizeof(g->bus), "SD card");
			g->removable = 1;
		} else if (!strncmp(name, "nvme", 4)) {
			gx_strcpy(g->bus, sizeof(g->bus), "NVMe");
		} else {
			gx_strcpy(g->bus, sizeof(g->bus), g->removable ? "Removable" : "SATA");
		}
		char vendor[128] = "", model[128] = "";
		gx_fmt(p, sizeof(p), "/sys/block/%s/device/vendor", name);
		_read_line(p, vendor, sizeof(vendor));
		gx_fmt(p, sizeof(p), "/sys/block/%s/device/model", name);
		if (_read_line(p, model, sizeof(model))) {
			gx_fmt(p, sizeof(p), "/sys/block/%s/device/name", name);
			_read_line(p, model, sizeof(model));
		}
		if (!strncmp(name, "mmcblk", 6) && !vendor[0])
			gx_strcpy(vendor, sizeof(vendor), "SD");
		gx_fmt(g->name, sizeof(g->name), "%s%s%s", vendor, vendor[0] && model[0] ? " " : "", model);
		g->mounted = _disk_mounted(name, &g->system);
		n++;
	}
	closedir(d);
	return n;
}

/* ------------------------------------------------------------ raw writes */

typedef void (*_WriteCb)(void* ctx, uint64_t done, uint64_t total);

/* unmount every mounted partition of /dev/<disk> */
static int _unmount_all(const char* disk, char* err, size_t errn) {
	char line[1024], src[512], mnt[512];
	for (int pass = 0; pass < 8; pass++) {
		int any = 0;
		FILE* f = fopen("/proc/mounts", "r");
		if (!f)
			return 0;
		while (fgets(line, sizeof(line), f)) {
			if (sscanf(line, "%511s %511s", src, mnt) != 2 || strncmp(src, "/dev/", 5) || !_part_of(disk, src + 5))
				continue;
			/* /proc/mounts escapes spaces as \040 */
			char m[512];
			size_t k = 0;
			for (const char* s = mnt; *s && k < sizeof(m) - 1; s++) {
				if (s[0] == '\\' && s[1] >= '0' && s[1] <= '7' && s[2] && s[3]) {
					m[k++] = (char)((s[1] - '0') * 64 + (s[2] - '0') * 8 + (s[3] - '0'));
					s += 3;
				} else {
					m[k++] = *s;
				}
			}
			m[k] = 0;
			if (umount2(m, 0) && umount2(m, MNT_DETACH)) {
				gx_fmt(err, errn, "Could not unmount %s (%s): %s", src, m, strerror(errno));
				fclose(f);
				return -1;
			}
			any = 1;
		}
		fclose(f);
		if (!any)
			return 0;
	}
	return 0;
}

/*
 * one part of what goes to the drive: len bytes from fd (or zeros when fd
 * is -1). The image's first sector gets the store's partition first.
 */
typedef struct {
	int out;
	char* buf;
	uint64_t done, synced, total;
	_WriteCb cb;
	void* ctx;
	volatile int* cancel;
	const char* dev;
} _Pump;

static int _pump(_Pump* p, int fd, const char* what, uint64_t len, uint64_t store_off, uint64_t store_span,
				 char* err, size_t errn) {
	uint64_t left = len;
	while (left) {
		if (p->cancel && *p->cancel) {
			gx_fmt(err, errn, "Cancelled. The drive is only partly written.");
			return -1;
		}
		size_t want = left < COPY_CHUNK ? (size_t)left : COPY_CHUNK;
		ssize_t r;
		if (fd < 0) {
			memset(p->buf, 0, want);
			r = (ssize_t)want;
		} else {
			r = read(fd, p->buf, want);
			if (r <= 0) {
				gx_fmt(err, errn, "Reading %s failed: %s", what, r ? strerror(errno) : "short file");
				return -1;
			}
		}
		if (p->done == 0 && store_span) {
			if (r < 512 || gx_mbr_add_store((uint8_t*)p->buf, store_off, store_span)) {
				gx_fmt(err, errn, "%s has no free partition slot for the model.", what);
				return -1;
			}
		}
		for (ssize_t o = 0; o < r;) {
			ssize_t w = write(p->out, p->buf + o, (size_t)(r - o));
			if (w <= 0) {
				gx_fmt(err, errn, "Writing %s failed at %llu MB: %s", p->dev,
					   (unsigned long long)((p->done + o) >> 20), strerror(errno));
				return -1;
			}
			o += w;
		}
		p->done += (uint64_t)r;
		left -= (uint64_t)r;
		/* flush as we go so the progress is the card's, not the page cache's */
		if (p->done - p->synced >= (32u << 20)) {
			fdatasync(p->out);
			p->synced = p->done;
		}
		p->cb(p->ctx, p->done, p->total);
	}
	return 0;
}

/*
 * _write_parts -- the image, then (with a store) zeros up to the store's
 * offset and the store, into out. need receives the bytes the drive must
 * hold; the caller checks it before anything is written when devsize > 0.
 */
static int _write_parts(int out, uint64_t devsize, const char* img, const char* store, const char* dev, _WriteCb cb,
						void* ctx, volatile int* cancel, char* err, size_t errn) {
	int in = open(img, O_RDONLY | O_CLOEXEC);
	if (in < 0) {
		gx_fmt(err, errn, "Cannot open %s: %s", img, strerror(errno));
		return -1;
	}
	struct stat is;
	fstat(in, &is);
	uint64_t img_size = (uint64_t)is.st_size;
	int sin = -1;
	uint64_t store_size = 0, store_off = 0, store_span = 0;
	if (store && store[0]) {
		sin = open(store, O_RDONLY | O_CLOEXEC);
		if (sin < 0) {
			gx_fmt(err, errn, "Cannot open %s: %s", store, strerror(errno));
			close(in);
			return -1;
		}
		fstat(sin, &is);
		store_size = (uint64_t)is.st_size;
		gx_store_layout(img_size, store_size, &store_off, &store_span);
	}
	uint64_t total = sin >= 0 ? store_off + store_size : img_size;
	uint64_t need = sin >= 0 ? store_off + store_span : img_size;
	int rc = 0;
	if (devsize && devsize < need) {
		gx_fmt(err, errn, "Xeneva%s needs %llu MB; %s has %llu MB.", sin >= 0 ? " with the model" : "",
			   (unsigned long long)(need >> 20), dev, (unsigned long long)(devsize >> 20));
		rc = -1;
	}
	_Pump p = { out, malloc(COPY_CHUNK), 0, 0, total, cb, ctx, cancel, dev };
	if (!rc) {
		cb(ctx, 0, total);
		rc = _pump(&p, in, img, img_size, store_off, sin >= 0 ? store_span : 0, err, errn);
	}
	if (!rc && sin >= 0)
		rc = _pump(&p, -1, "padding", store_off - img_size, 0, 0, err, errn);
	if (!rc && sin >= 0)
		rc = _pump(&p, sin, store, store_size, 0, 0, err, errn);
	free(p.buf);
	close(in);
	if (sin >= 0)
		close(sin);
	return rc;
}

static int _write_raw(const char* img, const char* store, const char* dev, _WriteCb cb, void* ctx, volatile int* cancel,
					  char* err, size_t errn) {
	struct stat st;
	if (strncmp(dev, "/dev/", 5) || stat(dev, &st) || !S_ISBLK(st.st_mode)) {
		gx_fmt(err, errn, "%s is not a block device.", dev);
		return -1;
	}
	int sys = 0;
	const char* disk = dev + 5;
	_disk_mounted(disk, &sys);
	if (sys) {
		gx_fmt(err, errn, "%s holds the running system; refusing to write it.", dev);
		return -1;
	}
	if (_unmount_all(disk, err, errn))
		return -1;
	/* O_EXCL on a block device: fails while anything still has it mounted */
	int out = open(dev, O_WRONLY | O_EXCL | O_CLOEXEC);
	if (out < 0) {
		gx_fmt(err, errn, "Cannot open %s for writing: %s", dev, strerror(errno));
		return -1;
	}
	uint64_t devsize = 0;
	if (ioctl(out, BLKGETSIZE64, &devsize))
		devsize = 0;
	int rc = _write_parts(out, devsize, img, store, dev, cb, ctx, cancel, err, errn);
	if (!rc && fsync(out)) {
		gx_fmt(err, errn, "Flushing %s failed: %s", dev, strerror(errno));
		rc = -1;
	}
	if (!rc)
		ioctl(out, BLKRRPART); /* let the kernel see the new partition table */
	close(out);
	return rc;
}

static void _cb_progress(void* ctx, uint64_t done, uint64_t total) {
	GxProgress* p = (GxProgress*)ctx;
	p->total = total;
	p->done = done;
}

static void _cb_print(void* ctx, uint64_t done, uint64_t total) {
	(void)ctx;
	printf("P %llu %llu\n", (unsigned long long)done, (unsigned long long)total);
	fflush(stdout);
}

/* pkexec getxeneva --gx-write IMAGE DEVICE [STORE] */
int plat_helper_main(int argc, char** argv) {
	char err[512] = "";
	if (argc < 4) {
		printf("E usage: --gx-write IMAGE DEVICE [STORE]\n");
		return 2;
	}
	if (_write_raw(argv[2], argc > 4 ? argv[4] : NULL, argv[3], _cb_print, NULL, NULL, err, sizeof(err))) {
		printf("E %s\n", err);
		fflush(stdout);
		return 1;
	}
	printf("OK\n");
	fflush(stdout);
	return 0;
}

int plat_write_image(const char* img, const char* store, const GxDrive* d, GxProgress* prog, char* err, size_t errn) {
	if (geteuid() == 0)
		return _write_raw(img, store, d->path, _cb_progress, prog, &prog->cancel, err, errn);

	char exe[PATH_MAX];
	ssize_t l = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
	if (l <= 0) {
		gx_fmt(err, errn, "Cannot find the installer binary.");
		return -1;
	}
	exe[l] = 0;
	if (!plat_have_program("pkexec")) {
		gx_fmt(err, errn, "Writing a drive needs root and pkexec is not installed. Run: sudo %s", exe);
		return -1;
	}
	int fds[2];
	if (pipe(fds)) {
		gx_fmt(err, errn, "pipe: %s", strerror(errno));
		return -1;
	}
	pid_t pid = fork();
	if (pid < 0) {
		gx_fmt(err, errn, "fork: %s", strerror(errno));
		return -1;
	}
	if (pid == 0) {
		dup2(fds[1], 1);
		close(fds[0]);
		close(fds[1]);
		if (store && store[0])
			execlp("pkexec", "pkexec", exe, "--gx-write", img, d->path, store, (char*)NULL);
		else
			execlp("pkexec", "pkexec", exe, "--gx-write", img, d->path, (char*)NULL);
		_exit(127);
	}
	close(fds[1]);
	FILE* f = fdopen(fds[0], "r");
	char line[640];
	int ok = 0, cancelled = 0;
	err[0] = 0;
	/* the helper reports at least every 4 MB; poll so Cancel is quick */
	for (;;) {
		if (prog->cancel) {
			/* closing the pipe makes the helper's next report fail (SIGPIPE) */
			cancelled = 1;
			break;
		}
		fd_set rf;
		FD_ZERO(&rf);
		FD_SET(fds[0], &rf);
		struct timeval tv = { 0, 200000 };
		if (select(fds[0] + 1, &rf, NULL, NULL, &tv) <= 0)
			continue;
		if (!fgets(line, sizeof(line), f))
			break;
		unsigned long long a, b;
		if (sscanf(line, "P %llu %llu", &a, &b) == 2) {
			prog->total = b;
			prog->done = a;
		} else if (!strncmp(line, "OK", 2)) {
			ok = 1;
		} else if (!strncmp(line, "E ", 2)) {
			gx_strcpy(err, errn, line + 2);
			size_t k = strlen(err);
			if (k && err[k - 1] == '\n')
				err[k - 1] = 0;
		}
	}
	fclose(f);
	int status = 0;
	waitpid(pid, &status, 0);
	if (cancelled) {
		gx_fmt(err, errn, "Cancelled. The drive is only partly written.");
		return -1;
	}
	if (ok)
		return 0;
	if (!err[0]) {
		int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		if (code == 126 || code == 127)
			gx_fmt(err, errn, "Permission to write %s was not granted.", d->path);
		else
			gx_fmt(err, errn, "The writer stopped unexpectedly (exit %d).", code);
	}
	return -1;
}

/* ------------------------------------------------------------------ main */

static void _cb_quiet(void* ctx, uint64_t done, uint64_t total) {
	(void)ctx;
	(void)done;
	(void)total;
}

int main(int argc, char** argv) {
	if (argc > 1 && !strcmp(argv[1], "--gx-write"))
		return plat_helper_main(argc, argv);
	/* --gx-compose IMAGE STORE OUT: what a drive install writes, into a
	 * file (for checking the layout without a card) */
	if (argc > 4 && !strcmp(argv[1], "--gx-compose")) {
		char err[512] = "";
		int out = open(argv[4], O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		if (out < 0 || _write_parts(out, 0, argv[2], argv[3], argv[4], _cb_quiet, NULL, NULL, err, sizeof(err))) {
			fprintf(stderr, "failed: %s\n", out < 0 ? strerror(errno) : err);
			return 1;
		}
		close(out);
		return 0;
	}
	signal(SIGPIPE, SIG_IGN);
	return gx_main(argc, argv);
}
