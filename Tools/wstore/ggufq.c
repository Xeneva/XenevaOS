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
 * ggufq -- rewrite a GGUF with its output projection in Q4_0
 *
 *   ggufq -i IN.gguf -o OUT.gguf
 *
 * The output projection (output.weight, or token_embd.weight when the model
 * ties them) is read in full for every generated token; at Q4_0 it is about
 * half the bytes of Q8_0. Each 32-value block takes the scale that minimises
 * its squared error. Everything else is copied unchanged.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

#define T_F32  0
#define T_F16  1
#define T_Q4_0 2
#define T_Q8_0 8
#define T_Q6_K 14

typedef struct {
	char* name;
	uint32_t nd;
	uint64_t ne[4];
	uint32_t type;
	uint64_t off;
	uint64_t size;
} Tensor;

static uint8_t* buf;
static size_t buf_len, pos;

static void die(const char* m) {
	fprintf(stderr, "ggufq: %s\n", m);
	exit(1);
}

static void need(size_t n) {
	if (pos + n > buf_len)
		die("truncated file");
}

static uint32_t u32(void) {
	uint32_t v;
	need(4);
	memcpy(&v, buf + pos, 4);
	pos += 4;
	return v;
}

static uint64_t u64(void) {
	uint64_t v;
	need(8);
	memcpy(&v, buf + pos, 8);
	pos += 8;
	return v;
}

static size_t scalar_size(uint32_t t) {
	static const size_t sz[] = { 1, 1, 2, 2, 4, 4, 4, 1, 0, 0, 8, 8, 8 };
	return t < 13 ? sz[t] : 0;
}

static void skip_value(uint32_t t) {
	if (t == 8) {
		uint64_t n = u64();
		need(n);
		pos += n;
	} else if (t == 9) {
		uint32_t et = u32();
		uint64_t n = u64();
		for (uint64_t i = 0; i < n; i++)
			skip_value(et);
	} else {
		size_t s = scalar_size(t);
		if (!s)
			die("bad metadata type");
		need(s);
		pos += s;
	}
}

static float h2f(uint16_t h) {
	uint32_t sign = (uint32_t)(h & 0x8000) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF, u;
	if (e == 0) {
		if (!m) {
			u = sign;
		} else {
			e = 127 - 15 + 1;
			while (!(m & 0x400)) {
				m <<= 1;
				e--;
			}
			u = sign | (e << 23) | ((m & 0x3FF) << 13);
		}
	} else if (e == 31) {
		u = sign | 0x7F800000u | (m << 13);
	} else {
		u = sign | ((e + 127 - 15) << 23) | (m << 13);
	}
	float f;
	memcpy(&f, &u, 4);
	return f;
}

static uint16_t f2h(float f) {
	uint32_t u;
	memcpy(&u, &f, 4);
	uint32_t sign = (u >> 16) & 0x8000, e = (u >> 23) & 0xFF, m = u & 0x7FFFFF;
	int ne = (int)e - 127 + 15;
	if (e == 0xFF)
		return (uint16_t)(sign | 0x7C00 | (m ? 0x200 : 0));
	if (ne >= 31)
		return (uint16_t)(sign | 0x7C00);
	if (ne <= 0) {
		if (ne < -10)
			return (uint16_t)sign;
		m |= 0x800000;
		uint32_t sh = (uint32_t)(14 - ne), h = m >> sh, rem = m & ((1u << sh) - 1), half = 1u << (sh - 1);
		if (rem > half || (rem == half && (h & 1)))
			h++;
		return (uint16_t)(sign | h);
	}
	uint32_t h = ((uint32_t)ne << 10) | (m >> 13), rem = m & 0x1FFF;
	if (rem > 0x1000 || (rem == 0x1000 && (h & 1)))
		h++;
	return (uint16_t)(sign | h);
}

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }

static uint64_t row_bytes(uint32_t type, uint64_t n) {
	switch (type) {
	case T_F32: return n * 4;
	case T_F16: return n * 2;
	case T_Q4_0: return n / 32 * 18;
	case T_Q8_0: return n / 32 * 34;
	case T_Q6_K: return n / 256 * 210;
	}
	return 0;
}

