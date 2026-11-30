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
 * canvas.c -- software drawing in the Gamusa language of XELnch and
 * Namdapha: cotton ground, paper cards, red/muga accents and the woven
 * phul + lozenge band of a gamusa's end.
 */

#include "gx.h"
#include <stdlib.h>
#include <string.h>

#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_THREAD_LOCALS
#define STBI_NO_SIMD
#define STBI_ASSERT(x) ((void)0)
#define STB_IMAGE_IMPLEMENTATION
#include "../third_party/stb_image.h"

/* phul (flower) 9x9 and lozenge 7x7 -- Process/XELnch/gamusa.cpp */
static const uint16_t _phul[9] = { 0x010, 0x038, 0x092, 0x0D6, 0x1FF, 0x0D6, 0x092, 0x038, 0x010 };
static const uint16_t _lozenge[7] = { 0x08, 0x14, 0x22, 0x49, 0x22, 0x14, 0x08 };

void gx_clip(GxCanvas* c, int x, int y, int w, int h) {
	c->cx0 = x < 0 ? 0 : x;
	c->cy0 = y < 0 ? 0 : y;
	c->cx1 = x + w > c->w ? c->w : x + w;
	c->cy1 = y + h > c->h ? c->h : y + h;
}

void gx_unclip(GxCanvas* c) {
	c->cx0 = c->cy0 = 0;
	c->cx1 = c->w;
	c->cy1 = c->h;
}

