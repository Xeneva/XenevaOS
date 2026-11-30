/*
 * quant.c -- GGML tensor formats: row sizes, dequantization and dot
 * products against activations.
 *
 * Supported: F32, F16, BF16, Q4_0, Q4_1, Q5_0, Q5_1, Q8_0 (32-element
 * blocks) and the k-quants Q4_K, Q5_K, Q6_K (256-element super-blocks).
 * Block layouts follow ggml (ggml-common.h / ggml-quants.c).
 *
 * Every integer format is reduced to one shape: int8 values v, a scale per
 * 16 elements d16 and (for the formats with a minimum) a per-32 offset m32:
 *
 *      w[i] = d16[i / 16] * v[i] + m32[i / 32]
 *
 * Activations are quantized per 32 (llama.cpp's Q8_0 scheme: xq int8, scale
 * xd) and their exact float sums kept per 32 (xs), so a row dot product is
 *
 *      sum_b xd[b] * (d16 * <v, xq>)_b  +  sum_b m32[b] * xs[b]
 *
 * with all the work in int8 x int8 -> int32 dot products. A row is unpacked
 * once and then dotted with every activation vector of a batch. Q8_0 and
 * Q4_0 (the common cases) skip the unpack and read the blocks directly.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdlib.h>
#include <string.h>
#include "llm.h"
/*
 * Hand-written NEON kernels (-DQ_NEON_KERNELS, on by default in the
 * Makefile, NEON=0 turns them off). Under QEMU TCG the plain C loops below,
 * which clang auto-vectorizes anyway, ran ~20% faster; real Cortex-A53
 * numbers decide which path stays the default.
 */
#if defined(__aarch64__) && defined(__ARM_NEON) && defined(Q_NEON_KERNELS)
#include <arm_neon.h>
#define Q_NEON 1
#endif

float g_h2f[65536];

static float h2f_slow(uint16_t h) {
	uint32_t s = (uint32_t)(h >> 15) << 31, e = (h >> 10) & 0x1F, m = h & 0x3FF, f;
	if (e == 0) {
		if (!m) {
			f = s;
		} else {
			e = 113;
			while (!(m & 0x400)) {
				m <<= 1;
				e--;
			}
			f = s | (e << 23) | ((m & 0x3FF) << 13);
		}
	} else if (e == 31) {
		f = s | 0x7F800000u | (m << 13);
	} else {
		f = s | ((e + 112) << 23) | (m << 13);
	}
	float r;
	__builtin_memcpy(&r, &f, 4);
	return r;
}

void quant_init(void) {
	if (g_h2f[0x3C00] == 1.0f)
		return;
	for (uint32_t i = 0; i < 65536; i++)
		g_h2f[i] = h2f_slow((uint16_t)i);
}