static void dequant_row(uint32_t type, const uint8_t* w, float* y, uint64_t n) {
	switch (type) {
	case T_F32:
		memcpy(y, w, n * 4);
		return;
	case T_F16:
		for (uint64_t i = 0; i < n; i++)
			y[i] = h2f(rd16(w + 2 * i));
		return;
	case T_Q8_0:
		for (uint64_t b = 0; b < n / 32; b++, w += 34)
			for (int j = 0; j < 32; j++)
				y[b * 32 + j] = h2f(rd16(w)) * (float)(int8_t)w[2 + j];
		return;
	case T_Q4_0:
		for (uint64_t b = 0; b < n / 32; b++, w += 18)
			for (int j = 0; j < 16; j++) {
				y[b * 32 + j] = h2f(rd16(w)) * (float)((w[2 + j] & 0xF) - 8);
				y[b * 32 + j + 16] = h2f(rd16(w)) * (float)((w[2 + j] >> 4) - 8);
			}
		return;
	case T_Q6_K:
		for (uint64_t sb = 0; sb < n / 256; sb++, w += 210) {
			const uint8_t* ql = w;
			const uint8_t* qh = w + 128;
			const int8_t* sc = (const int8_t*)(w + 192);
			float d = h2f(rd16(w + 208));
			float* o = y + sb * 256;
			for (int h = 0; h < 2; h++, ql += 64, qh += 32, sc += 8, o += 128)
				for (int l = 0; l < 32; l++) {
					int is = l / 16;
					o[l] = d * sc[is] * (float)(((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32);
					o[l + 32] = d * sc[is + 2] * (float)(((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32);
					o[l + 64] = d * sc[is + 4] * (float)(((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32);
					o[l + 96] = d * sc[is + 6] * (float)(((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32);
				}
		}
		return;
	}
	die("unsupported source type for the output projection");
}

/* error of one block at scale d (stored as fp16), with its codes */
static double q4_try(const float* x, float d, uint8_t* q) {
	float dh = h2f(f2h(d));
	double err = 0.0;
	for (int j = 0; j < 32; j++) {
		int v = dh != 0.0f ? (int)lrintf(x[j] / dh) + 8 : 8;
		v = v < 0 ? 0 : v > 15 ? 15 : v;
		q[j] = (uint8_t)v;
		double e = x[j] - dh * (float)(v - 8);
		err += e * e;
	}
	return err;
}

static void quant_q4_0_block(const float* x, uint8_t* out) {
	float amax = 0.0f, max = 0.0f;
	for (int j = 0; j < 32; j++)
		if (fabsf(x[j]) > amax) {
			amax = fabsf(x[j]);
			max = x[j];
		}
	uint8_t best_q[32], q[32];
	float best_d = max / -8.0f;
	double best = q4_try(x, best_d, best_q);
	for (int k = -12; k <= 12 && amax > 0.0f; k++) {
		for (int side = 0; side < 2; side++) {
			float d = (side ? max / 7.0f : max / -8.0f) * (1.0f + 0.02f * (float)k);
			double e = q4_try(x, d, q);
			if (e < best) {
				best = e;
				best_d = d;
				memcpy(best_q, q, 32);
			}
		}
	}
	uint16_t dh = f2h(best_d);
	out[0] = (uint8_t)dh;
	out[1] = (uint8_t)(dh >> 8);
	for (int j = 0; j < 16; j++)
		out[2 + j] = (uint8_t)(best_q[j] | (best_q[j + 16] << 4));
}

static uint8_t* load_file(const char* path, size_t* len) {
	FILE* f = fopen(path, "rb");
	if (!f)
		die("cannot open input");
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* p = (uint8_t*)malloc((size_t)n);
	if (!p || fread(p, 1, (size_t)n, f) != (size_t)n)
		die("cannot read input");
	fclose(f);
	*len = (size_t)n;
	return p;
}

static void pad(FILE* f, uint64_t* at, uint64_t align) {
	static const uint8_t zero[4096];
	uint64_t n = (align - *at % align) % align;
	fwrite(zero, 1, n, f);
	*at += n;
}

int main(int argc, char** argv) {
	const char *in = NULL, *outp = NULL;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-i") && i + 1 < argc)
			in = argv[++i];
		else if (!strcmp(argv[i], "-o") && i + 1 < argc)
			outp = argv[++i];
		else
			die("usage: ggufq -i IN.gguf -o OUT.gguf");
	}
	if (!in || !outp)
		die("usage: ggufq -i IN.gguf -o OUT.gguf");

	buf = load_file(in, &buf_len);
	if (buf_len < 24 || memcmp(buf, "GGUF", 4))
		die("not a GGUF file");
	pos = 4;
	uint32_t version = u32();
	uint64_t n_t = u64(), n_kv = u64();
	if (version < 2 || n_t > 65536 || n_kv > 65536)
		die("unsupported GGUF header");

	size_t kv_start = pos;
	uint64_t align = 32;
	for (uint64_t i = 0; i < n_kv; i++) {
		uint64_t kl = u64();
		need(kl);
		int is_align = kl == 17 && !memcmp(buf + pos, "general.alignment", 17);
		pos += kl;
		uint32_t t = u32();
		if (is_align && t == 4) {
			align = u32();
			continue;
		}
		skip_value(t);
	}
	size_t kv_end = pos;

	Tensor* ts = (Tensor*)calloc(n_t, sizeof(Tensor));
	int head = -1, has_output = 0;
	for (uint64_t i = 0; i < n_t; i++) {
		uint64_t nl = u64();
		need(nl);
		ts[i].name = (char*)calloc(1, nl + 1);
		memcpy(ts[i].name, buf + pos, nl);
		pos += nl;
		ts[i].nd = u32();
		if (ts[i].nd < 1 || ts[i].nd > 4)
			die("bad tensor rank");
		for (uint32_t d = 0; d < ts[i].nd; d++)
			ts[i].ne[d] = u64();
		ts[i].type = u32();
		ts[i].off = u64();
		if (!strcmp(ts[i].name, "output.weight"))
			has_output = 1;
	}
	size_t data = (pos + align - 1) / align * align;
	for (uint64_t i = 0; i < n_t; i++)
		if (!strcmp(ts[i].name, has_output ? "output.weight" : "token_embd.weight"))
			head = (int)i;
	if (head < 0)
		die("no output projection");
	for (uint64_t i = 0; i < n_t; i++) {
		uint64_t n = 1;
		for (uint32_t d = 0; d < ts[i].nd; d++)
			n *= ts[i].ne[d];
		uint64_t rb = row_bytes(ts[i].type, ts[i].ne[0]);
		ts[i].size = (int)i == head || rb ? rb * (n / ts[i].ne[0]) : 0;
		if (!ts[i].size) {
			/* a type this tool does not decode: size it from the next offset */
			uint64_t next = buf_len - data;
			for (uint64_t j = 0; j < n_t; j++)
				if (ts[j].off > ts[i].off && ts[j].off < next)
					next = ts[j].off;
			ts[i].size = next - ts[i].off;
		}
		if (data + ts[i].off + ts[i].size > buf_len)
			die("tensor data past the end of the file");
	}

	Tensor* H = &ts[head];
	uint64_t cols = H->ne[0], rows = H->nd > 1 ? H->ne[1] : 1;
	if (cols % 32)
		die("output projection width is not a multiple of 32");
	if (H->type == T_Q4_0) {
		fprintf(stderr, "ggufq: %s is already Q4_0\n", H->name);
	}

	FILE* f = fopen(outp, "wb");
	if (!f)
		die("cannot create output");
	uint64_t at = 0;
	fwrite(buf, 1, 4, f);
	fwrite(&version, 4, 1, f);
	fwrite(&n_t, 8, 1, f);
	fwrite(&n_kv, 8, 1, f);
	fwrite(buf + kv_start, 1, kv_end - kv_start, f);
	at = 24 + (kv_end - kv_start);

	uint64_t off = 0;
	uint64_t* new_off = (uint64_t*)calloc(n_t, 8);
	for (uint64_t i = 0; i < n_t; i++) {
		new_off[i] = off;
		uint64_t sz = (int)i == head ? rows * row_bytes(T_Q4_0, cols) : ts[i].size;
		off = (off + sz + align - 1) / align * align;
	}
	for (uint64_t i = 0; i < n_t; i++) {
		uint64_t nl = strlen(ts[i].name);
		uint32_t type = (int)i == head ? T_Q4_0 : ts[i].type;
		fwrite(&nl, 8, 1, f);
		fwrite(ts[i].name, 1, nl, f);
		fwrite(&ts[i].nd, 4, 1, f);
		fwrite(ts[i].ne, 8, ts[i].nd, f);
		fwrite(&type, 4, 1, f);
		fwrite(&new_off[i], 8, 1, f);
		at += 8 + nl + 4 + 8ull * ts[i].nd + 4 + 8;
	}
	pad(f, &at, align);

	float* row = (float*)malloc(cols * sizeof(float));
	uint8_t* qrow = (uint8_t*)malloc(row_bytes(T_Q4_0, cols));
	double err = 0.0, energy = 0.0;
	uint64_t base = at;
	for (uint64_t i = 0; i < n_t; i++) {
		at = base + new_off[i];
		fseek(f, (long)at, SEEK_SET);
		if ((int)i != head) {
			fwrite(buf + data + ts[i].off, 1, ts[i].size, f);
			continue;
		}
		uint64_t src_rb = row_bytes(H->type, cols);
		for (uint64_t r = 0; r < rows; r++) {
			dequant_row(H->type, buf + data + H->off + r * src_rb, row, cols);
			for (uint64_t b = 0; b < cols / 32; b++)
				quant_q4_0_block(row + b * 32, qrow + b * 18);
			fwrite(qrow, 1, row_bytes(T_Q4_0, cols), f);
			static float back[65536];
			if (cols <= 65536) {
				dequant_row(T_Q4_0, qrow, back, cols);
				for (uint64_t c = 0; c < cols; c++) {
					err += (double)(row[c] - back[c]) * (row[c] - back[c]);
					energy += (double)row[c] * row[c];
				}
			}
		}
	}
	uint64_t end = base + off;
	fseek(f, 0, SEEK_END);
	if ((uint64_t)ftell(f) < end) {
		at = (uint64_t)ftell(f);
		pad(f, &at, align);
	}
	if (fclose(f))
		die("write failed");
	fprintf(stderr, "ggufq: %s %llu x %llu %s -> Q4_0 (%.1f MiB -> %.1f MiB), relative error %.4f\n", H->name,
		(unsigned long long)rows, (unsigned long long)cols,
		H->type == T_Q8_0 ? "Q8_0" : H->type == T_Q6_K ? "Q6_K" : H->type == T_F16 ? "F16" : H->type == T_F32 ? "F32" : "Q4_0",
		(double)H->size / 1048576.0, (double)(rows * row_bytes(T_Q4_0, cols)) / 1048576.0,
		energy > 0 ? sqrt(err / energy) : 0.0);
	return 0;
}