uint32_t gx_blend(uint32_t dst, uint32_t src, uint32_t a) {
	if (a >= 255)
		return src | 0xFF000000u;
	if (a == 0)
		return dst | 0xFF000000u;
	uint32_t ia = 255 - a;
	uint32_t r = ((src >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * ia;
	uint32_t g = ((src >> 8) & 0xFF) * a + ((dst >> 8) & 0xFF) * ia;
	uint32_t b = (src & 0xFF) * a + (dst & 0xFF) * ia;
	r = (r + 1 + (r >> 8)) >> 8;
	g = (g + 1 + (g >> 8)) >> 8;
	b = (b + 1 + (b >> 8)) >> 8;
	return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static int _clipr(GxCanvas* c, int* x, int* y, int* w, int* h) {
	int x0 = *x, y0 = *y, x1 = *x + *w, y1 = *y + *h;
	if (x0 < c->cx0)
		x0 = c->cx0;
	if (y0 < c->cy0)
		y0 = c->cy0;
	if (x1 > c->cx1)
		x1 = c->cx1;
	if (y1 > c->cy1)
		y1 = c->cy1;
	if (x1 <= x0 || y1 <= y0)
		return 0;
	*x = x0;
	*y = y0;
	*w = x1 - x0;
	*h = y1 - y0;
	return 1;
}

void gx_fill(GxCanvas* c, int x, int y, int w, int h, uint32_t col) {
	if (!_clipr(c, &x, &y, &w, &h))
		return;
	uint32_t* row = c->px + (size_t)y * c->w + x;
	for (int j = 0; j < h; j++, row += c->w)
		for (int i = 0; i < w; i++)
			row[i] = col;
}

void gx_fill_a(GxCanvas* c, int x, int y, int w, int h, uint32_t col, uint32_t a) {
	if (a >= 255) {
		gx_fill(c, x, y, w, h, col);
		return;
	}
	if (!a || !_clipr(c, &x, &y, &w, &h))
		return;
	uint32_t* row = c->px + (size_t)y * c->w + x;
	for (int j = 0; j < h; j++, row += c->w)
		for (int i = 0; i < w; i++)
			row[i] = gx_blend(row[i], col, a);
}

void gx_frame(GxCanvas* c, int x, int y, int w, int h, int t, uint32_t col) {
	gx_fill(c, x, y, w, t, col);
	gx_fill(c, x, y + h - t, w, t, col);
	gx_fill(c, x, y + t, t, h - 2 * t, col);
	gx_fill(c, x + w - t, y + t, t, h - 2 * t, col);
}

/*
 * coverage of pixel (px,py) by the circle of radius r centred at (ox,oy),
 * 0..255, from 4x4 supersampling (sample at px + (sx + 0.5) / 4)
 */
static uint32_t _corner_cov(int px, int py, int ox, int oy, int r) {
	int in = 0;
	long lim = (long)(8 * r) * (8 * r);
	for (int sy = 0; sy < 4; sy++)
		for (int sx = 0; sx < 4; sx++) {
			long dx = (long)(px - ox) * 8 + 2 * sx + 1;
			long dy = (long)(py - oy) * 8 + 2 * sy + 1;
			if (dx * dx + dy * dy <= lim)
				in++;
		}
	return (uint32_t)(in * 255 / 16);
}

/* rounded rectangle, antialiased corners, alpha 0..255 */
static void gx_round_a(GxCanvas* c, int x, int y, int w, int h, int r, uint32_t col, uint32_t alpha) {
	if (w <= 0 || h <= 0)
		return;
	if (r * 2 > w)
		r = w / 2;
	if (r * 2 > h)
		r = h / 2;
	if (r <= 0) {
		gx_fill_a(c, x, y, w, h, col, alpha);
		return;
	}
	gx_fill_a(c, x, y + r, w, h - 2 * r, col, alpha);
	gx_fill_a(c, x + r, y, w - 2 * r, r, col, alpha);
	gx_fill_a(c, x + r, y + h - r, w - 2 * r, r, col, alpha);
	for (int j = 0; j < r; j++) {
		for (int i = 0; i < r; i++) {
			uint32_t a = _corner_cov(i, j, r, r, r) * alpha / 255;
			if (!a)
				continue;
			int pts[4][2] = { { x + i, y + j }, { x + w - 1 - i, y + j }, { x + i, y + h - 1 - j }, { x + w - 1 - i, y + h - 1 - j } };
			for (int k = 0; k < 4; k++) {
				int px = pts[k][0], py = pts[k][1];
				if (px < c->cx0 || px >= c->cx1 || py < c->cy0 || py >= c->cy1)
					continue;
				uint32_t* d = c->px + (size_t)py * c->w + px;
				*d = gx_blend(*d, col, a);
			}
		}
	}
}

void gx_round(GxCanvas* c, int x, int y, int w, int h, int r, uint32_t col) {
	gx_round_a(c, x, y, w, h, r, col, 255);
}

void gx_round_frame(GxCanvas* c, int x, int y, int w, int h, int r, uint32_t fill, uint32_t edge) {
	gx_round(c, x, y, w, h, r, edge);
	gx_round(c, x + 1, y + 1, w - 2, h - 2, r > 1 ? r - 1 : 0, fill);
}

/* soft drop shadow under a card: widening, fading rings of warm grey */
void gx_shadow(GxCanvas* c, int x, int y, int w, int h, int r) {
	static const uint32_t a[4] = { 10, 16, 24, 34 };
	for (int i = 4; i >= 1; i--)
		gx_round_a(c, x - i + 1, y - i + 3, w + 2 * i - 2, h + 2 * i - 2, r + i, 0xFF5A4A3Au, a[4 - i]);
}

void gx_lozenge(GxCanvas* c, int cx, int cy, int r, uint32_t col) {
	for (int dy = -r; dy <= r; dy++) {
		int hw = r - (dy < 0 ? -dy : dy);
		gx_fill(c, cx - hw, cy + dy, 2 * hw + 1, 1, col);
	}
}

void gx_disc(GxCanvas* c, int cx, int cy, int r, uint32_t col) {
	gx_round(c, cx - r, cy - r, 2 * r, 2 * r, r, col);
}

/* a tick mark, s px square */
void gx_check(GxCanvas* c, int x, int y, int s, uint32_t col) {
	int t = s / 6 > 1 ? s / 6 : 2;
	for (int i = 0; i < s / 3; i++)
		gx_fill(c, x + i, y + s / 2 + i - t / 2, t, t, col);
	for (int i = 0; i < (s * 2) / 3; i++)
		gx_fill(c, x + s / 3 + i - 1, y + s / 2 + s / 3 - i - t / 2 - 1, t, t, col);
}

static void _motif(GxCanvas* c, const uint16_t* rows, int n, int x, int y, int s, uint32_t col) {
	for (int r = 0; r < n; r++) {
		uint16_t bits = rows[r];
		int cx = 0;
		while (cx < n) {
			if (bits & (1u << (n - 1 - cx))) {
				int start = cx;
				while (cx < n && (bits & (1u << (n - 1 - cx))))
					cx++;
				gx_fill(c, x + start * s, y + r * s, (cx - start) * s, s, col);
			} else {
				cx++;
			}
		}
	}
}

/*
 * gx_phul_band -- the woven end of a gamusa: phul and lozenge alternating
 * on a 2px weave grid between two threads. 26px tall.
 */
void gx_phul_band(GxCanvas* c, int x, int y, int w, uint32_t bg, uint32_t fg, uint32_t line) {
	const int s = 2;
	const int unit = 21 * s;
	gx_fill(c, x, y, w, 26, bg);
	gx_fill(c, x, y, w, 1, line);
	gx_fill(c, x, y + 25, w, 1, line);
	int count = w / unit;
	if (count <= 0)
		return;
	int ox = x + (w - count * unit) / 2;
	for (int i = 0; i < count; i++) {
		int px = ox + i * unit;
		_motif(c, _phul, 9, px, y + 4, s, fg);
		_motif(c, _lozenge, 7, px + 11 * s, y + 6, s, fg);
	}
}

/* the plain-stripe end: three threads of different weight, 11px */
void gx_pari(GxCanvas* c, int x, int y, int w) {
	gx_fill(c, x, y, w, 2, GX_WEAVE_LINE);
	gx_fill(c, x, y + 4, w, 4, GX_WEAVE);
	gx_fill(c, x, y + 10, w, 1, GX_WEAVE_LINE);
}

void gx_blit(GxCanvas* c, const GxImage* img, int x, int y, uint32_t a) {
	if (!img || !img->px)
		return;
	int sx = 0, sy = 0, w = img->w, h = img->h;
	int x0 = x, y0 = y;
	if (!_clipr(c, &x, &y, &w, &h))
		return;
	sx = x - x0;
	sy = y - y0;
	for (int j = 0; j < h; j++) {
		uint32_t* d = c->px + (size_t)(y + j) * c->w + x;
		const uint32_t* s = img->px + (size_t)(sy + j) * img->w + sx;
		if (a >= 255)
			memcpy(d, s, (size_t)w * 4);
		else
			for (int i = 0; i < w; i++)
				d[i] = gx_blend(d[i], s[i], a);
	}
}

/*
 * gx_image_load -- decode and scale to exactly w x h, cropping the
 * longer side so the picture keeps its aspect (CSS "cover"). Area
 * averaging, so a 1920 wide screenshot shrinks without aliasing.
 */
int gx_image_load(GxImage* out, const unsigned char* data, size_t len, int w, int h) {
	int iw, ih, n;
	memset(out, 0, sizeof(*out));
	unsigned char* rgb = stbi_load_from_memory(data, (int)len, &iw, &ih, &n, 3);
	if (!rgb)
		return -1;
	/* source window with the target aspect */
	double ta = (double)w / h, ia = (double)iw / ih;
	double cw = iw, ch = ih, ox = 0, oy = 0;
	if (ia > ta) {
		cw = ih * ta;
		ox = (iw - cw) / 2;
	} else {
		ch = iw / ta;
		oy = (ih - ch) / 2;
	}
	out->px = (uint32_t*)malloc((size_t)w * h * 4);
	if (!out->px) {
		stbi_image_free(rgb);
		return -1;
	}
	out->w = w;
	out->h = h;
	double fx = cw / w, fy = ch / h;
	for (int y = 0; y < h; y++) {
		int y0 = (int)(oy + y * fy), y1 = (int)(oy + (y + 1) * fy);
		if (y1 <= y0)
			y1 = y0 + 1;
		if (y1 > ih)
			y1 = ih;
		for (int x = 0; x < w; x++) {
			int x0 = (int)(ox + x * fx), x1 = (int)(ox + (x + 1) * fx);
			if (x1 <= x0)
				x1 = x0 + 1;
			if (x1 > iw)
				x1 = iw;
			uint32_t r = 0, g = 0, b = 0, cnt = 0;
			for (int yy = y0; yy < y1; yy++) {
				const unsigned char* p = rgb + ((size_t)yy * iw + x0) * 3;
				for (int xx = x0; xx < x1; xx++, p += 3) {
					r += p[0];
					g += p[1];
					b += p[2];
					cnt++;
				}
			}
			if (!cnt)
				cnt = 1;
			out->px[(size_t)y * w + x] = 0xFF000000u | ((r / cnt) << 16) | ((g / cnt) << 8) | (b / cnt);
		}
	}
	stbi_image_free(rgb);
	return 0;
}

void gx_image_free(GxImage* img) {
	free(img->px);
	img->px = NULL;
}

/* ------------------------------------------------------------ strings */

void gx_vfmt(char* out, size_t n, const char* f, va_list ap) {
	if (!n)
		return;
#ifdef _WIN32
	extern int _vsnprintf(char*, size_t, const char*, va_list);
	int r = _vsnprintf(out, n - 1, f, ap);
	if (r < 0 || (size_t)r >= n - 1)
		out[n - 1] = 0;
#else
	extern int vsnprintf(char*, size_t, const char*, va_list);
	vsnprintf(out, n, f, ap);
#endif
}

void gx_fmt(char* out, size_t n, const char* f, ...) {
	va_list ap;
	va_start(ap, f);
	gx_vfmt(out, n, f, ap);
	va_end(ap);
}

void gx_strcpy(char* dst, size_t n, const char* src) {
	if (!n)
		return;
	size_t l = strlen(src);
	if (l >= n)
		l = n - 1;
	memcpy(dst, src, l);
	dst[l] = 0;
}

void gx_size_str(char* out, size_t n, uint64_t b) {
	if (b >= 1000ull * 1000 * 1000)
		gx_fmt(out, n, "%.1f GB", b / 1e9);
	else if (b >= 1000ull * 1000)
		gx_fmt(out, n, "%.0f MB", b / 1e6);
	else
		gx_fmt(out, n, "%.0f KB", b / 1e3);
}
