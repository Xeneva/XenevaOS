/*
 * xmath.c -- the few transcendental functions the engine needs, written
 * out so the host build and the Xeneva build compute the same values
 * without depending on either libm. Double precision throughout.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <string.h>
#include "llm.h"

#define LN2_HI 6.93147180369123816490e-01
#define LN2_LO 1.90821492927058770002e-10
#define INV_LN2 1.44269504088896338700e+00

/* 2^k as a double, k in the normal range */
static double pow2i(int k) {
	if (k < -1022)
		return 0.0;
	if (k > 1023)
		return 1.0 / 0.0;
	uint64_t bits = (uint64_t)(k + 1023) << 52;
	double d;
	__builtin_memcpy(&d, &bits, sizeof(d));
	return d;
}

double xm_exp(double x) {
	if (x != x)
		return x;
	if (x > 709.0)
		return 1.0 / 0.0;
	if (x < -745.0)
		return 0.0;
	/* x = k ln2 + r, |r| <= ln2 / 2 */
	double kf = x * INV_LN2;
	int k = (int)(kf < 0 ? kf - 0.5 : kf + 0.5);
	double r = (x - k * LN2_HI) - k * LN2_LO;
	/* Taylor to r^13: error below 1e-17 for |r| <= 0.35 */
	double p = 1.0 / 6227020800.0;
	p = p * r + 1.0 / 479001600.0;
	p = p * r + 1.0 / 39916800.0;
	p = p * r + 1.0 / 3628800.0;
	p = p * r + 1.0 / 362880.0;
	p = p * r + 1.0 / 40320.0;
	p = p * r + 1.0 / 5040.0;
	p = p * r + 1.0 / 720.0;
	p = p * r + 1.0 / 120.0;
	p = p * r + 1.0 / 24.0;
	p = p * r + 1.0 / 6.0;
	p = p * r + 0.5;
	p = p * r + 1.0;
	p = p * r + 1.0;
	if (k < -1022)   /* subnormal result: scale in two steps */
		return p * pow2i(k + 600) * pow2i(-600);
	return p * pow2i(k);
}

double xm_log(double x) {
	if (x != x || x < 0)
		return 0.0 / 0.0;
	if (x == 0)
		return -1.0 / 0.0;
	uint64_t bits;
	__builtin_memcpy(&bits, &x, sizeof(bits));
	int e = (int)((bits >> 52) & 0x7FF);
	if (e == 0) {   /* subnormal */
		x *= 18014398509481984.0;   /* 2^54 */
		__builtin_memcpy(&bits, &x, sizeof(bits));
		e = (int)((bits >> 52) & 0x7FF) - 54;
	}
	e -= 1023;
	bits = (bits & 0x000FFFFFFFFFFFFFULL) | 0x3FF0000000000000ULL;
	double m;
	__builtin_memcpy(&m, &bits, sizeof(m));   /* m in [1, 2) */
	if (m > 1.41421356237309504880) {
		m *= 0.5;
		e++;
	}
	/* log(m) = 2 atanh(s), s = (m - 1) / (m + 1), |s| <= 0.172 */
	double s = (m - 1.0) / (m + 1.0);
	double s2 = s * s;
	double t = 0, term = s;
	for (int n = 1; n <= 41; n += 2) {
		t += term / n;
		term *= s2;
	}
	return 2.0 * t + e * LN2_HI + e * LN2_LO;
}

void xm_sincos(double x, double* sn, double* cs) {
	/* reduce by pi/2 with a split constant (Cody-Waite) */
	const double PIO2_1 = 1.57079632673412561417e+00;
	const double PIO2_2 = 6.07710050650619224932e-11;
	const double PIO2_3 = 2.02226624879595063154e-21;
	double kf = x * 6.36619772367581382433e-01;
	double k = (double)(int64_t)(kf < 0 ? kf - 0.5 : kf + 0.5);
	double r = ((x - k * PIO2_1) - k * PIO2_2) - k * PIO2_3;
	double r2 = r * r;
	/* |r| <= pi/4: series to r^17 / r^16 */
	double s = r, c = 1.0, ts = r, tc = 1.0;
	for (int n = 1; n <= 8; n++) {
		ts *= -r2 / ((2 * n) * (2 * n + 1));
		tc *= -r2 / ((2 * n - 1) * (2 * n));
		s += ts;
		c += tc;
	}
	int q = (int)((int64_t)k & 3);
	switch (q) {
	case 0: *sn = s; *cs = c; break;
	case 1: *sn = c; *cs = -s; break;
	case 2: *sn = -s; *cs = -c; break;
	default: *sn = -c; *cs = s; break;
	}
}

