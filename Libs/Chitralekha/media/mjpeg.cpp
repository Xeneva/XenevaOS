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

#include "mjpeg.h"
#include <string.h>

/*
 * Written from ITU-T T.81 (JPEG): marker segments (B.2), Huffman decoding
 * (F.2.2.3), coefficient decoding (F.2.2.1-2), restart intervals (F.1.2.3)
 * and the standard tables (K.3), JFIF for the colour conversion. The
 * inverse DCT is a separable integer 8-point transform after the Loeffler,
 * Ligtenberg and Moschytz factorization, 13 bit constants, two extra bits
 * kept between the column and the row pass.
 *
 * Each MCU is decoded into 8x8 sample blocks, then converted straight into
 * the output pixels: no image sized buffer.
 */

#define JPEG_MAX_COMPONENTS 3
#define JPEG_MAX_BLOCKS		10 /* blocks per MCU (T.81 B.2.3) */

/* Huffman table: 9 bit lookup, longer codes through maxcode (F.2.2.3) */
#define HUFF_FAST_BITS 9

typedef struct {
	uint16_t fast[1 << HUFF_FAST_BITS]; /* code length << 8 | symbol, 0 = slow path */
	int32_t maxcode[18];
	int32_t valptr[17];
	int32_t mincode[17];
	uint8_t vals[256];
	uint8_t present;
} jpeg_huff_t;

typedef struct {
	uint8_t id;
	uint8_t h, v;
	uint8_t tq;
	uint8_t td, ta;
	int dc_pred;
	int bx, by; /* blocks per MCU, across and down */
} jpeg_comp_t;

typedef struct {
	const uint8_t* p;
	const uint8_t* end;
	uint32_t bits; /* left aligned */
	int nbits;
	int marker; /* a marker was reached: only zero bits from here */
	int truncated;
} jpeg_bits_t;

typedef struct {
	int width, height;
	int ncomp;
	int hmax, vmax;
	int mcux, mcuy; /* MCUs across and down */
	int restart;
	int adobe_rgb; /* APP14 transform 0 with three components */
	uint16_t qt[4][64];
	uint8_t qt_present[4];
	jpeg_huff_t dc[4];
	jpeg_huff_t ac[4];
	jpeg_comp_t comp[JPEG_MAX_COMPONENTS];
	const uint8_t* scan;
	const uint8_t* end;
} jpeg_t;

static const uint8_t jpeg_zigzag[64 + 16] = {
	0,	1,	8,	16, 9,	2,	3,	10, 17, 24, 32, 25, 18, 11, 4,	5,	12, 19, 26, 33, 40, 48,
	41, 34, 27, 20, 13, 6,	7,	14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
	30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
	/* a corrupt run can step past 63: land on a harmless slot */
	63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63, 63};

