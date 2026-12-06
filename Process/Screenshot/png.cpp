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

#include "png.h"
#include <stdlib.h>
#include <string.h>

/* ---- a growable byte buffer ---- */

typedef struct {
	uint8_t* p;
	size_t n, cap;
	bool fail;
} Buf;

static void buf_reserve(Buf* b, size_t more) {
	if (b->fail || b->n + more <= b->cap)
		return;
	size_t cap = b->cap ? b->cap : 4096;
	while (cap < b->n + more)
		cap *= 2;
	uint8_t* q = (uint8_t*)realloc(b->p, cap);
	if (!q) {
		b->fail = true;
		return;
	}
	b->p = q;
	b->cap = cap;
}

static void buf_put(Buf* b, const void* d, size_t n) {
	buf_reserve(b, n);
	if (b->fail)
		return;
	memcpy(b->p + b->n, (void*)d, n);
	b->n += n;
}

static void buf_u32be(Buf* b, uint32_t v) {
	uint8_t d[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
	buf_put(b, d, 4);
}

/* ---- checksums ---- */

static uint32_t crc_table[256];

static void crc_init(void) {
	if (crc_table[1])
		return;
	for (uint32_t n = 0; n < 256; n++) {
		uint32_t c = n;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
		crc_table[n] = c;
	}
}

static uint32_t crc_update(uint32_t c, const uint8_t* d, size_t n) {
	for (size_t i = 0; i < n; i++)
		c = crc_table[(c ^ d[i]) & 0xFF] ^ (c >> 8);
	return c;
}

static uint32_t adler32(const uint8_t* d, size_t n) {
	uint32_t a = 1, b = 0;
	while (n) {
		size_t k = n < 5552 ? n : 5552; /* no overflow before the modulo */
		n -= k;
		while (k--) {
			a += *d++;
			b += a;
		}
		a %= 65521;
		b %= 65521;
	}
	return (b << 16) | a;
}

/* ---- deflate: LZ77 + the fixed Huffman code (RFC 1951 3.2.6) ---- */

typedef struct {
	Buf* out;
	uint64_t bits;
	int count;
} BitWriter;

static void bits_put(BitWriter* w, uint32_t v, int n) {
	w->bits |= (uint64_t)v << w->count;
	w->count += n;
	while (w->count >= 8) {
		uint8_t byte = (uint8_t)w->bits;
		buf_put(w->out, &byte, 1);
		w->bits >>= 8;
		w->count -= 8;
	}
}

/* Huffman codes go most significant bit first */
static void bits_code(BitWriter* w, uint32_t code, int n) {
	uint32_t r = 0;
	for (int i = 0; i < n; i++)
		r |= ((code >> i) & 1) << (n - 1 - i);
	bits_put(w, r, n);
}

static void put_literal(BitWriter* w, int v) {
	if (v < 144)
		bits_code(w, 0x30 + v, 8);
	else if (v < 256)
		bits_code(w, 0x190 + (v - 144), 9);
	else if (v < 280)
		bits_code(w, v - 256, 7);
	else
		bits_code(w, 0xC0 + (v - 280), 8);
}

static const uint16_t len_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
									  31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
									  2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {1,	2,	 3,	  4,   5,	7,	  9,	13,	  17,	25,
									   33,	49,	 65,  97,  129, 193,  257,	385,  513,	769,
									   1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2,	3,	3,	4,	4,	5,	5,	6,
									   6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void put_match(BitWriter* w, int len, int dist) {
	int li = 28;
	while (len_base[li] > len)
		li--;
	put_literal(w, 257 + li);
	if (len_extra[li])
		bits_put(w, len - len_base[li], len_extra[li]);
	int di = 29;
	while (dist_base[di] > dist)
		di--;
	bits_code(w, di, 5);
	if (dist_extra[di])
		bits_put(w, dist - dist_base[di], dist_extra[di]);
}

#define WIN_SIZE  32768
#define HASH_BITS 15
#define HASH_SIZE (1 << HASH_BITS)
#define MAX_CHAIN 48
#define MAX_MATCH 258
#define NICE_LEN  128

static uint32_t hash3(const uint8_t* p) {
	return ((p[0] << 10) ^ (p[1] << 5) ^ p[2]) & (HASH_SIZE - 1);
}

static bool deflate_fixed(const uint8_t* d, size_t n, Buf* out) {
	int32_t* head = (int32_t*)malloc(HASH_SIZE * sizeof(int32_t));
	int32_t* prev = (int32_t*)malloc(WIN_SIZE * sizeof(int32_t));
	if (!head || !prev) {
		free(head);
		free(prev);
		return false;
	}
	for (int i = 0; i < HASH_SIZE; i++)
		head[i] = -1;
	BitWriter w = {out, 0, 0};
	bits_put(&w, 1, 1); /* BFINAL */
	bits_put(&w, 1, 2); /* BTYPE 01: fixed codes */
	size_t i = 0;
	while (i < n) {
		int bestLen = 0, bestDist = 0;
		if (i + 3 <= n) {
			uint32_t h = hash3(d + i);
			int32_t cand = head[h];
			int chain = MAX_CHAIN;
			size_t maxLen = n - i < MAX_MATCH ? n - i : MAX_MATCH;
			while (cand >= 0 && chain-- > 0 && i - (size_t)cand <= WIN_SIZE) {
				const uint8_t* a = d + cand;
				const uint8_t* b = d + i;
				if (a[bestLen] == b[bestLen] && a[0] == b[0]) {
					size_t l = 0;
					while (l < maxLen && a[l] == b[l])
						l++;
					if ((int)l > bestLen) {
						bestLen = (int)l;
						bestDist = (int)(i - (size_t)cand);
						if (l >= NICE_LEN || l == maxLen)
							break;
					}
				}
				int32_t nx = prev[cand & (WIN_SIZE - 1)];
				if (nx >= cand)
					break;
				cand = nx;
			}
		}
		size_t step;
		if (bestLen >= 3) {
			put_match(&w, bestLen, bestDist);
			step = (size_t)bestLen;
		} else {
			put_literal(&w, d[i]);
			step = 1;
		}
		/* every position passed enters the chains */
		for (size_t k = 0; k < step; k++, i++) {
			if (i + 3 <= n) {
				uint32_t h = hash3(d + i);
				prev[i & (WIN_SIZE - 1)] = head[h];
				head[h] = (int32_t)i;
			}
		}
	}
	put_literal(&w, 256); /* end of block */
	if (w.count)
		bits_put(&w, 0, 8 - w.count);
	free(head);
	free(prev);
	return !out->fail;
}

/* ---- PNG ---- */

static int paeth(int a, int b, int c) {
	int p = a + b - c;
	int pa = p > a ? p - a : a - p, pb = p > b ? p - b : b - p, pc = p > c ? p - c : c - p;
	if (pa <= pb && pa <= pc)
		return a;
	return pb <= pc ? b : c;
}

static void chunk(Buf* b, const char* type, const uint8_t* data, size_t n) {
	buf_u32be(b, (uint32_t)n);
	size_t at = b->n;
	buf_put(b, type, 4);
	if (n)
		buf_put(b, data, n);
	if (b->fail)
		return;
	uint32_t c = crc_update(0xFFFFFFFFu, b->p + at, 4 + n) ^ 0xFFFFFFFFu;
	buf_u32be(b, c);
}

int XePngEncode(const uint32_t* px, int stride, int w, int h, uint8_t** out, size_t* outLen) {
	crc_init();
	size_t rowBytes = (size_t)w * 3;
	size_t rawLen = (rowBytes + 1) * (size_t)h;
	uint8_t* raw = (uint8_t*)malloc(rawLen);
	uint8_t* cur = (uint8_t*)malloc(rowBytes);
	uint8_t* up = (uint8_t*)calloc(rowBytes, 1);
	uint8_t* trial = (uint8_t*)malloc(rowBytes);
	if (!raw || !cur || !up || !trial) {
		free(raw);
		free(cur);
		free(up);
		free(trial);
		return -1;
	}

	/* rows, each with the filter that leaves the smallest residue */
	for (int y = 0; y < h; y++) {
		const uint32_t* s = px + (size_t)y * stride;
		for (int x = 0; x < w; x++) {
			cur[x * 3] = (uint8_t)(s[x] >> 16);
			cur[x * 3 + 1] = (uint8_t)(s[x] >> 8);
			cur[x * 3 + 2] = (uint8_t)s[x];
		}
		uint8_t* dst = raw + (size_t)y * (rowBytes + 1);
		uint64_t best = ~0ull;
		for (int f = 0; f < 5; f++) {
			uint64_t sum = 0;
			for (size_t i = 0; i < rowBytes; i++) {
				int a = i >= 3 ? cur[i - 3] : 0, b = up[i], c = i >= 3 ? up[i - 3] : 0;
				int pred = f == 0 ? 0 : f == 1 ? a : f == 2 ? b : f == 3 ? (a + b) / 2 : paeth(a, b, c);
				uint8_t v = (uint8_t)(cur[i] - pred);
				trial[i] = v;
				sum += v < 128 ? v : 256 - v;
			}
			if (sum < best) {
				best = sum;
				dst[0] = (uint8_t)f;
				memcpy(dst + 1, trial, rowBytes);
			}
		}
		uint8_t* t = up;
		up = cur;
		cur = t;
	}
	free(cur);
	free(up);
	free(trial);

	Buf z = {NULL, 0, 0, false};
	uint8_t zh[2] = {0x78, 0x01};
	buf_put(&z, zh, 2);
	bool ok = deflate_fixed(raw, rawLen, &z);
	buf_u32be(&z, adler32(raw, rawLen));
	free(raw);
	if (!ok || z.fail) {
		free(z.p);
		return -1;
	}

	Buf f = {NULL, 0, 0, false};
	static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
	buf_put(&f, sig, 8);
	uint8_t ihdr[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
						(uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h,
						8,	/* bit depth */
						2,	/* RGB */
						0, 0, 0};
	chunk(&f, "IHDR", ihdr, 13);
	chunk(&f, "IDAT", z.p, z.n);
	chunk(&f, "IEND", NULL, 0);
	free(z.p);
	if (f.fail) {
		free(f.p);
		return -1;
	}
	*out = f.p;
	*outLen = f.n;
	return 0;
}
