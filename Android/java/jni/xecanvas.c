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
 * libxecanvas -- the native side of xeneva.graphics (Window, Canvas): Java
 * programs on ART drawing into a XenevaOS desktop window.
 *
 * A Window is a DeodhaiXR window opened through Android/xewin; a Canvas
 * draws into its pixel buffer (32-bit 0xAARRGGBB, alpha blended), with
 * text from Roboto through stb_truetype. Java decides what to draw, the
 * pixels are filled here.
 */

#include <jni.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"
#include "xewin.h"

typedef struct {
	float px;
	stbtt_bakedchar cd[96];
	unsigned char* bmp;
	int bw, bh;
} Font;

typedef struct {
	xewin_t* win;
	uint32_t* fb;
	int w, h;
	Font fonts[8];
	int nfonts;
} XC;

static unsigned char* ttf;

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

/* a baked font of size px (made once per size) */
static Font* font_of(XC* c, float px) {
	for (int i = 0; i < c->nfonts; i++)
		if (c->fonts[i].px == px)
			return &c->fonts[i];
	if (!ttf) {
		ttf = read_file("/RoLight.ttf");
		if (!ttf)
			ttf = read_file("/calibri.ttf");
		if (!ttf)
			return NULL;
	}
	Font* f = &c->fonts[c->nfonts < 8 ? c->nfonts++ : 7];
	f->px = px;
	f->bw = 512;
	f->bh = px > 30 ? 512 : 256;
	free(f->bmp);
	f->bmp = (unsigned char*)calloc(1, (size_t)(f->bw * f->bh));
	stbtt_BakeFontBitmap(ttf, 0, px, f->bmp, f->bw, f->bh, 32, 96, f->cd);
	return f;
}