/* ITU T.81 K.3: the tables a Motion JPEG frame without DHT is coded with */
static const uint8_t std_dc_lum_bits[16] = {0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t std_dc_chr_bits[16] = {0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0};
static const uint8_t std_dc_vals[12] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
static const uint8_t std_ac_lum_bits[16] = {0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 0x7d};
static const uint8_t std_ac_lum_vals[162] = {
	0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06, 0x13, 0x51, 0x61,
	0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xa1, 0x08, 0x23, 0x42, 0xb1, 0xc1, 0x15, 0x52,
	0xd1, 0xf0, 0x24, 0x33, 0x62, 0x72, 0x82, 0x09, 0x0a, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x25,
	0x26, 0x27, 0x28, 0x29, 0x2a, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44, 0x45,
	0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63, 0x64,
	0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a, 0x83,
	0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99,
	0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6,
	0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca, 0xd2, 0xd3,
	0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7, 0xe8,
	0xe9, 0xea, 0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};
static const uint8_t std_ac_chr_bits[16] = {0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 0x77};
static const uint8_t std_ac_chr_vals[162] = {
	0x00, 0x01, 0x02, 0x03, 0x11, 0x04, 0x05, 0x21, 0x31, 0x06, 0x12, 0x41, 0x51, 0x07, 0x61,
	0x71, 0x13, 0x22, 0x32, 0x81, 0x08, 0x14, 0x42, 0x91, 0xa1, 0xb1, 0xc1, 0x09, 0x23, 0x33,
	0x52, 0xf0, 0x15, 0x62, 0x72, 0xd1, 0x0a, 0x16, 0x24, 0x34, 0xe1, 0x25, 0xf1, 0x17, 0x18,
	0x19, 0x1a, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x43, 0x44,
	0x45, 0x46, 0x47, 0x48, 0x49, 0x4a, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x63,
	0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x73, 0x74, 0x75, 0x76, 0x77, 0x78, 0x79, 0x7a,
	0x82, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89, 0x8a, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
	0x98, 0x99, 0x9a, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7, 0xa8, 0xa9, 0xaa, 0xb2, 0xb3, 0xb4,
	0xb5, 0xb6, 0xb7, 0xb8, 0xb9, 0xba, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7, 0xc8, 0xc9, 0xca,
	0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7, 0xd8, 0xd9, 0xda, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
	0xe8, 0xe9, 0xea, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7, 0xf8, 0xf9, 0xfa};

static inline uint16_t be16(const uint8_t* p) {
	return (uint16_t)((p[0] << 8) | p[1]);
}

static inline uint8_t clamp255(int v) {
	return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* ------------------------------------------------------------------
 * Huffman tables
 * ------------------------------------------------------------------ */

/* build a table from the 16 code length counts and the symbols (C.2) */
static int huff_build(jpeg_huff_t* h, const uint8_t* bits, const uint8_t* vals) {
	int count = 0;
	for (int i = 0; i < 16; i++)
		count += bits[i];
	if (count > 256)
		return CH_JPEG_EINVAL;
	memcpy(h->vals, (void*)vals, (size_t)count);
	memset(h->fast, 0, sizeof(h->fast));
	int code = 0, k = 0;
	for (int len = 1; len <= 16; len++) {
		h->valptr[len] = k;
		h->mincode[len] = code;
		for (int i = 0; i < bits[len - 1]; i++, k++, code++) {
			if (len <= HUFF_FAST_BITS) {
				/* every 9 bit pattern starting with this code */
				int shift = HUFF_FAST_BITS - len;
				int first = code << shift;
				for (int j = 0; j < (1 << shift); j++)
					h->fast[first + j] = (uint16_t)((len << 8) | h->vals[k]);
			}
		}
		h->maxcode[len] = bits[len - 1] ? code - 1 : -1;
		if (code > (1 << len))
			return CH_JPEG_EINVAL; /* more codes than the length allows */
		code <<= 1;
	}
	h->maxcode[17] = 0x7fffffff;
	h->present = 1;
	return CH_JPEG_OK;
}

/* ------------------------------------------------------------------
 * Entropy coded data
 * ------------------------------------------------------------------ */

/* top the bit buffer up to at least 25 bits; 0xFF00 is a stuffed 0xFF,
 * any other 0xFF xx is a marker and ends the data */
static inline void bits_fill(jpeg_bits_t* b) {
	while (b->nbits <= 24) {
		uint32_t c = 0;
		if (!b->marker) {
			if (b->p >= b->end) {
				b->truncated = 1;
				b->marker = 1;
			} else {
				c = *b->p++;
				if (c == 0xFF) {
					uint8_t n = b->p < b->end ? *b->p : 0;
					if (n == 0x00) {
						b->p++;
					} else {
						/* leave the marker for the restart handling */
						b->p--;
						b->marker = 1;
						c = 0;
					}
				}
			}
		}
		b->bits |= c << (24 - b->nbits);
		b->nbits += 8;
	}
}

static inline int bits_get(jpeg_bits_t* b, int n) {
	if (b->nbits < n)
		bits_fill(b);
	int v = (int)(b->bits >> (32 - n));
	b->bits <<= n;
	b->nbits -= n;
	return v;
}

/* n bit magnitude category value, sign extended (F.2.2.1) */
static inline int bits_extend(jpeg_bits_t* b, int n) {
	if (!n)
		return 0;
	int v = bits_get(b, n);
	return v < (1 << (n - 1)) ? v - (1 << n) + 1 : v;
}

static inline int huff_decode(jpeg_bits_t* b, const jpeg_huff_t* h) {
	if (b->nbits < 16)
		bits_fill(b);
	uint16_t f = h->fast[b->bits >> (32 - HUFF_FAST_BITS)];
	if (f) {
		int len = f >> 8;
		b->bits <<= len;
		b->nbits -= len;
		return f & 0xFF;
	}
	/* longer code: compare against the largest code of each length */
	int len = HUFF_FAST_BITS + 1;
	int code = (int)(b->bits >> (32 - len));
	while (len <= 16 && code > h->maxcode[len]) {
		len++;
		code = (int)(b->bits >> (32 - len));
	}
	if (len > 16) {
		/* not a code of this table: corrupt data */
		b->bits <<= 1;
		b->nbits -= 1;
		return 0;
	}
	b->bits <<= len;
	b->nbits -= len;
	int idx = h->valptr[len] + code - h->mincode[len];
	return h->vals[idx & 0xFF];
}

/* ------------------------------------------------------------------
 * Inverse DCT
 * ------------------------------------------------------------------ */

#define IDCT_BITS  13
#define IDCT_PASS1 2
#define FIX_0_298631336 2446
#define FIX_0_390180644 3196
#define FIX_0_541196100 4433
#define FIX_0_765366865 6270
#define FIX_0_899976223 7373
#define FIX_1_175875602 9633
#define FIX_1_501321110 12299
#define FIX_1_847759065 15137
#define FIX_1_961570560 16069
#define FIX_2_053119869 16819
#define FIX_2_562915447 20995
#define FIX_3_072711026 25172

/*
 * one 8 point inverse DCT, even part from in[0,2,4,6], odd part from
 * in[1,3,5,7]; results scaled by 2^13
 */
#define IDCT_1D(i0, i1, i2, i3, i4, i5, i6, i7)                 \
	int32_t z1 = ((i2) + (i6)) * FIX_0_541196100;               \
	int32_t e2 = z1 - (i6) * FIX_1_847759065;                   \
	int32_t e3 = z1 + (i2) * FIX_0_765366865;                   \
	int32_t e0 = ((i0) + (i4)) * (1 << IDCT_BITS);              \
	int32_t e1 = ((i0) - (i4)) * (1 << IDCT_BITS);              \
	int32_t t10 = e0 + e3, t13 = e0 - e3;                       \
	int32_t t11 = e1 + e2, t12 = e1 - e2;                       \
	int32_t o0 = (i7), o1 = (i5), o2 = (i3), o3 = (i1);         \
	int32_t q1 = o0 + o3, q2 = o1 + o2, q3 = o0 + o2, q4 = o1 + o3; \
	int32_t q5 = (q3 + q4) * FIX_1_175875602;                   \
	o0 *= FIX_0_298631336;                                      \
	o1 *= FIX_2_053119869;                                      \
	o2 *= FIX_3_072711026;                                      \
	o3 *= FIX_1_501321110;                                      \
	q1 *= -FIX_0_899976223;                                     \
	q2 *= -FIX_2_562915447;                                     \
	q3 = q3 * -FIX_1_961570560 + q5;                            \
	q4 = q4 * -FIX_0_390180644 + q5;                            \
	o0 += q1 + q3;                                              \
	o1 += q2 + q4;                                              \
	o2 += q2 + q3;                                              \
	o3 += q1 + q4;

/* coefficients (dequantized, natural order) to 8x8 samples */
static void idct_block(int32_t* c, uint8_t* out) {
	int32_t tmp[64];
	/* columns: keep IDCT_PASS1 extra bits */
	for (int x = 0; x < 8; x++) {
		int32_t* s = c + x;
		if (!(s[8] | s[16] | s[24] | s[32] | s[40] | s[48] | s[56])) {
			int32_t dc = s[0] * (1 << IDCT_PASS1);
			for (int y = 0; y < 8; y++)
				tmp[y * 8 + x] = dc;
			continue;
		}
		IDCT_1D(s[0], s[8], s[16], s[24], s[32], s[40], s[48], s[56])
		const int sh = IDCT_BITS - IDCT_PASS1;
		const int32_t rnd = 1 << (sh - 1);
		tmp[0 * 8 + x] = (t10 + o3 + rnd) >> sh;
		tmp[7 * 8 + x] = (t10 - o3 + rnd) >> sh;
		tmp[1 * 8 + x] = (t11 + o2 + rnd) >> sh;
		tmp[6 * 8 + x] = (t11 - o2 + rnd) >> sh;
		tmp[2 * 8 + x] = (t12 + o1 + rnd) >> sh;
		tmp[5 * 8 + x] = (t12 - o1 + rnd) >> sh;
		tmp[3 * 8 + x] = (t13 + o0 + rnd) >> sh;
		tmp[4 * 8 + x] = (t13 - o0 + rnd) >> sh;
	}
	/* rows: remove the scale and the extra bits, level shift by 128 */
	for (int y = 0; y < 8; y++) {
		int32_t* s = tmp + y * 8;
		uint8_t* o = out + y * 8;
		IDCT_1D(s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7])
		const int sh = IDCT_BITS + IDCT_PASS1 + 3;
		const int32_t rnd = (1 << (sh - 1)) + (128 << sh);
		o[0] = clamp255((t10 + o3 + rnd) >> sh);
		o[7] = clamp255((t10 - o3 + rnd) >> sh);
		o[1] = clamp255((t11 + o2 + rnd) >> sh);
		o[6] = clamp255((t11 - o2 + rnd) >> sh);
		o[2] = clamp255((t12 + o1 + rnd) >> sh);
		o[5] = clamp255((t12 - o1 + rnd) >> sh);
		o[3] = clamp255((t13 + o0 + rnd) >> sh);
		o[4] = clamp255((t13 - o0 + rnd) >> sh);
	}
}

/* ------------------------------------------------------------------
 * Marker segments
 * ------------------------------------------------------------------ */

static int jpeg_parse(jpeg_t* j, const uint8_t* data, size_t len) {
	memset(j, 0, sizeof(jpeg_t));
	const uint8_t* p = data;
	const uint8_t* end = data + len;
	if (len < 4 || p[0] != 0xFF || p[1] != 0xD8)
		return CH_JPEG_EINVAL;
	p += 2;
	int have_frame = 0;
	while (p + 4 <= end) {
		if (p[0] != 0xFF) {
			p++; /* garbage between segments */
			continue;
		}
		uint8_t m = p[1];
		if (m == 0xFF) {
			p++; /* fill byte */
			continue;
		}
		if (m == 0xD8 || (m >= 0xD0 && m <= 0xD7) || m == 0x01) {
			p += 2;
			continue;
		}
		if (m == 0xD9)
			break;
		uint16_t seg = be16(p + 2);
		const uint8_t* s = p + 4;
		const uint8_t* send = p + 2 + seg;
		if (seg < 2 || send > end)
			return CH_JPEG_EINVAL;
		switch (m) {
		case 0xC0: /* baseline */
		case 0xC1: /* extended sequential, Huffman */
			if (send - s < 6 || s[0] != 8)
				return CH_JPEG_EINVAL;
			j->height = be16(s + 1);
			j->width = be16(s + 3);
			j->ncomp = s[5];
			if (!j->width || !j->height || (j->ncomp != 1 && j->ncomp != 3) ||
				send - s < 6 + 3 * j->ncomp)
				return CH_JPEG_EINVAL;
			j->hmax = j->vmax = 1;
			for (int i = 0; i < j->ncomp; i++) {
				jpeg_comp_t* c = &j->comp[i];
				c->id = s[6 + i * 3];
				c->h = s[7 + i * 3] >> 4;
				c->v = s[7 + i * 3] & 15;
				c->tq = s[8 + i * 3] & 3;
				if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4)
					return CH_JPEG_EINVAL;
				if (c->h > j->hmax)
					j->hmax = c->h;
				if (c->v > j->vmax)
					j->vmax = c->v;
			}
			have_frame = 1;
			break;
		case 0xC2:
		case 0xC3:
		case 0xC5:
		case 0xC6:
		case 0xC7:
		case 0xC9:
		case 0xCA:
		case 0xCB:
		case 0xCD:
		case 0xCE:
		case 0xCF:
			return CH_JPEG_EINVAL; /* progressive, lossless, arithmetic */
		case 0xC4: /* DHT */
			while (s + 17 <= send) {
				uint8_t tc = s[0] >> 4, th = s[0] & 15;
				int count = 0;
				for (int i = 0; i < 16; i++)
					count += s[1 + i];
				if (tc > 1 || th > 3 || s + 17 + count > send)
					return CH_JPEG_EINVAL;
				if (huff_build(tc ? &j->ac[th] : &j->dc[th], s + 1, s + 17) != CH_JPEG_OK)
					return CH_JPEG_EINVAL;
				s += 17 + count;
			}
			break;
		case 0xDB: /* DQT */
			while (s < send) {
				uint8_t pq = s[0] >> 4, tq = s[0] & 15;
				if (tq > 3 || s + 1 + (pq ? 128 : 64) > send)
					return CH_JPEG_EINVAL;
				for (int i = 0; i < 64; i++)
					j->qt[tq][jpeg_zigzag[i]] = pq ? be16(s + 1 + i * 2) : s[1 + i];
				j->qt_present[tq] = 1;
				s += 1 + (pq ? 128 : 64);
			}
			break;
		case 0xDD: /* DRI */
			if (send - s >= 2)
				j->restart = be16(s);
			break;
		case 0xEE: /* APP14 Adobe: transform 0 means the components are RGB */
			if (send - s >= 12 && !memcmp(s, "Adobe", 5))
				j->adobe_rgb = (s[11] == 0);
			break;
		case 0xDA: { /* SOS */
			if (!have_frame || send - s < 1)
				return CH_JPEG_EINVAL;
			int n = s[0];
			if (n != j->ncomp || send - s < 1 + 2 * n + 3)
				return CH_JPEG_EINVAL; /* interleaved scans of every component only */
			for (int i = 0; i < n; i++) {
				uint8_t id = s[1 + i * 2];
				jpeg_comp_t* c = NULL;
				for (int k = 0; k < j->ncomp; k++)
					if (j->comp[k].id == id)
						c = &j->comp[k];
				if (!c)
					return CH_JPEG_EINVAL;
				c->td = s[2 + i * 2] >> 4;
				c->ta = s[2 + i * 2] & 15;
				if (c->td > 3 || c->ta > 3)
					return CH_JPEG_EINVAL;
			}
			j->scan = send;
			j->end = end;
			return CH_JPEG_OK;
		}
		default:
			break; /* APPn, COM, ... */
		}
		p = send;
	}
	return CH_JPEG_EINVAL;
}

