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
 * ndkdemo -- an Android NDK program with a XenevaOS desktop window.
 *
 * Dynamically linked against Android's own bionic (loaded by Android's
 * /system/bin/linker64 from the system image), running on the XenevaOS
 * kernel's Linux layer, drawing with plain C into a DeodhaiXR window
 * (Android/xewin). Text is Roboto through stb_truetype; the title bar,
 * close button and dragging are the program's own.
 *
 *   ndkdemo.elf [--frames N]     (N frames, then exit: for tests)
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/utsname.h>
#include <sys/sysinfo.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#include "xewin.h"

#define W 560
#define H 380
#define TITLE_H 34

#define C_TITLE	 0xFF202124u
#define C_ACCENT 0xFF3DDC84u /* green */
#define C_TEXT	 0xFF202124u
#define C_MUTED	 0xFF5F6368u
#define C_WHITE	 0xFFFFFFFFu

static uint32_t* fb;

/* ---- pixels ---- */

static uint32_t blend(uint32_t dst, uint32_t src, int a) {
	if (a <= 0)
		return dst;
	if (a >= 255)
		return src | 0xFF000000u;
	uint32_t r = (((src >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * (255 - a)) / 255;
	uint32_t g = (((src >> 8) & 0xFF) * a + ((dst >> 8) & 0xFF) * (255 - a)) / 255;
	uint32_t b = ((src & 0xFF) * a + (dst & 0xFF) * (255 - a)) / 255;
	return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void fill(int x, int y, int w, int h, uint32_t c) {
	for (int j = y < 0 ? 0 : y; j < y + h && j < H; j++)
		for (int i = x < 0 ? 0 : x; i < x + w && i < W; i++)
			fb[j * W + i] = c;
}

static uint32_t mix(uint32_t a, uint32_t b, float t) {
	return blend(a, b, (int)(t * 255.0f));
}

/* the content's background: a soft vertical gradient */
static uint32_t backdrop(int x, int y) {
	(void)x;
	return mix(0xFFF8F9FAu, 0xFFE6F4EAu, (float)(y - TITLE_H) / (float)(H - TITLE_H));
}

static void clear_bg(int x, int y, int w, int h) {
	for (int j = y; j < y + h && j < H; j++)
		for (int i = x; i < x + w && i < W; i++)
			fb[j * W + i] = backdrop(i, j);
}

/* an antialiased disc, a of 255 opacity */
static void disc(float cx, float cy, float r, uint32_t c, int a) {
	int x0 = (int)(cx - r - 1), x1 = (int)(cx + r + 1), y0 = (int)(cy - r - 1), y1 = (int)(cy + r + 1);
	for (int y = y0; y <= y1; y++) {
		if (y < TITLE_H || y >= H)
			continue;
		for (int x = x0; x <= x1; x++) {
			if (x < 0 || x >= W)
				continue;
			float d = sqrtf((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));
			float cov = r - d + 0.5f;
			if (cov <= 0)
				continue;
			if (cov > 1)
				cov = 1;
			fb[y * W + x] = blend(fb[y * W + x], c, (int)(cov * a));
		}
	}
}

static void ring(float cx, float cy, float r, float width, uint32_t c, int a) {
	int x0 = (int)(cx - r - width), x1 = (int)(cx + r + width), y0 = (int)(cy - r - width),
		y1 = (int)(cy + r + width);
	for (int y = y0; y <= y1; y++) {
		if (y < TITLE_H || y >= H)
			continue;
		for (int x = x0; x <= x1; x++) {
			if (x < 0 || x >= W)
				continue;
			float d = sqrtf((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));
			float cov = width / 2 - fabsf(d - r) + 0.5f;
			if (cov <= 0)
				continue;
			if (cov > 1)
				cov = 1;
			fb[y * W + x] = blend(fb[y * W + x], c, (int)(cov * a));
		}
	}
}

/* ---- text ---- */

typedef struct {
	stbtt_bakedchar cd[96];
	unsigned char* bmp;
	int bw, bh;
	float px;
} Font;

static int font_bake(Font* f, const unsigned char* ttf, float px) {
	f->bw = 512;
	f->bh = 256;
	f->px = px;
	f->bmp = (unsigned char*)calloc(1, (size_t)(f->bw * f->bh));
	return f->bmp && stbtt_BakeFontBitmap(ttf, 0, px, f->bmp, f->bw, f->bh, 32, 96, f->cd) > 0;
}

/* text with its baseline at y; the end x */
static float text(Font* f, float x, float y, const char* s, uint32_t c) {
	for (; *s; s++) {
		if (*s < 32 || *s >= 128)
			continue;
		stbtt_aligned_quad q;
		stbtt_GetBakedQuad(f->cd, f->bw, f->bh, *s - 32, &x, &y, &q, 1);
		int gx = (int)q.x0, gy = (int)q.y0;
		int sw = (int)((q.s1 - q.s0) * f->bw + 0.5f), sh = (int)((q.t1 - q.t0) * f->bh + 0.5f);
		int sx = (int)(q.s0 * f->bw + 0.5f), sy = (int)(q.t0 * f->bh + 0.5f);
		for (int j = 0; j < sh; j++)
			for (int i = 0; i < sw; i++) {
				int px = gx + i, py = gy + j;
				if (px < 0 || py < 0 || px >= W || py >= H)
					continue;
				int a = f->bmp[(sy + j) * f->bw + sx + i];
				if (a)
					fb[py * W + px] = blend(fb[py * W + px], c, a);
			}
	}
	return x;
}

static unsigned char* read_file(const char* path) {
	FILE* fp = fopen(path, "rb");
	if (!fp)
		return NULL;
	fseek(fp, 0, SEEK_END);
	long n = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	unsigned char* b = (unsigned char*)malloc((size_t)n);
	if (b && fread(b, 1, (size_t)n, fp) != (size_t)n) {
		free(b);
		b = NULL;
	}
	fclose(fp);
	return b;
}

/* ---- the window's parts ---- */

static Font f_title, f_big, f_body;
static int clicks, last_key = -1, close_hover;
static char sysline[3][96];

#define CLOSE_X (W - 24)
#define CLOSE_Y (TITLE_H / 2)

static void draw_title(void) {
	fill(0, 0, W, TITLE_H - 3, C_TITLE);
	fill(0, TITLE_H - 3, W, 3, C_ACCENT);
	/* a small green dot, then the title */
	for (int y = 9; y < 25; y++)
		for (int x = 12; x < 28; x++) {
			float d = sqrtf((x + 0.5f - 20) * (x + 0.5f - 20) + (y + 0.5f - 17) * (y + 0.5f - 17));
			float cov = 6.5f - d + 0.5f;
			if (cov > 0)
				fb[y * W + x] = blend(fb[y * W + x], C_ACCENT, (int)((cov > 1 ? 1 : cov) * 255));
		}
	text(&f_title, 36, 22, "Android NDK app on XenevaOS", C_WHITE);
	/* the close button */
	uint32_t cc = close_hover ? 0xFFE5484Du : 0xFF5F6368u;
	for (int y = 0; y < TITLE_H - 3; y++)
		for (int x = CLOSE_X - 12; x < CLOSE_X + 12; x++) {
			float d = sqrtf((x + 0.5f - CLOSE_X) * (x + 0.5f - CLOSE_X) + (y + 0.5f - CLOSE_Y) * (y + 0.5f - CLOSE_Y));
			float cov = 9.0f - d + 0.5f;
			if (cov > 0)
				fb[y * W + x] = blend(fb[y * W + x], cc, (int)((cov > 1 ? 1 : cov) * 255));
		}
	for (int k = -4; k <= 4; k++) {
		fb[(CLOSE_Y + k) * W + CLOSE_X + k] = C_WHITE;
		fb[(CLOSE_Y + k) * W + CLOSE_X - k] = C_WHITE;
	}
}

#define INFO_X 24
#define ANIM_X 360
#define ANIM_Y (TITLE_H + 40)
#define ANIM_S 176
#define STATUS_Y (H - 44)

static void draw_info(void) {
	clear_bg(0, TITLE_H, ANIM_X - 4, STATUS_Y - TITLE_H);
	text(&f_big, INFO_X, TITLE_H + 62, "Hello from bionic!", C_TEXT);
	text(&f_body, INFO_X, TITLE_H + 98, "An Android NDK program, loaded by", C_MUTED);
	text(&f_body, INFO_X, TITLE_H + 120, "Android's linker64 with the system", C_MUTED);
	text(&f_body, INFO_X, TITLE_H + 142, "image's libc, drawing into a", C_MUTED);
	text(&f_body, INFO_X, TITLE_H + 164, "XenevaOS window.", C_MUTED);
	for (int i = 0; i < 3; i++)
		text(&f_body, INFO_X, TITLE_H + 204 + 22 * i, sysline[i], C_TEXT);
}

static void draw_status(int fps) {
	clear_bg(0, STATUS_Y, W, H - STATUS_Y);
	fill(INFO_X, STATUS_Y, W - 2 * INFO_X, 1, 0xFFDADCE0u);
	char s[128];
	if (last_key >= 0)
		snprintf(s, sizeof s, "clicks %d    last key %d    %d fps", clicks, last_key, fps);
	else
		snprintf(s, sizeof s, "clicks %d    press a key, click anywhere    %d fps", clicks, fps);
	text(&f_body, INFO_X, STATUS_Y + 28, s, C_MUTED);
}

/* the animation: orbiting dots around a pulsing centre, and click ripples */
typedef struct {
	float x, y, t;
} Ripple;
static Ripple ripples[8];

static void draw_anim(float t) {
	clear_bg(ANIM_X, ANIM_Y, ANIM_S, ANIM_S);
	float cx = ANIM_X + ANIM_S / 2.0f, cy = ANIM_Y + ANIM_S / 2.0f;
	ring(cx, cy, 70, 2, 0xFFDADCE0u, 255);
	disc(cx, cy, 22 + 4 * sinf(t * 3), C_ACCENT, 255);
	for (int i = 0; i < 8; i++) {
		float a = t * 1.6f + i * (6.2831853f / 8);
		float r = 70;
		uint32_t col = (i & 1) ? 0xFF4285F4u : 0xFF3DDC84u;
		disc(cx + r * cosf(a), cy + r * sinf(a), 7 - (i % 3), col, 230);
	}
}

static void draw_ripples(float dt) {
	for (int i = 0; i < 8; i++) {
		Ripple* r = &ripples[i];
		if (r->t <= 0)
			continue;
		r->t -= dt;
		float age = 1.0f - r->t;
		ring(r->x, r->y, 6 + 50 * age, 3, C_ACCENT, (int)(200 * (r->t > 0 ? r->t : 0)));
	}
}

static double now_s(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(int argc, char** argv) {
	long max_frames = -1;
	for (int i = 1; i < argc; i++)
		if (!strcmp(argv[i], "--frames") && i + 1 < argc)
			max_frames = atol(argv[++i]);
	setvbuf(stdout, NULL, _IONBF, 0);

	unsigned char* ttf = read_file("/RoLight.ttf");
	if (!ttf)
		ttf = read_file("/calibri.ttf");
	if (!ttf || !font_bake(&f_title, ttf, 17) || !font_bake(&f_big, ttf, 34) || !font_bake(&f_body, ttf, 19)) {
		printf("[ndkdemo] no font\n");
		return 1;
	}

	struct utsname u;
	uname(&u);
	struct sysinfo si;
	sysinfo(&si);
	snprintf(sysline[0], sizeof sysline[0], "%s %s on %s", u.sysname, u.release, u.machine);
	snprintf(sysline[1], sizeof sysline[1], "pid %d,  %ld CPUs,  %lu MiB memory", (int)getpid(),
			 sysconf(_SC_NPROCESSORS_ONLN), (unsigned long)(si.totalram / (1024 * 1024)));
	snprintf(sysline[2], sizeof sysline[2], "API level %d bionic", __ANDROID_API__);

	xewin_t* win = xewin_create("Android NDK app", 160, 120, W, H);
	if (!win) {
		printf("[ndkdemo] no window: is the desktop running?\n");
		return 1;
	}
	fb = xewin_pixels(win);
	printf("[ndkdemo] window %dx%d, buffer %p\n", W, H, (void*)fb);

	clear_bg(0, TITLE_H, W, H - TITLE_H);
	draw_title();
	draw_info();
	draw_status(0);
	draw_anim(0);
	xewin_update(win, 0, 0, W, H);

	int dragging = 0, drag_dx = 0, drag_dy = 0, last_buttons = 0;
	double t0 = now_s(), last = t0, fps_t = t0;
	int frames = 0, fps = 0;
	long frame_no = 0;
	while (1) {
		xewin_event_t ev;
		int need_status = 0, need_title = 0;
		while (xewin_poll(win, &ev)) {
			if (ev.type == XEWIN_EVENT_CLOSED)
				goto out;
			if (ev.type == XEWIN_EVENT_KEY) {
				last_key = ev.key;
				need_status = 1;
			} else if (ev.type == XEWIN_EVENT_MOUSE) {
				int down = ev.buttons & 1, pressed = down && !(last_buttons & 1);
				int on_close = (ev.x - CLOSE_X) * (ev.x - CLOSE_X) + (ev.y - CLOSE_Y) * (ev.y - CLOSE_Y) <= 100;
				if (on_close != close_hover) {
					close_hover = on_close;
					need_title = 1;
				}
				if (pressed && on_close) {
					xewin_close(win);
					printf("[ndkdemo] closed\n");
					return 0;
				}
				if (pressed && ev.y < TITLE_H) {
					dragging = 1;
					drag_dx = ev.x;
					drag_dy = ev.y;
				} else if (pressed) {
					clicks++;
					need_status = 1;
					for (int i = 0; i < 8; i++)
						if (ripples[i].t <= 0) {
							ripples[i] = (Ripple){(float)ev.x, (float)ev.y, 1.0f};
							break;
						}
				}
				if (dragging && down) {
					int wx, wy;
					xewin_position(win, &wx, &wy);
					xewin_move(win, wx + ev.x - drag_dx, wy + ev.y - drag_dy);
				}
				if (!down)
					dragging = 0;
				last_buttons = ev.buttons;
			} else if (ev.type == XEWIN_EVENT_LEAVE && close_hover) {
				close_hover = 0;
				need_title = 1;
			}
		}

		double t = now_s();
		float dt = (float)(t - last);
		last = t;
		frames++;
		if (t - fps_t >= 1.0) {
			fps = frames;
			frames = 0;
			fps_t = t;
			need_status = 1;
		}

		/* the moving parts: redrawn, and only their rectangles sent */
		int any_ripple = 0;
		for (int i = 0; i < 8; i++)
			any_ripple |= ripples[i].t > 0;
		if (any_ripple) {
			clear_bg(0, TITLE_H, W, STATUS_Y - TITLE_H);
			draw_info();
		}
		draw_anim((float)(t - t0));
		if (any_ripple) {
			draw_ripples(dt * 1.5f);
			xewin_update(win, 0, TITLE_H, W, STATUS_Y - TITLE_H);
		} else {
			xewin_update(win, ANIM_X, ANIM_Y, ANIM_S, ANIM_S);
		}
		if (need_status) {
			draw_status(fps);
			xewin_update(win, 0, STATUS_Y, W, H - STATUS_Y);
		}
		if (need_title) {
			draw_title();
			xewin_update(win, 0, 0, W, TITLE_H);
		}
		if (max_frames >= 0 && ++frame_no >= max_frames)
			break;
		struct timespec ts = {0, 33 * 1000000L};
		nanosleep(&ts, NULL);
	}
out:
	xewin_close(win);
	printf("[ndkdemo] done\n");
	return 0;
}