static inline uint16_t rd16(const uint8_t* p) { uint16_t v; __builtin_memcpy(&v, p, 2); return v; }
static inline uint32_t rd32(const uint8_t* p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
static inline float H(const uint8_t* p) { return g_h2f[rd16(p)]; }
static inline float bf2f(uint16_t b) { uint32_t f = (uint32_t)b << 16; float r; __builtin_memcpy(&r, &f, 4); return r; }

typedef struct QInfo {
	uint32_t block;   /* elements per block */
	uint32_t bytes;   /* bytes per block */
	const char* name;
} QInfo;

static const QInfo* qinfo(uint32_t type) {
	static const QInfo f32 = { 1, 4, "F32" }, f16 = { 1, 2, "F16" }, bf16 = { 1, 2, "BF16" },
		q4_0 = { 32, 18, "Q4_0" }, q4_1 = { 32, 20, "Q4_1" }, q5_0 = { 32, 22, "Q5_0" },
		q5_1 = { 32, 24, "Q5_1" }, q8_0 = { 32, 34, "Q8_0" }, q4_k = { 256, 144, "Q4_K" },
		q5_k = { 256, 176, "Q5_K" }, q6_k = { 256, 210, "Q6_K" };
	switch (type) {
	case GT_F32: return &f32;
	case GT_F16: return &f16;
	case GT_BF16: return &bf16;
	case GT_Q4_0: return &q4_0;
	case GT_Q4_1: return &q4_1;
	case GT_Q5_0: return &q5_0;
	case GT_Q5_1: return &q5_1;
	case GT_Q8_0: return &q8_0;
	case GT_Q4_K: return &q4_k;
	case GT_Q5_K: return &q5_k;
	case GT_Q6_K: return &q6_k;
	default: return NULL;
	}
}

uint64_t quant_row_bytes(uint32_t type, uint64_t cols) {
	const QInfo* q = qinfo(type);
	if (!q || cols % q->block)
		return 0;
	return cols / q->block * q->bytes;
}

const char* quant_name(uint32_t type) {
	const QInfo* q = qinfo(type);
	if (q)
		return q->name;
	switch (type) {
	case 9: return "Q8_1";
	case 10: return "Q2_K";
	case 11: return "Q3_K";
	case 15: return "Q8_K";
	case 16: case 17: case 18: case 19: case 20: case 21: case 22: case 23: return "IQ*";
	default: return "?";
	}
}

/* ---- activations ---- */

void quant_x(const float* x, uint64_t n, int8_t* q, float* d, float* s) {
#ifdef Q_NEON
	for (uint64_t b = 0; b < n / 32; b++) {
		const float* xb = x + b * 32;
		float32x4_t v[8], amax = vdupq_n_f32(0), sum = vdupq_n_f32(0);
		for (int k = 0; k < 8; k++) {
			v[k] = vld1q_f32(xb + 4 * k);
			amax = vmaxq_f32(amax, vabsq_f32(v[k]));
			sum = vaddq_f32(sum, v[k]);
		}
		float scale = vmaxvq_f32(amax) / 127.0f;
		float inv = scale > 0.0f ? 1.0f / scale : 0.0f;
		d[b] = scale;
		s[b] = vaddvq_f32(sum);
		int16x8_t h[4];
		for (int k = 0; k < 4; k++)
			h[k] = vcombine_s16(vqmovn_s32(vcvtaq_s32_f32(vmulq_n_f32(v[2 * k], inv))),
				vqmovn_s32(vcvtaq_s32_f32(vmulq_n_f32(v[2 * k + 1], inv))));
		vst1q_s8(q + b * 32, vcombine_s8(vqmovn_s16(h[0]), vqmovn_s16(h[1])));
		vst1q_s8(q + b * 32 + 16, vcombine_s8(vqmovn_s16(h[2]), vqmovn_s16(h[3])));
	}
	return;
#endif
	for (uint64_t b = 0; b < n / 32; b++) {
		const float* xb = x + b * 32;
		float amax = 0.0f, sum = 0.0f;
		for (int j = 0; j < 32; j++) {
			float a = xb[j] < 0 ? -xb[j] : xb[j];
			if (a > amax)
				amax = a;
			sum += xb[j];
		}
		float scale = amax / 127.0f;
		float inv = scale > 0.0f ? 1.0f / scale : 0.0f;
		d[b] = scale;
		s[b] = sum;
		for (int j = 0; j < 32; j++) {
			float v = xb[j] * inv;
			q[b * 32 + j] = (int8_t)(v < 0 ? v - 0.5f : v + 0.5f);
		}
	}
}

/* ---- int8 dot products ---- */

#ifdef Q_NEON
/* ARMv8.0 NEON (no SDOT on the Cortex-A53/A72): widen to int16, pairwise
 * accumulate to int32. |v * xq| <= 128 * 127 fits int16 */
static float dot_f32(const float* w, const float* x, uint64_t n) {
	float32x4_t a0 = vdupq_n_f32(0), a1 = vdupq_n_f32(0);
	uint64_t i = 0;
	for (; i + 8 <= n; i += 8) {
		a0 = vfmaq_f32(a0, vld1q_f32(w + i), vld1q_f32(x + i));
		a1 = vfmaq_f32(a1, vld1q_f32(w + i + 4), vld1q_f32(x + i + 4));
	}
	float s = vaddvq_f32(vaddq_f32(a0, a1));
	for (; i < n; i++)
		s += w[i] * x[i];
	return s;
}

/*
 * Block kernels keep each 32-block's sum as an int32x4 of partials, reduce
 * four blocks at once with pairwise adds, and do the float part (convert,
 * scale, accumulate) as one vector op per four blocks. Two int8 products
 * share an int16 lane (vmlal): |w * x| <= 128 * 127, so two fit.
 */
#if defined(__ARM_FEATURE_DOTPROD)
/* ARMv8.2 dot product (Cortex-A76, Raspberry Pi 5): SDOT multiplies four
 * int8 pairs and adds them into each int32 lane, 16 products per
 * instruction and no int16 stage. Same partial sums contract: the four
 * lanes add up to the block's dot product. */
static inline int32x4_t blk32(int8x16_t w0, int8x16_t w1, const int8_t* xq) {
	int32x4_t s = vdotq_s32(vdupq_n_s32(0), w0, vld1q_s8(xq));
	return vdotq_s32(s, w1, vld1q_s8(xq + 16));
}

static inline int32x4_t blk16(const int8_t* v, const int8_t* xq) {
	return vdotq_s32(vdupq_n_s32(0), vld1q_s8(v), vld1q_s8(xq));
}
#else
static inline int32x4_t blk32(int8x16_t w0, int8x16_t w1, const int8_t* xq) {
	int8x16_t x0 = vld1q_s8(xq), x1 = vld1q_s8(xq + 16);
	int16x8_t p0 = vmlal_s8(vmull_s8(vget_low_s8(w0), vget_low_s8(x0)), vget_low_s8(w1), vget_low_s8(x1));
	int16x8_t p1 = vmlal_high_s8(vmull_high_s8(w0, x0), w1, x1);
	return vpadalq_s16(vpaddlq_s16(p0), p1);
}

static inline int32x4_t blk16(const int8_t* v, const int8_t* xq) {
	int8x16_t a = vld1q_s8(v), b = vld1q_s8(xq);
	return vpaddlq_s16(vmlal_high_s8(vmull_s8(vget_low_s8(a), vget_low_s8(b)), a, b));
}
#endif

/* four blocks' partials -> [total0, total1, total2, total3] */
static inline int32x4_t red4(int32x4_t a, int32x4_t b, int32x4_t c, int32x4_t d) {
	return vpaddq_s32(vpaddq_s32(a, b), vpaddq_s32(c, d));
}

static inline int32x4_t q8_blk(const uint8_t* w, const int8_t* xq) {
	return blk32(vld1q_s8((const int8_t*)(w + 2)), vld1q_s8((const int8_t*)(w + 18)), xq);
}

static inline int32x4_t q4_blk(const uint8_t* w, const int8_t* xq) {
	uint8x16_t q = vld1q_u8(w + 2);
	int8x16_t lo = vsubq_s8(vreinterpretq_s8_u8(vandq_u8(q, vdupq_n_u8(0x0F))), vdupq_n_s8(8));
	int8x16_t hi = vsubq_s8(vreinterpretq_s8_u8(vshrq_n_u8(q, 4)), vdupq_n_s8(8));
	return blk32(lo, hi, xq);
}

static float dot_q8_0(const uint8_t* w, const int8_t* xq, const float* xd, uint64_t nb) {
	float32x4_t acc = vdupq_n_f32(0);
	uint64_t b = 0;
	for (; b + 4 <= nb; b += 4, w += 4 * 34, xq += 128) {
		int32x4_t s = red4(q8_blk(w, xq), q8_blk(w + 34, xq + 32), q8_blk(w + 68, xq + 64), q8_blk(w + 102, xq + 96));
		float dw[4] = { H(w), H(w + 34), H(w + 68), H(w + 102) };
		acc = vfmaq_f32(acc, vcvtq_f32_s32(s), vmulq_f32(vld1q_f32(dw), vld1q_f32(xd + b)));
	}
	float sum = vaddvq_f32(acc);
	for (; b < nb; b++, w += 34, xq += 32)
		sum += (float)vaddvq_s32(q8_blk(w, xq)) * H(w) * xd[b];
	return sum;
}

static float dot_q4_0(const uint8_t* w, const int8_t* xq, const float* xd, uint64_t nb) {
	float32x4_t acc = vdupq_n_f32(0);
	uint64_t b = 0;
	for (; b + 4 <= nb; b += 4, w += 4 * 18, xq += 128) {
		int32x4_t s = red4(q4_blk(w, xq), q4_blk(w + 18, xq + 32), q4_blk(w + 36, xq + 64), q4_blk(w + 54, xq + 96));
		float dw[4] = { H(w), H(w + 18), H(w + 36), H(w + 54) };
		acc = vfmaq_f32(acc, vcvtq_f32_s32(s), vmulq_f32(vld1q_f32(dw), vld1q_f32(xd + b)));
	}
	float sum = vaddvq_f32(acc);
	for (; b < nb; b++, w += 18, xq += 32)
		sum += (float)vaddvq_s32(q4_blk(w, xq)) * H(w) * xd[b];
	return sum;
}

/* unpacked rows: scale per 32 (d16[2b]), optional per-32 minimum */
static float dot_int(const QScratch* s, const QVec* x, uint64_t nb, int with_min) {
	float32x4_t acc = vdupq_n_f32(0);
	const int8_t* v = s->v;
	const int8_t* q = x->q;
	uint64_t b = 0;
	for (; b + 4 <= nb; b += 4, v += 128, q += 128) {
		int32x4_t t = red4(blk32(vld1q_s8(v), vld1q_s8(v + 16), q), blk32(vld1q_s8(v + 32), vld1q_s8(v + 48), q + 32),
			blk32(vld1q_s8(v + 64), vld1q_s8(v + 80), q + 64), blk32(vld1q_s8(v + 96), vld1q_s8(v + 112), q + 96));
		float32x4_t d = vld2q_f32(s->d16 + 2 * b).val[0];   /* d16[2b], d16[2b+2], ... */
		acc = vfmaq_f32(acc, vcvtq_f32_s32(t), vmulq_f32(d, vld1q_f32(x->d + b)));
		if (with_min)
			acc = vfmaq_f32(acc, vld1q_f32(s->m32 + b), vld1q_f32(x->s + b));
	}
	float sum = vaddvq_f32(acc);
	for (; b < nb; b++, v += 32, q += 32) {
		sum += (float)vaddvq_s32(blk32(vld1q_s8(v), vld1q_s8(v + 16), q)) * s->d16[2 * b] * x->d[b];
		if (with_min)
			sum += s->m32[b] * x->s[b];
	}
	return sum;
}

/* unpacked rows with a scale per 16 (Q6_K) */
static float dot_int16(const QScratch* s, const QVec* x, uint64_t nb) {
	float32x4_t acc = vdupq_n_f32(0);
	const int8_t* v = s->v;
	const int8_t* q = x->q;
	uint64_t b = 0;
	for (; b + 4 <= nb; b += 4, v += 128, q += 128) {
		int32x4_t lo = red4(blk16(v, q), blk16(v + 32, q + 32), blk16(v + 64, q + 64), blk16(v + 96, q + 96));
		int32x4_t hi = red4(blk16(v + 16, q + 16), blk16(v + 48, q + 48), blk16(v + 80, q + 80), blk16(v + 112, q + 112));
		float32x4x2_t d = vld2q_f32(s->d16 + 2 * b);
		float32x4_t xd = vld1q_f32(x->d + b);
		acc = vfmaq_f32(acc, vcvtq_f32_s32(lo), vmulq_f32(d.val[0], xd));
		acc = vfmaq_f32(acc, vcvtq_f32_s32(hi), vmulq_f32(d.val[1], xd));
	}
	float sum = vaddvq_f32(acc);
	for (; b < nb; b++, v += 32, q += 32)
		sum += x->d[b] * (s->d16[2 * b] * (float)vaddvq_s32(blk16(v, q)) +
			s->d16[2 * b + 1] * (float)vaddvq_s32(blk16(v + 16, q + 16)));
	return sum;
}

/*
 * Fused K-quant dots: decode each 256-value super-block in registers
 * instead of unpacking the row into the scratch first. Used for single
 * token decode, where an unpacked row would be read only once.
 */
static inline int32x4_t grp16(int8x16_t v, const int8_t* xq) {
	int8x16_t x = vld1q_s8(xq);
#if defined(__ARM_FEATURE_DOTPROD)
	return vdotq_s32(vdupq_n_s32(0), v, x);
#else
	return vpaddlq_s16(vmlal_high_s8(vmull_s8(vget_low_s8(v), vget_low_s8(x)), v, x));
#endif
}

static inline void get_scale_min_k4(int j, const uint8_t* q, uint8_t* d, uint8_t* m);

static float dot_q45_k(const uint8_t* w, const QVec* x, uint64_t nsb, int five) {
	const uint32_t bs = five ? 176 : 144;
	const uint8x16_t m4 = vdupq_n_u8(0x0F), b16 = vdupq_n_u8(16);
	const int8_t* xq = x->q;
	const float* xd = x->d;
	const float* xs = x->s;
	float32x4_t acc = vdupq_n_f32(0);
	float mins = 0.0f;
	for (uint64_t sb = 0; sb < nsb; sb++, w += bs, xq += 256, xd += 8, xs += 8) {
		float d = H(w), dmin = H(w + 2);
		const uint8_t* qh = w + 16;
		const uint8_t* ql = w + (five ? 48 : 16);
		uint8_t sc[8], mn[8];
		for (int j = 0; j < 8; j++)
			get_scale_min_k4(j, w + 4, &sc[j], &mn[j]);
		uint8x16_t h0 = vdupq_n_u8(0), h1 = vdupq_n_u8(0);
		if (five) {
			h0 = vld1q_u8(qh);
			h1 = vld1q_u8(qh + 16);
		}
		int32x4_t t[8];
		for (int j = 0; j < 4; j++, ql += 32) {
			uint8x16_t a = vld1q_u8(ql), b = vld1q_u8(ql + 16);
			uint8x16_t lo0 = vandq_u8(a, m4), lo1 = vandq_u8(b, m4);
			uint8x16_t hi0 = vshrq_n_u8(a, 4), hi1 = vshrq_n_u8(b, 4);
			if (five) {
				uint8x16_t u1 = vdupq_n_u8((uint8_t)(1u << (2 * j))), u2 = vdupq_n_u8((uint8_t)(2u << (2 * j)));
				lo0 = vorrq_u8(lo0, vandq_u8(vtstq_u8(h0, u1), b16));
				lo1 = vorrq_u8(lo1, vandq_u8(vtstq_u8(h1, u1), b16));
				hi0 = vorrq_u8(hi0, vandq_u8(vtstq_u8(h0, u2), b16));
				hi1 = vorrq_u8(hi1, vandq_u8(vtstq_u8(h1, u2), b16));
			}
			t[2 * j] = blk32(vreinterpretq_s8_u8(lo0), vreinterpretq_s8_u8(lo1), xq + 64 * j);
			t[2 * j + 1] = blk32(vreinterpretq_s8_u8(hi0), vreinterpretq_s8_u8(hi1), xq + 64 * j + 32);
		}
		float f[8];
		for (int j = 0; j < 8; j++) {
			f[j] = d * (float)sc[j] * xd[j];
			mins += dmin * (float)mn[j] * xs[j];
		}
		acc = vfmaq_f32(acc, vcvtq_f32_s32(red4(t[0], t[1], t[2], t[3])), vld1q_f32(f));
		acc = vfmaq_f32(acc, vcvtq_f32_s32(red4(t[4], t[5], t[6], t[7])), vld1q_f32(f + 4));
	}
	return vaddvq_f32(acc) - mins;
}

static float dot_q6_k(const uint8_t* w, const QVec* x, uint64_t nsb) {
	const uint8x16_t m4 = vdupq_n_u8(0x0F), m2 = vdupq_n_u8(0x03);
	const int8x16_t o32 = vdupq_n_s8(32);
	const int8_t* xq = x->q;
	const float* xd = x->d;
	float32x4_t acc = vdupq_n_f32(0);
	for (uint64_t sb = 0; sb < nsb; sb++, w += 210) {
		const uint8_t* ql = w;
		const uint8_t* qh = w + 128;
		const int8_t* sc = (const int8_t*)(w + 192);
		float d = H(w + 208);
		for (int h = 0; h < 2; h++, ql += 64, qh += 32, sc += 8, xq += 128, xd += 4) {
			uint8x16_t L0 = vld1q_u8(ql), L1 = vld1q_u8(ql + 16), L2 = vld1q_u8(ql + 32), L3 = vld1q_u8(ql + 48);
			uint8x16_t H0 = vld1q_u8(qh), H1 = vld1q_u8(qh + 16);
			uint8x16_t g[8];
			g[0] = vorrq_u8(vandq_u8(L0, m4), vshlq_n_u8(vandq_u8(H0, m2), 4));
			g[1] = vorrq_u8(vandq_u8(L1, m4), vshlq_n_u8(vandq_u8(H1, m2), 4));
			g[2] = vorrq_u8(vandq_u8(L2, m4), vshlq_n_u8(vandq_u8(vshrq_n_u8(H0, 2), m2), 4));
			g[3] = vorrq_u8(vandq_u8(L3, m4), vshlq_n_u8(vandq_u8(vshrq_n_u8(H1, 2), m2), 4));
			g[4] = vorrq_u8(vshrq_n_u8(L0, 4), vshlq_n_u8(vandq_u8(vshrq_n_u8(H0, 4), m2), 4));
			g[5] = vorrq_u8(vshrq_n_u8(L1, 4), vshlq_n_u8(vandq_u8(vshrq_n_u8(H1, 4), m2), 4));
			g[6] = vorrq_u8(vshrq_n_u8(L2, 4), vshlq_n_u8(vshrq_n_u8(H0, 6), 4));
			g[7] = vorrq_u8(vshrq_n_u8(L3, 4), vshlq_n_u8(vshrq_n_u8(H1, 6), 4));
			int32x4_t t[8];
			for (int k = 0; k < 8; k++)
				t[k] = grp16(vsubq_s8(vreinterpretq_s8_u8(g[k]), o32), xq + 16 * k);
			float f[8];
			for (int k = 0; k < 8; k++)
				f[k] = d * (float)sc[k] * xd[k / 2];
			acc = vfmaq_f32(acc, vcvtq_f32_s32(red4(t[0], t[1], t[2], t[3])), vld1q_f32(f));
			acc = vfmaq_f32(acc, vcvtq_f32_s32(red4(t[4], t[5], t[6], t[7])), vld1q_f32(f + 4));
		}
	}
	return vaddvq_f32(acc);
}
#else
static inline int32_t dot16(const int8_t* a, const int8_t* b) {
	int32_t s = 0;
	for (int j = 0; j < 16; j++)
		s += (int32_t)a[j] * (int32_t)b[j];
	return s;
}

static inline int32_t dot32(const int8_t* a, const int8_t* b) {
	int32_t s = 0;
	for (int j = 0; j < 32; j++)
		s += (int32_t)a[j] * (int32_t)b[j];
	return s;
}

static float dot_f32(const float* w, const float* x, uint64_t n) {
	float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
	uint64_t i = 0;
	for (; i + 4 <= n; i += 4) {
		s0 += w[i] * x[i];
		s1 += w[i + 1] * x[i + 1];
		s2 += w[i + 2] * x[i + 2];
		s3 += w[i + 3] * x[i + 3];
	}
	for (; i < n; i++)
		s0 += w[i] * x[i];
	return (s0 + s1) + (s2 + s3);
}

static float dot_q8_0(const uint8_t* w, const int8_t* xq, const float* xd, uint64_t nb) {
	float sum = 0.0f;
	for (uint64_t b = 0; b < nb; b++, w += 34, xq += 32)
		sum += (float)dot32((const int8_t*)(w + 2), xq) * H(w) * xd[b];
	return sum;
}

static float dot_q4_0(const uint8_t* w, const int8_t* xq, const float* xd, uint64_t nb) {
	float sum = 0.0f;
	for (uint64_t b = 0; b < nb; b++, w += 18, xq += 32) {
		const uint8_t* q = w + 2;
		int32_t s = 0;
		for (int j = 0; j < 16; j++) {
			s += ((int32_t)(q[j] & 0xF) - 8) * (int32_t)xq[j];
			s += ((int32_t)(q[j] >> 4) - 8) * (int32_t)xq[j + 16];
		}
		sum += (float)s * H(w) * xd[b];
	}
	return sum;
}

static float dot_int(const QScratch* s, const QVec* x, uint64_t nb, int with_min) {
	float sum = 0.0f;
	for (uint64_t b = 0; b < nb; b++)
		sum += (float)dot32(s->v + b * 32, x->q + b * 32) * s->d16[2 * b] * x->d[b];
	if (with_min)
		for (uint64_t b = 0; b < nb; b++)
			sum += s->m32[b] * x->s[b];
	return sum;
}

static float dot_int16(const QScratch* s, const QVec* x, uint64_t nb) {
	float sum = 0.0f;
	for (uint64_t b = 0; b < nb; b++) {
		const int8_t* v = s->v + b * 32;
		const int8_t* q = x->q + b * 32;
		sum += x->d[b] * (s->d16[2 * b] * (float)dot16(v, q) + s->d16[2 * b + 1] * (float)dot16(v + 16, q + 16));
	}
	return sum;
}
#endif

/* ---- unpacking to (v, d16, m32) ---- */

static inline void get_scale_min_k4(int j, const uint8_t* q, uint8_t* d, uint8_t* m) {
	if (j < 4) {
		*d = q[j] & 63;
		*m = q[j + 4] & 63;
	} else {
		*d = (uint8_t)((q[j + 4] & 0xF) | ((q[j - 4] >> 6) << 4));
		*m = (uint8_t)((q[j + 4] >> 4) | ((q[j] >> 6) << 4));
	}
}

/* returns the dot mode for this row; fills the scratch for the unpacked ones */
int quant_prepare(uint32_t type, const uint8_t* w, uint64_t n, QScratch* s) {
	switch (type) {
	case GT_Q8_0: return QM_Q8_0;
	case GT_Q4_0: return QM_Q4_0;
	case GT_F32:
		return QM_F32;
	case GT_F16:
		for (uint64_t i = 0; i < n; i++)
			s->f[i] = H(w + i * 2);
		return QM_FLOAT;
	case GT_BF16:
		for (uint64_t i = 0; i < n; i++)
			s->f[i] = bf2f(rd16(w + i * 2));
		return QM_FLOAT;
	case GT_Q4_1:
		for (uint64_t b = 0; b < n / 32; b++, w += 20) {
			float d = H(w), m = H(w + 2);
			const uint8_t* q = w + 4;
			int8_t* v = s->v + b * 32;
			for (int j = 0; j < 16; j++) {
				v[j] = (int8_t)(q[j] & 0xF);
				v[j + 16] = (int8_t)(q[j] >> 4);
			}
			s->d16[2 * b] = s->d16[2 * b + 1] = d;
			s->m32[b] = m;
		}
		return QM_INT_MIN;
	case GT_Q5_0:
	case GT_Q5_1: {
		int has_m = type == GT_Q5_1;
		uint32_t bs = has_m ? 24 : 22;
		for (uint64_t b = 0; b < n / 32; b++, w += bs) {
			float d = H(w), m = has_m ? H(w + 2) : 0.0f;
			uint32_t qh = rd32(w + (has_m ? 4 : 2));
			const uint8_t* q = w + (has_m ? 8 : 6);
			int off = has_m ? 0 : 16;
			int8_t* v = s->v + b * 32;
			for (int j = 0; j < 16; j++) {
				uint8_t h0 = (uint8_t)(((qh >> j) << 4) & 0x10);
				uint8_t h1 = (uint8_t)((qh >> (j + 12)) & 0x10);
				v[j] = (int8_t)(((q[j] & 0xF) | h0) - off);
				v[j + 16] = (int8_t)(((q[j] >> 4) | h1) - off);
			}
			s->d16[2 * b] = s->d16[2 * b + 1] = d;
			s->m32[b] = m;
		}
		return has_m ? QM_INT_MIN : QM_INT;
	}
	case GT_Q4_K:
	case GT_Q5_K: {
		int five = type == GT_Q5_K;
		uint32_t bs = five ? 176 : 144;
		for (uint64_t sb = 0; sb < n / 256; sb++, w += bs) {
			float d = H(w), dmin = H(w + 2);
			const uint8_t* sc = w + 4;
			const uint8_t* qh = w + 16;                 /* Q5_K only */
			const uint8_t* ql = w + (five ? 48 : 16);
			uint8_t u1 = 1, u2 = 2;
			for (int j = 0; j < 4; j++, ql += 32) {
				uint8_t s0, m0, s1, m1;
				get_scale_min_k4(2 * j, sc, &s0, &m0);
				get_scale_min_k4(2 * j + 1, sc, &s1, &m1);
				uint64_t e = sb * 256 + (uint64_t)j * 64;
				int8_t* v = s->v + e;
				for (int l = 0; l < 32; l++) {
					int lo = ql[l] & 0xF, hi = ql[l] >> 4;
					if (five) {
						lo += (qh[l] & u1) ? 16 : 0;
						hi += (qh[l] & u2) ? 16 : 0;
					}
					v[l] = (int8_t)lo;
					v[l + 32] = (int8_t)hi;
				}
				s->d16[e / 16] = s->d16[e / 16 + 1] = d * s0;
				s->d16[e / 16 + 2] = s->d16[e / 16 + 3] = d * s1;
				s->m32[e / 32] = -dmin * m0;
				s->m32[e / 32 + 1] = -dmin * m1;
				u1 <<= 2;
				u2 <<= 2;
			}
		}
		return QM_INT_MIN;
	}
	case GT_Q6_K:
		for (uint64_t sb = 0; sb < n / 256; sb++, w += 210) {
			const uint8_t* ql = w;
			const uint8_t* qh = w + 128;
			const int8_t* sc = (const int8_t*)(w + 192);
			float d = H(w + 208);
			for (int h = 0; h < 2; h++, ql += 64, qh += 32, sc += 8) {
				uint64_t e = sb * 256 + (uint64_t)h * 128;
				int8_t* v = s->v + e;
				for (int l = 0; l < 32; l++) {
					v[l] = (int8_t)(((ql[l] & 0xF) | (((qh[l] >> 0) & 3) << 4)) - 32);
					v[l + 32] = (int8_t)(((ql[l + 32] & 0xF) | (((qh[l] >> 2) & 3) << 4)) - 32);
					v[l + 64] = (int8_t)(((ql[l] >> 4) | (((qh[l] >> 4) & 3) << 4)) - 32);
					v[l + 96] = (int8_t)(((ql[l + 32] >> 4) | (((qh[l] >> 6) & 3) << 4)) - 32);
				}
				for (int k = 0; k < 8; k++)
					s->d16[e / 16 + k] = d * (float)sc[k];
			}
		}
		return QM_INT16;
	default:
		return -1;
	}
}

float quant_dot(int mode, const uint8_t* w, const QScratch* s, const QVec* x, uint64_t n) {
	uint64_t nb = n / 32;
	switch (mode) {
	case QM_Q8_0: return dot_q8_0(w, x->q, x->d, nb);
	case QM_Q4_0: return dot_q4_0(w, x->q, x->d, nb);
	case QM_F32: {
		/* rows are 4-byte aligned in the tensor data and the stage */
		return dot_f32((const float*)(const void*)w, x->f, n);
	}
	case QM_FLOAT: return dot_f32(s->f, x->f, n);
	case QM_INT: return dot_int(s, x, nb, 0);
	case QM_INT_MIN: return dot_int(s, x, nb, 1);
	case QM_INT16: return dot_int16(s, x, nb);
#ifdef Q_NEON
	case QM_Q4_K: return dot_q45_k(w, x, n / 256, 0);
	case QM_Q5_K: return dot_q45_k(w, x, n / 256, 1);
	case QM_Q6_K: return dot_q6_k(w, x, n / 256);
#endif
	default:
		return 0.0f;
	}
}

int quant_fused(uint32_t type) {
#ifdef Q_NEON
	switch (type) {
	case GT_Q4_K: return QM_Q4_K;
	case GT_Q5_K: return QM_Q5_K;
	case GT_Q6_K: return QM_Q6_K;
	}
#endif
	(void)type;
	return -1;
}

void quant_dequant(uint32_t type, const uint8_t* w, float* out, uint64_t n, QScratch* s) {
	switch (type) {
	case GT_F32:
		__builtin_memcpy(out, w, n * 4);
		return;
	case GT_Q8_0:
		for (uint64_t b = 0; b < n / 32; b++, w += 34)
			for (int j = 0; j < 32; j++)
				out[b * 32 + j] = H(w) * (float)((const int8_t*)(w + 2))[j];
		return;
	case GT_Q4_0:
		for (uint64_t b = 0; b < n / 32; b++, w += 18)
			for (int j = 0; j < 16; j++) {
				out[b * 32 + j] = H(w) * (float)((int)(w[2 + j] & 0xF) - 8);
				out[b * 32 + j + 16] = H(w) * (float)((int)(w[2 + j] >> 4) - 8);
			}
		return;
	default: {
		int mode = quant_prepare(type, w, n, s);
		if (mode == QM_FLOAT) {
			__builtin_memcpy(out, s->f, n * 4);
			return;
		}
		for (uint64_t i = 0; i < n; i++)
			out[i] = s->d16[i / 16] * (float)s->v[i] + (mode == QM_INT_MIN ? s->m32[i / 32] : 0.0f);
		return;
	}
	}
}

int quant_scratch_init(QScratch* s, uint64_t n) {
	s->v = (int8_t*)malloc(n);
	s->d16 = (float*)malloc((n / 16 + 1) * sizeof(float));
	s->m32 = (float*)malloc((n / 32 + 1) * sizeof(float));
	s->f = (float*)malloc(n * sizeof(float));
	return s->v && s->d16 && s->m32 && s->f ? 0 : -1;
}

void quant_scratch_free(QScratch* s) {
	free(s->v);
	free(s->d16);
	free(s->m32);
	free(s->f);
	memset(s, 0, sizeof(*s));
}