/* camera frames leave DHT out: the standard tables then */
static void jpeg_default_tables(jpeg_t* j) {
	if (!j->dc[0].present)
		huff_build(&j->dc[0], std_dc_lum_bits, std_dc_vals);
	if (!j->dc[1].present)
		huff_build(&j->dc[1], std_dc_chr_bits, std_dc_vals);
	if (!j->ac[0].present)
		huff_build(&j->ac[0], std_ac_lum_bits, std_ac_lum_vals);
	if (!j->ac[1].present)
		huff_build(&j->ac[1], std_ac_chr_bits, std_ac_chr_vals);
}

/* ------------------------------------------------------------------
 * Decoding
 * ------------------------------------------------------------------ */

/* one block's coefficients, dequantized, natural order (F.2.2.1-2) */
static void jpeg_block(jpeg_t* j, jpeg_bits_t* b, jpeg_comp_t* c, int32_t* coef) {
	const uint16_t* q = j->qt[c->tq];
	const jpeg_huff_t* dc = &j->dc[c->td];
	const jpeg_huff_t* ac = &j->ac[c->ta];
	memset(coef, 0, 64 * sizeof(int32_t));
	int t = huff_decode(b, dc);
	c->dc_pred += bits_extend(b, t & 15);
	coef[0] = c->dc_pred * q[0];
	for (int k = 1; k < 64;) {
		int rs = huff_decode(b, ac);
		int r = rs >> 4, s = rs & 15;
		if (!s) {
			if (r != 15)
				break; /* end of block */
			k += 16;
			continue;
		}
		k += r;
		if (k > 63)
			break;
		uint8_t z = jpeg_zigzag[k];
		coef[z] = bits_extend(b, s) * q[z];
		k++;
	}
}

