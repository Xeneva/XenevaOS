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
 * font.c -- text with stb_truetype (the rasteriser Chitralekha uses),
 * one embedded face, glyph bitmaps cached per pixel size.
 */

#include "gx.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#define STBTT_assert(x) ((void)0)
#define STB_TRUETYPE_IMPLEMENTATION
#include "../third_party/stb_truetype.h"

#define GX_FONT_SIZES 10
#define GX_GLYPHS	  256 /* Latin-1; other code points draw as '?' except a few mapped below */

typedef struct {
	int ready;
	unsigned char* bmp;
	int w, h, xoff, yoff, adv;
} GxGlyph;

typedef struct {
	int px;
	float scale;
	int ascent;
	GxGlyph g[GX_GLYPHS];
} GxFace;

static stbtt_fontinfo _font;
static int _font_ok;
static GxFace _faces[GX_FONT_SIZES];

int gx_font_init(const unsigned char* ttf) {
	_font_ok = stbtt_InitFont(&_font, ttf, stbtt_GetFontOffsetForIndex(ttf, 0)) != 0;
	return _font_ok ? 0 : -1;
}

static GxFace* _face(int px) {
	for (int i = 0; i < GX_FONT_SIZES; i++)
		if (_faces[i].px == px)
			return &_faces[i];
	for (int i = 0; i < GX_FONT_SIZES; i++)
		if (!_faces[i].px) {
			GxFace* f = &_faces[i];
			int asc, desc, gap;
			f->px = px;
			f->scale = stbtt_ScaleForPixelHeight(&_font, (float)px);
			stbtt_GetFontVMetrics(&_font, &asc, &desc, &gap);
			f->ascent = (int)(asc * f->scale + 0.5f);
			return f;
		}
	return &_faces[GX_FONT_SIZES - 1];
}

/* the few non Latin-1 characters the UI uses, folded into free slots */
static int _slot(uint32_t cp, uint32_t* real) {
	*real = cp;
	switch (cp) {
	case 0x2192: return 0x80; /* -> */
	case 0x2190: return 0x81; /* <- */
	case 0x2014: return 0x82; /* em dash */
	case 0x2022: return 0x83; /* bullet */
	case 0x2026: return 0x84; /* ellipsis */
	case 0x25BE: return 0x85; /* small down triangle */
	case 0x2713: return 0x86; /* tick */
	}
	if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0) || cp >= GX_GLYPHS) {
		*real = '?';
		return '?';
	}
	return (int)cp;
}

static GxGlyph* _glyph(GxFace* f, uint32_t cp) {
	uint32_t real;
	int s = _slot(cp, &real);
	GxGlyph* g = &f->g[s];
	if (!g->ready) {
		int adv, lsb;
		g->ready = 1;
		stbtt_GetCodepointHMetrics(&_font, (int)real, &adv, &lsb);
		g->adv = (int)(adv * f->scale + 0.5f);
		g->bmp = stbtt_GetCodepointBitmap(&_font, 0, f->scale, (int)real, &g->w, &g->h, &g->xoff, &g->yoff);
	}
	return g;
}

static uint32_t _utf8(const char** ps) {
	const unsigned char* s = (const unsigned char*)*ps;
	uint32_t c = *s++;
	if (c >= 0xF0 && s[0] && s[1] && s[2]) {
		c = ((c & 7) << 18) | ((s[0] & 63u) << 12) | ((s[1] & 63u) << 6) | (s[2] & 63u);
		s += 3;
	} else if (c >= 0xE0 && s[0] && s[1]) {
		c = ((c & 15) << 12) | ((s[0] & 63u) << 6) | (s[1] & 63u);
		s += 2;
	} else if (c >= 0xC0 && s[0]) {
		c = ((c & 31) << 6) | (s[0] & 63u);
		s += 1;
	}
	*ps = (const char*)s;
	return c;
}

static int _draw(GxCanvas* c, int x, int y, int px, uint32_t col, const char* s, int draw) {
	if (!_font_ok || !s)
		return 0;
	GxFace* f = _face(px);
	int pen = x;
	uint32_t prev = 0;
	while (*s) {
		uint32_t cp = _utf8(&s);
		if (prev)
			pen += (int)(stbtt_GetCodepointKernAdvance(&_font, (int)prev, (int)cp) * f->scale);
		GxGlyph* g = _glyph(f, cp);
		if (draw && g->bmp) {
			int gx0 = pen + g->xoff, gy0 = y + f->ascent + g->yoff;
			for (int j = 0; j < g->h; j++) {
				int py = gy0 + j;
				if (py < c->cy0 || py >= c->cy1)
					continue;
				uint32_t* row = c->px + (size_t)py * c->w;
				const unsigned char* src = g->bmp + (size_t)j * g->w;
				for (int i = 0; i < g->w; i++) {
					int pxx = gx0 + i;
					if (src[i] && pxx >= c->cx0 && pxx < c->cx1)
						row[pxx] = gx_blend(row[pxx], col, src[i]);
				}
			}
		}
		pen += g->adv;
		prev = cp;
	}
	return pen - x;
}

int gx_text(GxCanvas* c, int x, int y, int px, uint32_t col, const char* s) {
	return _draw(c, x, y, px, col, s, 1);
}

/* the face has one weight: double strike one pixel apart */
int gx_text_bold(GxCanvas* c, int x, int y, int px, uint32_t col, const char* s) {
	_draw(c, x + 1, y, px, col, s, 1);
	return _draw(c, x, y, px, col, s, 1) + 1;
}

int gx_text_w(int px, const char* s) {
	return _draw(NULL, 0, 0, px, 0, s, 0);
}

/* word wrapped paragraph; '\n' breaks */
int gx_text_wrap(GxCanvas* c, int x, int y, int w, int px, int lh, uint32_t col, const char* s) {
	char line[512];
	int yy = y;
	while (*s) {
		/* longest prefix that fits, broken at a space */
		int n = 0, best = -1;
		while (s[n] && s[n] != '\n' && n < (int)sizeof(line) - 1) {
			line[n] = s[n];
			line[n + 1] = 0;
			if (s[n] == ' ') {
				line[n] = 0;
				if (gx_text_w(px, line) > w)
					break;
				best = n;
				line[n] = ' ';
			}
			n++;
		}
		line[n] = 0;
		if (s[n] && s[n] != '\n' && gx_text_w(px, line) > w && best > 0)
			n = best;
		else if (!s[n] || s[n] == '\n') {
			if (gx_text_w(px, line) > w && best > 0)
				n = best;
		}
		memcpy(line, s, (size_t)n);
		line[n] = 0;
		if (c)
			gx_text(c, x, yy, px, col, line);
		yy += lh;
		s += n;
		if (*s == ' ' || *s == '\n')
			s++;
	}
	return yy - y;
}
