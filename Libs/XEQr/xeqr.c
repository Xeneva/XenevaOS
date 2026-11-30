/*
 * xeqr.c -- a small QR code encoder (ISO/IEC 18004), byte mode only,
 * versions 1-10, error correction level L or M, automatic mask choice.
 *
 * Layout and arithmetic follow the standard; the structure (function
 * patterns first, zigzag data placement, penalty-scored masks) is the usual
 * one. Coordinates are (x = column, y = row).
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */
#include "xeqr.h"

/* per version 1..10 (index 0 unused), for L and M */
static const uint8_t k_ecc_per_block[2][XEQR_MAX_VERSION + 1] = {
	{0, 7, 10, 15, 20, 26, 18, 20, 24, 30, 18},   /* L */
	{0, 10, 16, 26, 18, 24, 16, 18, 22, 22, 26},  /* M */
};
static const uint8_t k_num_blocks[2][XEQR_MAX_VERSION + 1] = {
	{0, 1, 1, 1, 1, 1, 2, 2, 2, 2, 4},   /* L */
	{0, 1, 1, 1, 2, 2, 4, 4, 4, 5, 5},   /* M */
};
/* format information: the two ECC bits of each level */
static const uint8_t k_ecc_format_bits[2] = {1, 0};

#define MAX_CODEWORDS 346   /* version 10: 2768 raw data modules / 8 */

typedef struct {
	int size;
	uint8_t* m;                                       /* caller's grid */
	uint8_t fn[XEQR_MAX_SIZE * XEQR_MAX_SIZE];        /* function module */
} Qr;

static int raw_data_modules(int ver) {
	int r = (16 * ver + 128) * ver + 64;
	if (ver >= 2) {
		int na = ver / 7 + 2;
		r -= (25 * na - 10) * na - 55;
		if (ver >= 7)
			r -= 36;
	}
	return r;
}

static int data_codewords(int ver, int ecc) {
	return raw_data_modules(ver) / 8 - k_ecc_per_block[ecc][ver] * k_num_blocks[ecc][ver];
}

static void set_fn(Qr* q, int x, int y, int dark) {
	q->m[y * q->size + x] = (uint8_t)(dark ? 1 : 0);
	q->fn[y * q->size + x] = 1;
}

static int align_positions(int ver, int* pos) {
	if (ver == 1)
		return 0;
	int na = ver / 7 + 2;
	int step = (ver * 4 + na * 2 + 1) / (na * 2 - 2) * 2;
	int p = ver * 4 + 10;
	for (int i = na - 1; i >= 1; i--, p -= step)
		pos[i] = p;
	pos[0] = 6;
	return na;
}

static void draw_finder(Qr* q, int cx, int cy) {
	for (int dy = -4; dy <= 4; dy++)
		for (int dx = -4; dx <= 4; dx++) {
			int x = cx + dx, y = cy + dy;
			if (x < 0 || y < 0 || x >= q->size || y >= q->size)
				continue;
			int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
			int d = ax > ay ? ax : ay;
			set_fn(q, x, y, d != 2 && d != 4);
		}
}

static void draw_align(Qr* q, int cx, int cy) {
	for (int dy = -2; dy <= 2; dy++)
		for (int dx = -2; dx <= 2; dx++) {
			int ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
			int d = ax > ay ? ax : ay;
			set_fn(q, cx + dx, cy + dy, d != 1);
		}
}

static void draw_format(Qr* q, int ecc, int mask) {
	int data = k_ecc_format_bits[ecc] << 3 | mask;
	int rem = data;
	for (int i = 0; i < 10; i++)
		rem = (rem << 1) ^ ((rem >> 9) * 0x537);
	int bits = (data << 10 | rem) ^ 0x5412;
	int s = q->size;
	/* around the top left finder */
	for (int i = 0; i <= 5; i++)
		set_fn(q, 8, i, (bits >> i) & 1);
	set_fn(q, 8, 7, (bits >> 6) & 1);
	set_fn(q, 8, 8, (bits >> 7) & 1);
	set_fn(q, 7, 8, (bits >> 8) & 1);
	for (int i = 9; i < 15; i++)
		set_fn(q, 14 - i, 8, (bits >> i) & 1);
	/* the second copy, split between the other two finders */
	for (int i = 0; i < 8; i++)
		set_fn(q, s - 1 - i, 8, (bits >> i) & 1);
	for (int i = 8; i < 15; i++)
		set_fn(q, 8, s - 15 + i, (bits >> i) & 1);
	set_fn(q, 8, s - 8, 1);   /* always dark */
}

static void draw_version(Qr* q, int ver) {
	if (ver < 7)
		return;
	int rem = ver;
	for (int i = 0; i < 12; i++)
		rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
	long bits = (long)ver << 12 | rem;
	for (int i = 0; i < 18; i++) {
		int bit = (int)((bits >> i) & 1);
		int a = q->size - 11 + i % 3, b = i / 3;
		set_fn(q, a, b, bit);
		set_fn(q, b, a, bit);
	}
}