/* a restart marker: realign, reset the predictions (F.1.2.3) */
static void jpeg_restart(jpeg_t* j, jpeg_bits_t* b) {
	const uint8_t* p = b->p;
	while (p + 1 < b->end && !(p[0] == 0xFF && p[1] >= 0xD0 && p[1] <= 0xD7))
		p++;
	if (p + 1 < b->end)
		p += 2;
	b->p = p;
	b->bits = 0;
	b->nbits = 0;
	b->marker = 0;
	for (int i = 0; i < j->ncomp; i++)
		j->comp[i].dc_pred = 0;
}

int ChJpegInfo(const uint8_t* data, size_t len, int* width, int* height) {
	jpeg_t j;
	int ret = jpeg_parse(&j, data, len);
	if (ret != CH_JPEG_OK)
		return ret;
	if (width)
		*width = j.width;
	if (height)
		*height = j.height;
	return CH_JPEG_OK;
}

/* Y'CbCr to RGB (JFIF), 16 bit fixed point */
#define YCC_CR_R 91881	/* 1.402 */
#define YCC_CB_G 22554	/* 0.344136 */
#define YCC_CR_G 46802	/* 0.714136 */
#define YCC_CB_B 116130 /* 1.772 */

static inline uint32_t ycc_pixel(int y, int cb, int cr) {
	cb -= 128;
	cr -= 128;
	int yy = (y << 16) + 32768;
	int r = (yy + YCC_CR_R * cr) >> 16;
	int g = (yy - YCC_CB_G * cb - YCC_CR_G * cr) >> 16;
	int bl = (yy + YCC_CB_B * cb) >> 16;
	return 0xFF000000u | ((uint32_t)clamp255(r) << 16) | ((uint32_t)clamp255(g) << 8) |
		   clamp255(bl);
}