/*
 * Single precision exp for the hot loops (SiLU, softmax): x = k ln2 + r,
 * degree-6 polynomial on |r| <= ln2/2 (relative error ~1e-7), scaled by
 * building 2^k. Inputs are clamped so 2^k stays a normal float.
 */
#define FEXP_LO -87.3f
#define FEXP_HI 88.3f
static inline float fexp_scalar(float x) {
	if (x < FEXP_LO) x = FEXP_LO;
	if (x > FEXP_HI) x = FEXP_HI;
	float kf = x * 1.44269504f;
	kf = kf < 0 ? (float)(int)(kf - 0.5f) : (float)(int)(kf + 0.5f);
	float r = (x - kf * 0.693145751953125f) - kf * 1.428606765330187e-06f;
	float p = 1.0f / 720;
	p = p * r + 1.0f / 120;
	p = p * r + 1.0f / 24;
	p = p * r + 1.0f / 6;
	p = p * r + 0.5f;
	p = p * r + 1.0f;
	p = p * r + 1.0f;
	uint32_t e = (uint32_t)((int)kf + 127) << 23;
	float s;
	__builtin_memcpy(&s, &e, 4);
	return p * s;
}

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
static inline float32x4_t fexp4(float32x4_t x) {
	x = vminq_f32(vmaxq_f32(x, vdupq_n_f32(FEXP_LO)), vdupq_n_f32(FEXP_HI));
	float32x4_t kf = vrndnq_f32(vmulq_n_f32(x, 1.44269504f));
	float32x4_t r = vfmsq_f32(x, kf, vdupq_n_f32(0.693145751953125f));
	r = vfmsq_f32(r, kf, vdupq_n_f32(1.428606765330187e-06f));
	float32x4_t p = vdupq_n_f32(1.0f / 720);
	p = vfmaq_f32(vdupq_n_f32(1.0f / 120), p, r);
	p = vfmaq_f32(vdupq_n_f32(1.0f / 24), p, r);
	p = vfmaq_f32(vdupq_n_f32(1.0f / 6), p, r);
	p = vfmaq_f32(vdupq_n_f32(0.5f), p, r);
	p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
	p = vfmaq_f32(vdupq_n_f32(1.0f), p, r);
	int32x4_t e = vshlq_n_s32(vaddq_s32(vcvtq_s32_f32(kf), vdupq_n_s32(127)), 23);
	return vmulq_f32(p, vreinterpretq_f32_s32(e));
}
#endif

/* g[i] = silu(g[i]) * up[i] */
void xm_silu_mul(float* g, const float* up, uint64_t n) {
	uint64_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
	for (; i + 4 <= n; i += 4) {
		float32x4_t v = vld1q_f32(g + i);
		float32x4_t den = vaddq_f32(vdupq_n_f32(1.0f), fexp4(vnegq_f32(v)));
		vst1q_f32(g + i, vmulq_f32(vdivq_f32(v, den), vld1q_f32(up + i)));
	}
#endif
	for (; i < n; i++)
		g[i] = g[i] / (1.0f + fexp_scalar(-g[i])) * up[i];
}

void xm_softmax(float* x, uint32_t n) {
	float mx = x[0];
	for (uint32_t i = 1; i < n; i++)
		if (x[i] > mx)
			mx = x[i];
	float sum = 0.0f;
	uint32_t i = 0;
#if defined(__aarch64__) && defined(__ARM_NEON)
	float32x4_t acc = vdupq_n_f32(0), m4 = vdupq_n_f32(mx);
	for (; i + 4 <= n; i += 4) {
		float32x4_t e = fexp4(vsubq_f32(vld1q_f32(x + i), m4));
		vst1q_f32(x + i, e);
		acc = vaddq_f32(acc, e);
	}
	sum = vaddvq_f32(acc);
#endif
	for (; i < n; i++) {
		x[i] = fexp_scalar(x[i] - mx);
		sum += x[i];
	}
	float inv = 1.0f / sum;
	for (i = 0; i < n; i++)
		x[i] *= inv;
}

float xm_fexpf(float x) { return fexp_scalar(x); }

float xm_sqrtf(float x) {
#if defined(__aarch64__)
	float r;
	__asm__("fsqrt %s0, %s1" : "=w"(r) : "w"(x));
	return r;
#else
	return __builtin_sqrtf(x);
#endif
}