static inline uint32_t blend(uint32_t dst, uint32_t src, int a) {
	if (a <= 0)
		return dst;
	if (a >= 255)
		return src | 0xFF000000u;
	uint32_t r = (((src >> 16) & 0xFF) * a + ((dst >> 16) & 0xFF) * (255 - a)) / 255;
	uint32_t g = (((src >> 8) & 0xFF) * a + ((dst >> 8) & 0xFF) * (255 - a)) / 255;
	uint32_t b = ((src & 0xFF) * a + (dst & 0xFF) * (255 - a)) / 255;
	return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static inline void plot(XC* c, int x, int y, uint32_t argb, int cov) {
	if (x < 0 || y < 0 || x >= c->w || y >= c->h)
		return;
	int a = ((argb >> 24) & 0xFF) * cov / 255;
	c->fb[y * c->w + x] = blend(c->fb[y * c->w + x], argb, a);
}

#define XC_OF(h) ((XC*)(intptr_t)(h))

JNIEXPORT jlong JNICALL Java_xeneva_graphics_Window_nOpen(JNIEnv* env, jclass cls, jstring title, jint x,
														   jint y, jint w, jint h) {
	(void)cls;
	const char* t = (*env)->GetStringUTFChars(env, title, NULL);
	xewin_t* win = xewin_create(t, x, y, w, h);
	(*env)->ReleaseStringUTFChars(env, title, t);
	if (!win)
		return 0;
	XC* c = (XC*)calloc(1, sizeof(XC));
	c->win = win;
	c->fb = xewin_pixels(win);
	c->w = w;
	c->h = h;
	return (jlong)(intptr_t)c;
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Window_nUpdate(JNIEnv* env, jclass cls, jlong h, jint x, jint y,
														   jint w, jint hh) {
	(void)env;
	(void)cls;
	xewin_update(XC_OF(h)->win, x, y, w, hh);
}

/* the next event into ev[0..3] = x, y, buttons, key; its type, 0: none */
JNIEXPORT jint JNICALL Java_xeneva_graphics_Window_nPoll(JNIEnv* env, jclass cls, jlong h, jintArray ev) {
	(void)cls;
	xewin_event_t e;
	if (!xewin_poll(XC_OF(h)->win, &e))
		return 0;
	jint v[4] = {e.x, e.y, e.buttons, e.key};
	(*env)->SetIntArrayRegion(env, ev, 0, 4, v);
	return e.type;
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Window_nMove(JNIEnv* env, jclass cls, jlong h, jint x, jint y) {
	(void)env;
	(void)cls;
	xewin_move(XC_OF(h)->win, x, y);
}

JNIEXPORT jint JNICALL Java_xeneva_graphics_Window_nPosition(JNIEnv* env, jclass cls, jlong h, jboolean wantY) {
	(void)env;
	(void)cls;
	int x, y;
	xewin_position(XC_OF(h)->win, &x, &y);
	return wantY ? y : x;
}

/* rows of 0xAARRGGBB pixels (an Android Bitmap's getPixels) into the window */
JNIEXPORT void JNICALL Java_xeneva_graphics_Window_nBlit(JNIEnv* env, jclass cls, jlong h, jintArray px,
														 jint x, jint y, jint w, jint hh, jint stride) {
	(void)cls;
	XC* c = XC_OF(h);
	jint* src = (*env)->GetIntArrayElements(env, px, NULL);
	for (int j = 0; j < hh; j++) {
		int dy = y + j;
		if (dy < 0 || dy >= c->h)
			continue;
		for (int i = 0; i < w; i++) {
			int dx = x + i;
			if (dx >= 0 && dx < c->w)
				c->fb[dy * c->w + dx] = (uint32_t)src[j * stride + i] | 0xFF000000u;
		}
	}
	(*env)->ReleaseIntArrayElements(env, px, src, JNI_ABORT);
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Window_nClose(JNIEnv* env, jclass cls, jlong h) {
	(void)env;
	(void)cls;
	XC* c = XC_OF(h);
	xewin_close(c->win);
	c->win = NULL;
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Canvas_nRect(JNIEnv* env, jclass cls, jlong h, jint x, jint y,
														 jint w, jint hh, jint argb) {
	(void)env;
	(void)cls;
	XC* c = XC_OF(h);
	int a = ((uint32_t)argb >> 24) & 0xFF;
	for (int j = y < 0 ? 0 : y; j < y + hh && j < c->h; j++)
		for (int i = x < 0 ? 0 : x; i < x + w && i < c->w; i++)
			c->fb[j * c->w + i] = a == 255 ? ((uint32_t)argb) : blend(c->fb[j * c->w + i], (uint32_t)argb, a);
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Canvas_nGradient(JNIEnv* env, jclass cls, jlong h, jint x, jint y,
															 jint w, jint hh, jint top, jint bottom) {
	(void)env;
	(void)cls;
	XC* c = XC_OF(h);
	for (int j = y < 0 ? 0 : y; j < y + hh && j < c->h; j++) {
		int t = hh > 1 ? (j - y) * 255 / (hh - 1) : 0;
		uint32_t col = blend((uint32_t)top, (uint32_t)bottom, t);
		for (int i = x < 0 ? 0 : x; i < x + w && i < c->w; i++)
			c->fb[j * c->w + i] = col;
	}
}

/* coverage of a disc edge at distance d from the centre */
static inline int cover(float r, float d) {
	float v = r - d + 0.5f;
	return v <= 0 ? 0 : v >= 1 ? 255 : (int)(v * 255);
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Canvas_nRoundRect(JNIEnv* env, jclass cls, jlong h, jint x, jint y,
															  jint w, jint hh, jint r, jint argb) {
	(void)env;
	(void)cls;
	XC* c = XC_OF(h);
	for (int j = y; j < y + hh; j++)
		for (int i = x; i < x + w; i++) {
			float cx = i < x + r ? x + r : i >= x + w - r ? x + w - r : i + 0.5f;
			float cy = j < y + r ? y + r : j >= y + hh - r ? y + hh - r : j + 0.5f;
			float dx = i + 0.5f - cx, dy = j + 0.5f - cy;
			plot(c, i, j, (uint32_t)argb, cover((float)r, sqrtf(dx * dx + dy * dy)));
		}
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Canvas_nCircle(JNIEnv* env, jclass cls, jlong h, jfloat cx, jfloat cy,
														   jfloat r, jint argb) {
	(void)env;
	(void)cls;
	XC* c = XC_OF(h);
	for (int y = (int)(cy - r - 1); y <= (int)(cy + r + 1); y++)
		for (int x = (int)(cx - r - 1); x <= (int)(cx + r + 1); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			plot(c, x, y, (uint32_t)argb, cover(r, sqrtf(dx * dx + dy * dy)));
		}
}

JNIEXPORT void JNICALL Java_xeneva_graphics_Canvas_nRing(JNIEnv* env, jclass cls, jlong h, jfloat cx, jfloat cy,
														 jfloat r, jfloat width, jint argb) {
	(void)env;
	(void)cls;
	XC* c = XC_OF(h);
	for (int y = (int)(cy - r - width); y <= (int)(cy + r + width); y++)
		for (int x = (int)(cx - r - width); x <= (int)(cx + r + width); x++) {
			float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
			float d = fabsf(sqrtf(dx * dx + dy * dy) - r);
			plot(c, x, y, (uint32_t)argb, cover(width / 2, d));
		}
}

/* text with its baseline at y; the x it ends at */
JNIEXPORT jfloat JNICALL Java_xeneva_graphics_Canvas_nText(JNIEnv* env, jclass cls, jlong h, jstring str,
														   jfloat x, jfloat y, jfloat size, jint argb,
														   jboolean draw) {
	(void)cls;
	XC* c = XC_OF(h);
	Font* f = font_of(c, size);
	if (!f)
		return x;
	const char* s = (*env)->GetStringUTFChars(env, str, NULL);
	for (const char* p = s; *p; p++) {
		if (*p < 32 || *p >= 127)
			continue;
		stbtt_aligned_quad q;
		stbtt_GetBakedQuad(f->cd, f->bw, f->bh, *p - 32, &x, &y, &q, 1);
		if (!draw)
			continue;
		int sw = (int)((q.s1 - q.s0) * f->bw + 0.5f), sh = (int)((q.t1 - q.t0) * f->bh + 0.5f);
		int sx = (int)(q.s0 * f->bw + 0.5f), sy = (int)(q.t0 * f->bh + 0.5f);
		for (int j = 0; j < sh; j++)
			for (int i = 0; i < sw; i++) {
				int a = f->bmp[(sy + j) * f->bw + sx + i];
				if (a)
					plot(c, (int)q.x0 + i, (int)q.y0 + j, (uint32_t)argb, a);
			}
	}
	(*env)->ReleaseStringUTFChars(env, str, s);
	return x;
}