int ChJpegDecode(const uint8_t* data, size_t len, uint32_t* dst, int dst_stride, int dst_w,
				 int dst_h, int scale) {
	jpeg_t j;
	int ret = jpeg_parse(&j, data, len);
	if (ret != CH_JPEG_OK)
		return ret;
	jpeg_default_tables(&j);
	if (scale < 0)
		scale = 0;
	if (scale > 3)
		scale = 3;

	int mcu_w = 8 * j.hmax, mcu_h = 8 * j.vmax;
	j.mcux = (j.width + mcu_w - 1) / mcu_w;
	j.mcuy = (j.height + mcu_h - 1) / mcu_h;
	int nblocks = 0;
	for (int i = 0; i < j.ncomp; i++) {
		jpeg_comp_t* c = &j.comp[i];
		/* a single component scan is not interleaved: 8x8 MCUs */
		c->bx = j.ncomp == 1 ? 1 : c->h;
		c->by = j.ncomp == 1 ? 1 : c->v;
		nblocks += c->bx * c->by;
		if (!j.qt_present[c->tq] || !j.dc[c->td].present || !j.ac[c->ta].present)
			return CH_JPEG_EINVAL;
	}
	if (j.ncomp == 1) {
		j.hmax = j.vmax = 1;
		mcu_w = mcu_h = 8;
		j.mcux = (j.width + 7) / 8;
		j.mcuy = (j.height + 7) / 8;
	}
	if (nblocks > JPEG_MAX_BLOCKS)
		return CH_JPEG_EINVAL;

	jpeg_bits_t b;
	memset(&b, 0, sizeof(b));
	b.p = j.scan;
	b.end = j.end;

	/* samples of one MCU, per component: bx*8 x by*8 */
	uint8_t samples[JPEG_MAX_BLOCKS * 64];
	int32_t coef[64];
	int out_w = (j.width + (1 << scale) - 1) >> scale;
	int out_h = (j.height + (1 << scale) - 1) >> scale;
	if (out_w > dst_w)
		out_w = dst_w;
	if (out_h > dst_h)
		out_h = dst_h;
	int step = 1 << scale;
	int left = j.restart;

	/* sample of each component for a pixel of the MCU: nearest, h/hmax
	 * (v/vmax) of the resolution */
	uint8_t xmap[JPEG_MAX_COMPONENTS][32];
	uint8_t ymap[JPEG_MAX_COMPONENTS][32];
	for (int i = 0; i < j.ncomp; i++) {
		for (int k = 0; k < mcu_w; k++)
			xmap[i][k] = (uint8_t)(k * j.comp[i].h / j.hmax);
		for (int k = 0; k < mcu_h; k++)
			ymap[i][k] = (uint8_t)(k * j.comp[i].v / j.vmax);
	}

	for (int my = 0; my < j.mcuy; my++) {
		for (int mx = 0; mx < j.mcux; mx++) {
			if (j.restart) {
				if (!left) {
					jpeg_restart(&j, &b);
					left = j.restart;
				}
				left--;
			}
			/* decode every block of the MCU */
			uint8_t* plane[JPEG_MAX_COMPONENTS];
			uint8_t* sp = samples;
			for (int i = 0; i < j.ncomp; i++) {
				jpeg_comp_t* c = &j.comp[i];
				plane[i] = sp;
				int pw = c->bx * 8;
				for (int by = 0; by < c->by; by++) {
					for (int bx = 0; bx < c->bx; bx++) {
						uint8_t blk[64];
						jpeg_block(&j, &b, c, coef);
						idct_block(coef, blk);
						for (int y = 0; y < 8; y++)
							memcpy(sp + (by * 8 + y) * pw + bx * 8, blk + y * 8, 8);
					}
				}
				sp += c->bx * c->by * 64;
			}

			/* output pixels of this MCU: every step'th image pixel */
			int x0 = mx * mcu_w, y0 = my * mcu_h;
			int ox0 = (x0 + step - 1) >> scale, oy0 = (y0 + step - 1) >> scale;
			int ox1 = (x0 + mcu_w + step - 1) >> scale;
			int oy1 = (y0 + mcu_h + step - 1) >> scale;
			if (ox1 > out_w)
				ox1 = out_w;
			if (oy1 > out_h)
				oy1 = out_h;
			for (int oy = oy0; oy < oy1; oy++) {
				int ly = (oy << scale) - y0;
				uint32_t* row = dst + (size_t)oy * dst_stride;
				if (j.ncomp == 1) {
					const uint8_t* r0 = plane[0] + ly * 8;
					for (int ox = ox0; ox < ox1; ox++) {
						uint32_t v = r0[(ox << scale) - x0];
						row[ox] = 0xFF000000u | (v << 16) | (v << 8) | v;
					}
					continue;
				}
				const uint8_t* r0 = plane[0] + ymap[0][ly] * j.comp[0].bx * 8;
				const uint8_t* r1 = plane[1] + ymap[1][ly] * j.comp[1].bx * 8;
				const uint8_t* r2 = plane[2] + ymap[2][ly] * j.comp[2].bx * 8;
				for (int ox = ox0; ox < ox1; ox++) {
					int lx = (ox << scale) - x0;
					int s0 = r0[xmap[0][lx]], s1 = r1[xmap[1][lx]], s2 = r2[xmap[2][lx]];
					if (j.adobe_rgb)
						row[ox] = 0xFF000000u | ((uint32_t)s0 << 16) | ((uint32_t)s1 << 8) | (uint32_t)s2;
					else
						row[ox] = ycc_pixel(s0, s1, s2);
				}
			}
		}
	}
	return b.truncated ? CH_JPEG_ETRUNCATED : CH_JPEG_OK;
}

void ChYUYVToXRGB(const uint8_t* src, int width, int height, int src_stride, uint32_t* dst,
				  int dst_stride, int dst_w, int dst_h, int scale) {
	if (scale < 0)
		scale = 0;
	if (scale > 3)
		scale = 3;
	int out_w = (width + (1 << scale) - 1) >> scale;
	int out_h = (height + (1 << scale) - 1) >> scale;
	if (out_w > dst_w)
		out_w = dst_w;
	if (out_h > dst_h)
		out_h = dst_h;
	for (int oy = 0; oy < out_h; oy++) {
		const uint8_t* s = src + (size_t)(oy << scale) * src_stride;
		uint32_t* row = dst + (size_t)oy * dst_stride;
		for (int ox = 0; ox < out_w; ox++) {
			int ix = ox << scale;
			const uint8_t* pair = s + (ix & ~1) * 2;
			row[ox] = ycc_pixel(pair[(ix & 1) ? 2 : 0], pair[1], pair[3]);
		}
	}
}