static void draw_function_patterns(Qr* q, int ver, int ecc) {
	int s = q->size;
	for (int i = 0; i < s; i++) {
		set_fn(q, 6, i, i % 2 == 0);
		set_fn(q, i, 6, i % 2 == 0);
	}
	draw_finder(q, 3, 3);
	draw_finder(q, s - 4, 3);
	draw_finder(q, 3, s - 4);
	int pos[7];
	int na = align_positions(ver, pos);
	for (int i = 0; i < na; i++)
		for (int j = 0; j < na; j++) {
			if ((i == 0 && j == 0) || (i == 0 && j == na - 1) || (i == na - 1 && j == 0))
				continue;   /* the finders sit there */
			draw_align(q, pos[i], pos[j]);
		}
	draw_format(q, ecc, 0);   /* reserves the cells; the real mask comes later */
	draw_version(q, ver);
}

/* GF(256) with the QR polynomial x^8 + x^4 + x^3 + x^2 + 1 */
static uint8_t gf_mul(uint8_t x, uint8_t y) {
	int z = 0;
	for (int i = 7; i >= 0; i--) {
		z = (z << 1) ^ ((z >> 7) * 0x11D);
		z ^= ((y >> i) & 1) * x;
	}
	return (uint8_t)z;
}

static void rs_divisor(int degree, uint8_t* out) {
	for (int i = 0; i < degree; i++)
		out[i] = 0;
	out[degree - 1] = 1;
	uint8_t root = 1;
	for (int i = 0; i < degree; i++) {
		for (int j = 0; j < degree; j++) {
			out[j] = gf_mul(out[j], root);
			if (j + 1 < degree)
				out[j] ^= out[j + 1];
		}
		root = gf_mul(root, 0x02);
	}
}

static void rs_remainder(const uint8_t* data, int len, const uint8_t* div, int degree, uint8_t* out) {
	for (int i = 0; i < degree; i++)
		out[i] = 0;
	for (int k = 0; k < len; k++) {
		uint8_t f = data[k] ^ out[0];
		for (int i = 0; i + 1 < degree; i++)
			out[i] = out[i + 1];
		out[degree - 1] = 0;
		for (int i = 0; i < degree; i++)
			out[i] ^= gf_mul(div[i], f);
	}
}

/* data codewords -> interleaved data + error correction codewords */
static int add_ecc_interleave(const uint8_t* data, int ver, int ecc, uint8_t* out) {
	int nb = k_num_blocks[ecc][ver];
	int el = k_ecc_per_block[ecc][ver];
	int raw = raw_data_modules(ver) / 8;
	int nshort = nb - raw % nb;
	int short_len = raw / nb;   /* data + ecc of a short block */
	static uint8_t blocks[8][MAX_CODEWORDS / 2 + 32];
	uint8_t div[32], rem[32];
	rs_divisor(el, div);
	int k = 0;
	for (int i = 0; i < nb; i++) {
		int dl = short_len - el + (i < nshort ? 0 : 1);
		int o = 0;
		for (int j = 0; j < dl; j++)
			blocks[i][o++] = data[k + j];
		rs_remainder(data + k, dl, div, el, rem);
		k += dl;
		if (i < nshort)
			blocks[i][o++] = 0;   /* placeholder, skipped below */
		for (int j = 0; j < el; j++)
			blocks[i][o++] = rem[j];
	}
	int n = 0;
	for (int i = 0; i < short_len + 1; i++)
		for (int j = 0; j < nb; j++)
			if (i != short_len - el || j >= nshort)
				out[n++] = blocks[j][i];
	return n;
}

static void place_codewords(Qr* q, const uint8_t* cw, int n) {
	int s = q->size;
	int i = 0;
	for (int right = s - 1; right >= 1; right -= 2) {
		if (right == 6)
			right = 5;   /* skip the vertical timing column */
		for (int v = 0; v < s; v++)
			for (int j = 0; j < 2; j++) {
				int x = right - j;
				int up = ((right + 1) & 2) == 0;
				int y = up ? s - 1 - v : v;
				if (q->fn[y * s + x])
					continue;
				if (i < n * 8) {
					q->m[y * s + x] = (cw[i >> 3] >> (7 - (i & 7))) & 1;
					i++;
				}   /* remainder bits stay light */
			}
	}
}

static int mask_bit(int mask, int x, int y) {
	switch (mask) {
	case 0: return (x + y) % 2 == 0;
	case 1: return y % 2 == 0;
	case 2: return x % 3 == 0;
	case 3: return (x + y) % 3 == 0;
	case 4: return (x / 3 + y / 2) % 2 == 0;
	case 5: return x * y % 2 + x * y % 3 == 0;
	case 6: return (x * y % 2 + x * y % 3) % 2 == 0;
	default: return ((x + y) % 2 + x * y % 3) % 2 == 0;
	}
}

static void apply_mask(Qr* q, int mask) {
	int s = q->size;
	for (int y = 0; y < s; y++)
		for (int x = 0; x < s; x++)
			if (!q->fn[y * s + x] && mask_bit(mask, x, y))
				q->m[y * s + x] ^= 1;
}

static int get(const Qr* q, int x, int y) {
	return q->m[y * q->size + x];
}

/* the standard's four penalty rules; any mask decodes, this only picks the
 * one scanners find easiest */
static long penalty(const Qr* q) {
	int s = q->size;
	long p = 0;
	/* 1: runs of five or more in a row or column */
	for (int pass = 0; pass < 2; pass++)
		for (int a = 0; a < s; a++) {
			int run = 1;
			for (int b = 1; b < s; b++) {
				int c0 = pass ? get(q, a, b - 1) : get(q, b - 1, a);
				int c1 = pass ? get(q, a, b) : get(q, b, a);
				if (c0 == c1) {
					run++;
					if (run == 5)
						p += 3;
					else if (run > 5)
						p++;
				} else {
					run = 1;
				}
			}
		}
	/* 2: 2x2 blocks of one colour */
	for (int y = 0; y + 1 < s; y++)
		for (int x = 0; x + 1 < s; x++) {
			int c = get(q, x, y);
			if (c == get(q, x + 1, y) && c == get(q, x, y + 1) && c == get(q, x + 1, y + 1))
				p += 3;
		}
	/* 3: finder-like 1:1:3:1:1 with four light modules on one side */
	static const uint8_t pat_a[11] = {1, 0, 1, 1, 1, 0, 1, 0, 0, 0, 0};
	static const uint8_t pat_b[11] = {0, 0, 0, 0, 1, 0, 1, 1, 1, 0, 1};
	for (int pass = 0; pass < 2; pass++)
		for (int a = 0; a < s; a++)
			for (int b = 0; b + 11 <= s; b++) {
				int ma = 1, mb = 1;
				for (int k = 0; k < 11 && (ma || mb); k++) {
					int c = pass ? get(q, a, b + k) : get(q, b + k, a);
					if (c != pat_a[k])
						ma = 0;
					if (c != pat_b[k])
						mb = 0;
				}
				p += 40 * (ma + mb);
			}
	/* 4: balance of dark and light */
	int dark = 0, total = s * s;
	for (int i = 0; i < total; i++)
		dark += q->m[i];
	int diff = dark * 20 - total * 10;
	if (diff < 0)
		diff = -diff;
	int k = (diff + total - 1) / total - 1;
	if (k > 0)
		p += 10 * k;
	return p;
}

int xeqr_encode(const uint8_t* data, int len, int ecc, uint8_t* modules) {
	static Qr q;
	static uint8_t cw[MAX_CODEWORDS], all[MAX_CODEWORDS];
	if (ecc != XEQR_ECC_L && ecc != XEQR_ECC_M)
		ecc = XEQR_ECC_M;
	if (len < 0)
		return -1;
	int ver;
	for (ver = 1; ver <= XEQR_MAX_VERSION; ver++) {
		int count_bits = ver <= 9 ? 8 : 16;
		if (4 + count_bits + len * 8 <= data_codewords(ver, ecc) * 8)
			break;
	}
	if (ver > XEQR_MAX_VERSION)
		return -1;

	/* bit stream: mode 0100, count, bytes, terminator, padding */
	int cap = data_codewords(ver, ecc);
	int count_bits = ver <= 9 ? 8 : 16;
	int nbits = 0;
	for (int i = 0; i < cap; i++)
		cw[i] = 0;
#define PUT(val, n)                                                    \
	do {                                                               \
		for (int b_ = (n) - 1; b_ >= 0; b_--, nbits++)                 \
			if (((val) >> b_) & 1)                                     \
				cw[nbits >> 3] |= (uint8_t)(0x80 >> (nbits & 7));      \
	} while (0)
	PUT(4, 4);
	PUT(len, count_bits);
	for (int i = 0; i < len; i++)
		PUT(data[i], 8);
	int term = cap * 8 - nbits;
	if (term > 4)
		term = 4;
	nbits += term;
	nbits = (nbits + 7) & ~7;
	for (int i = nbits / 8, pad = 0xEC; i < cap; i++, pad ^= 0xEC ^ 0x11)
		cw[i] = (uint8_t)pad;
#undef PUT

	int n = add_ecc_interleave(cw, ver, ecc, all);

	q.size = ver * 4 + 17;
	q.m = modules;
	for (int i = 0; i < q.size * q.size; i++) {
		q.m[i] = 0;
		q.fn[i] = 0;
	}
	draw_function_patterns(&q, ver, ecc);
	place_codewords(&q, all, n);

	int best = 0;
	long best_p = -1;
	for (int mask = 0; mask < 8; mask++) {
		apply_mask(&q, mask);
		draw_format(&q, ecc, mask);
		long p = penalty(&q);
		if (best_p < 0 || p < best_p) {
			best_p = p;
			best = mask;
		}
		apply_mask(&q, mask);   /* XOR again: undo */
	}
	apply_mask(&q, best);
	draw_format(&q, ecc, best);
	return q.size;
}
