/**
* @file xe_neon.h
*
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

#ifndef __XE_NEON_H__
#define __XE_NEON_H__

/*
 * One SIMD source for both architectures.
 *
 * AArch64: this is <arm_neon.h>, nothing else.
 *
 * x86_64: the NEON types and the subset of NEON intrinsics XenevaOS user
 * space uses (Chitralekha, DeodhaiXR), written with clang's generic
 * vector extensions. They lower to SSE2 (paddd, pmullw, mulps, pshufd,
 * pand/por, packus..., unaligned movdqu/movups loads and stores), so the
 * same blending/compose loops stay vectorised on x86_64. Semantics follow
 * the ARM definitions; where x86 differs at the edges it is noted (float
 * to int conversion of out of range values).
 *
 * Add an intrinsic here when new NEON code needs one; keep the ARM name
 * and argument order.
 */

/* XE_NEON: the NEON intrinsics below are usable (both architectures).
 * -DXE_NEON_OFF builds the scalar fallbacks instead (A/B testing) */
#ifndef XE_NEON_OFF
#define XE_NEON 1
#endif

#if defined(__aarch64__) || defined(_M_ARM64) || defined(__arm__)
#include <arm_neon.h>
#else

#include <stdint.h>

#define XE_NEON_INLINE static inline __attribute__((always_inline, nodebug))

/* -- types -------------------------------------------------------------- */
typedef uint8_t uint8x8_t __attribute__((vector_size(8)));
typedef uint8_t uint8x16_t __attribute__((vector_size(16)));
typedef int8_t int8x16_t __attribute__((vector_size(16)));
typedef uint16_t uint16x4_t __attribute__((vector_size(8)));
typedef uint16_t uint16x8_t __attribute__((vector_size(16)));
typedef int16_t int16x8_t __attribute__((vector_size(16)));
typedef uint32_t uint32x2_t __attribute__((vector_size(8)));
typedef uint32_t uint32x4_t __attribute__((vector_size(16)));
typedef int32_t int32x4_t __attribute__((vector_size(16)));
typedef uint64_t uint64x1_t __attribute__((vector_size(8)));
typedef uint64_t uint64x2_t __attribute__((vector_size(16)));
typedef float float32x2_t __attribute__((vector_size(8)));
typedef float float32x4_t __attribute__((vector_size(16)));

typedef struct {
	uint32x4_t val[2];
} uint32x4x2_t;
typedef struct {
	int16x8_t val[2];
} int16x8x2_t;
typedef struct {
	uint8x8_t val[4];
} uint8x8x4_t;

/* unaligned, may alias views for vld1/vst1 */
typedef uint8_t __xe_u8x8_u __attribute__((vector_size(8), aligned(1), may_alias));
typedef uint8_t __xe_u8x16_u __attribute__((vector_size(16), aligned(1), may_alias));
typedef uint32_t __xe_u32x4_u __attribute__((vector_size(16), aligned(1), may_alias));
typedef int32_t __xe_s32x4_u __attribute__((vector_size(16), aligned(1), may_alias));
typedef float __xe_f32x4_u __attribute__((vector_size(16), aligned(1), may_alias));

/* -- load / store ------------------------------------------------------- */
XE_NEON_INLINE uint8x8_t vld1_u8(const uint8_t* p) { return *(const __xe_u8x8_u*)p; }
XE_NEON_INLINE uint8x16_t vld1q_u8(const uint8_t* p) { return *(const __xe_u8x16_u*)p; }
XE_NEON_INLINE uint32x4_t vld1q_u32(const uint32_t* p) { return *(const __xe_u32x4_u*)p; }
XE_NEON_INLINE int32x4_t vld1q_s32(const int32_t* p) { return *(const __xe_s32x4_u*)p; }
XE_NEON_INLINE float32x4_t vld1q_f32(const float* p) { return *(const __xe_f32x4_u*)p; }

XE_NEON_INLINE void vst1q_u8(uint8_t* p, uint8x16_t v) { *(__xe_u8x16_u*)p = v; }
XE_NEON_INLINE void vst1q_u32(uint32_t* p, uint32x4_t v) { *(__xe_u32x4_u*)p = v; }
XE_NEON_INLINE void vst1q_s32(int32_t* p, int32x4_t v) { *(__xe_s32x4_u*)p = v; }
XE_NEON_INLINE void vst1q_f32(float* p, float32x4_t v) { *(__xe_f32x4_u*)p = v; }

/* interleave four 8 byte vectors: p[4 * i + k] = v.val[k][i] (RGBA
 * pixels from planes) */
XE_NEON_INLINE void vst4_u8(uint8_t* p, uint8x8x4_t v) {
	uint8x16_t lo01 = __builtin_shufflevector(v.val[0], v.val[1], 0, 8, 1, 9, 2, 10, 3, 11, 4, 12, 5, 13, 6, 14, 7, 15);
	uint8x16_t lo23 = __builtin_shufflevector(v.val[2], v.val[3], 0, 8, 1, 9, 2, 10, 3, 11, 4, 12, 5, 13, 6, 14, 7, 15);
	uint16x8_t a = (uint16x8_t)lo01, b = (uint16x8_t)lo23;
	*(__xe_u8x16_u*)p = (uint8x16_t)__builtin_shufflevector(a, b, 0, 8, 1, 9, 2, 10, 3, 11);
	*(__xe_u8x16_u*)(p + 16) = (uint8x16_t)__builtin_shufflevector(a, b, 4, 12, 5, 13, 6, 14, 7, 15);
}

/* de-interleave: val[0] = p[0,2,4,6], val[1] = p[1,3,5,7] */
XE_NEON_INLINE uint32x4x2_t vld2q_u32(const uint32_t* p) {
	uint32x4_t a = *(const __xe_u32x4_u*)p;
	uint32x4_t b = *(const __xe_u32x4_u*)(p + 4);
	uint32x4x2_t r;
	r.val[0] = __builtin_shufflevector(a, b, 0, 2, 4, 6);
	r.val[1] = __builtin_shufflevector(a, b, 1, 3, 5, 7);
	return r;
}

/* -- broadcast ---------------------------------------------------------- */
XE_NEON_INLINE uint8x8_t vdup_n_u8(uint8_t v) { return (uint8x8_t){v, v, v, v, v, v, v, v}; }
XE_NEON_INLINE uint16x4_t vdup_n_u16(uint16_t v) { return (uint16x4_t){v, v, v, v}; }
XE_NEON_INLINE uint32x4_t vdupq_n_u32(uint32_t v) { return (uint32x4_t){v, v, v, v}; }
XE_NEON_INLINE int32x4_t vdupq_n_s32(int32_t v) { return (int32x4_t){v, v, v, v}; }
XE_NEON_INLINE int16x8_t vdupq_n_s16(int16_t v) { return (int16x8_t){v, v, v, v, v, v, v, v}; }
XE_NEON_INLINE float32x4_t vdupq_n_f32(float v) { return (float32x4_t){v, v, v, v}; }

/* -- arithmetic --------------------------------------------------------- */
XE_NEON_INLINE int32x4_t vaddq_s32(int32x4_t a, int32x4_t b) { return a + b; }
XE_NEON_INLINE int16x8_t vaddq_s16(int16x8_t a, int16x8_t b) { return a + b; }
XE_NEON_INLINE int16x8_t vsubq_s16(int16x8_t a, int16x8_t b) { return a - b; }
XE_NEON_INLINE int16x8_t vmulq_s16(int16x8_t a, int16x8_t b) { return a * b; }
XE_NEON_INLINE float32x4_t vaddq_f32(float32x4_t a, float32x4_t b) { return a + b; }
XE_NEON_INLINE uint32x4_t vsubq_u32(uint32x4_t a, uint32x4_t b) { return a - b; }
XE_NEON_INLINE uint16x4_t vsub_u16(uint16x4_t a, uint16x4_t b) { return a - b; }
XE_NEON_INLINE float32x4_t vsubq_f32(float32x4_t a, float32x4_t b) { return a - b; }
XE_NEON_INLINE uint16x4_t vmul_u16(uint16x4_t a, uint16x4_t b) { return a * b; }
XE_NEON_INLINE float32x4_t vmulq_f32(float32x4_t a, float32x4_t b) { return a * b; }
XE_NEON_INLINE float32x4_t vmulq_n_f32(float32x4_t a, float b) { return a * vdupq_n_f32(b); }

/* multiply-accumulate: a + b * c, a - b * c (not fused, as vmla/vmls) */
XE_NEON_INLINE uint16x4_t vmla_u16(uint16x4_t a, uint16x4_t b, uint16x4_t c) { return a + b * c; }
XE_NEON_INLINE int32x4_t vmlaq_s32(int32x4_t a, int32x4_t b, int32x4_t c) { return a + b * c; }
XE_NEON_INLINE int32x4_t vmlaq_n_s32(int32x4_t a, int32x4_t b, int32_t c) { return a + b * vdupq_n_s32(c); }
XE_NEON_INLINE float32x4_t vmlaq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { return a + b * c; }
XE_NEON_INLINE float32x4_t vmlaq_n_f32(float32x4_t a, float32x4_t b, float c) { return a + b * vdupq_n_f32(c); }
XE_NEON_INLINE float32x4_t vmlsq_f32(float32x4_t a, float32x4_t b, float32x4_t c) { return a - b * c; }
XE_NEON_INLINE float32x4_t vmlsq_n_f32(float32x4_t a, float32x4_t b, float c) { return a - b * vdupq_n_f32(c); }

XE_NEON_INLINE float32x4_t vabsq_f32(float32x4_t a) { return __builtin_elementwise_abs(a); }
XE_NEON_INLINE float32x4_t vnegq_f32(float32x4_t a) { return -a; }

XE_NEON_INLINE int32x4_t vminq_s32(int32x4_t a, int32x4_t b) { return __builtin_elementwise_min(a, b); }
XE_NEON_INLINE int32x4_t vmaxq_s32(int32x4_t a, int32x4_t b) { return __builtin_elementwise_max(a, b); }
/* float min/max as compare + select (minps/maxps); NaN and -0 handling is
 * the x86 one, NEON FMIN/FMAX propagate NaN */
XE_NEON_INLINE float32x4_t __xe_sel_f32(uint32x4_t m, float32x4_t a, float32x4_t b) {
	return (float32x4_t)((m & (uint32x4_t)a) | (~m & (uint32x4_t)b));
}
XE_NEON_INLINE float32x4_t vminq_f32(float32x4_t a, float32x4_t b) { return __xe_sel_f32((uint32x4_t)(a < b), a, b); }
XE_NEON_INLINE float32x4_t vmaxq_f32(float32x4_t a, float32x4_t b) { return __xe_sel_f32((uint32x4_t)(a > b), a, b); }

/* unsigned saturating add (paddusb) and halving add (no overflow) */
XE_NEON_INLINE uint8x16_t vqaddq_u8(uint8x16_t a, uint8x16_t b) { return __builtin_elementwise_add_sat(a, b); }
XE_NEON_INLINE uint8x16_t vhaddq_u8(uint8x16_t a, uint8x16_t b) { return (a & b) + ((a ^ b) >> 1); }

/* pairwise add: [a0+a1, a2+a3, a4+a5, a6+a7, b0+b1, ..., b6+b7] */
XE_NEON_INLINE uint16x8_t vpaddq_u16(uint16x8_t a, uint16x8_t b) {
	return __builtin_shufflevector(a, b, 0, 2, 4, 6, 8, 10, 12, 14) +
		   __builtin_shufflevector(a, b, 1, 3, 5, 7, 9, 11, 13, 15);
}

/* across-vector reductions */
XE_NEON_INLINE uint32_t vminvq_u32(uint32x4_t a) { return __builtin_reduce_min(a); }
XE_NEON_INLINE float vminvq_f32(float32x4_t a) {
	float32x4_t m = vminq_f32(a, __builtin_shufflevector(a, a, 2, 3, 0, 1));
	m = vminq_f32(m, __builtin_shufflevector(m, m, 1, 0, 3, 2));
	return m[0];
}
XE_NEON_INLINE float vmaxvq_f32(float32x4_t a) {
	float32x4_t m = vmaxq_f32(a, __builtin_shufflevector(a, a, 2, 3, 0, 1));
	m = vmaxq_f32(m, __builtin_shufflevector(m, m, 1, 0, 3, 2));
	return m[0];
}

/* -- bitwise, select ---------------------------------------------------- */
XE_NEON_INLINE uint32x4_t vandq_u32(uint32x4_t a, uint32x4_t b) { return a & b; }
XE_NEON_INLINE uint32x4_t vorrq_u32(uint32x4_t a, uint32x4_t b) { return a | b; }

/* bit select: (m & a) | (~m & b) */
XE_NEON_INLINE uint8x16_t vbslq_u8(uint8x16_t m, uint8x16_t a, uint8x16_t b) { return (m & a) | (~m & b); }
XE_NEON_INLINE int32x4_t vbslq_s32(uint32x4_t m, int32x4_t a, int32x4_t b) {
	return (int32x4_t)((m & (uint32x4_t)a) | (~m & (uint32x4_t)b));
}
XE_NEON_INLINE float32x4_t vbslq_f32(uint32x4_t m, float32x4_t a, float32x4_t b) {
	return (float32x4_t)((m & (uint32x4_t)a) | (~m & (uint32x4_t)b));
}

/* -- compare: all ones / all zeros lanes -------------------------------- */
XE_NEON_INLINE uint32x4_t vceqq_u32(uint32x4_t a, uint32x4_t b) { return (uint32x4_t)(a == b); }
XE_NEON_INLINE uint32x4_t vcgeq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a >= b); }
XE_NEON_INLINE uint32x4_t vcgtq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a > b); }
XE_NEON_INLINE uint32x4_t vcleq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a <= b); }
XE_NEON_INLINE uint32x4_t vcltq_f32(float32x4_t a, float32x4_t b) { return (uint32x4_t)(a < b); }

/* -- shifts by an immediate --------------------------------------------- */
XE_NEON_INLINE uint32x4_t vshrq_n_u32(uint32x4_t a, const int n) { return a >> n; }
XE_NEON_INLINE int32x4_t vshrq_n_s32(int32x4_t a, const int n) { return a >> n; }
XE_NEON_INLINE int16x8_t vshrq_n_s16(int16x8_t a, const int n) { return a >> n; }
XE_NEON_INLINE uint32x4_t vshlq_n_u32(uint32x4_t a, const int n) { return a << n; }
XE_NEON_INLINE uint16x4_t vshr_n_u16(uint16x4_t a, const int n) { return a >> n; }
/* shift right and narrow */
XE_NEON_INLINE uint8x8_t vshrn_n_u16(uint16x8_t a, const int n) { return __builtin_convertvector(a >> n, uint8x8_t); }

/* -- widen / narrow ----------------------------------------------------- */
XE_NEON_INLINE uint16x8_t vmovl_u8(uint8x8_t a) { return __builtin_convertvector(a, uint16x8_t); }
XE_NEON_INLINE uint32x4_t vmovl_u16(uint16x4_t a) { return __builtin_convertvector(a, uint32x4_t); }
XE_NEON_INLINE uint64x2_t vmovl_u32(uint32x2_t a) { return __builtin_convertvector(a, uint64x2_t); }
XE_NEON_INLINE uint8x8_t vmovn_u16(uint16x8_t a) { return __builtin_convertvector(a, uint8x8_t); }
XE_NEON_INLINE uint16x4_t vmovn_u32(uint32x4_t a) { return __builtin_convertvector(a, uint16x4_t); }
/* signed to unsigned, saturating to 0..255 (packuswb) */
XE_NEON_INLINE uint8x8_t vqmovun_s16(int16x8_t a) {
	a = __builtin_elementwise_max(a, (int16x8_t){0, 0, 0, 0, 0, 0, 0, 0});
	a = __builtin_elementwise_min(a, (int16x8_t){255, 255, 255, 255, 255, 255, 255, 255});
	return __builtin_convertvector(a, uint8x8_t);
}

/* -- halves, combine, zip ----------------------------------------------- */
XE_NEON_INLINE uint8x8_t vget_low_u8(uint8x16_t a) { return __builtin_shufflevector(a, a, 0, 1, 2, 3, 4, 5, 6, 7); }
XE_NEON_INLINE uint8x8_t vget_high_u8(uint8x16_t a) {
	return __builtin_shufflevector(a, a, 8, 9, 10, 11, 12, 13, 14, 15);
}
#define __xe_get_high_u8 vget_high_u8
XE_NEON_INLINE uint16x4_t vget_low_u16(uint16x8_t a) { return __builtin_shufflevector(a, a, 0, 1, 2, 3); }
XE_NEON_INLINE uint16x4_t vget_high_u16(uint16x8_t a) { return __builtin_shufflevector(a, a, 4, 5, 6, 7); }
XE_NEON_INLINE uint32x2_t vget_low_u32(uint32x4_t a) { return __builtin_shufflevector(a, a, 0, 1); }
XE_NEON_INLINE uint32x2_t vget_high_u32(uint32x4_t a) { return __builtin_shufflevector(a, a, 2, 3); }
XE_NEON_INLINE uint8x16_t vcombine_u8(uint8x8_t lo, uint8x8_t hi) {
	return __builtin_shufflevector(lo, hi, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
}
XE_NEON_INLINE uint8x8_t vzip1_u8(uint8x8_t a, uint8x8_t b) {
	return __builtin_shufflevector(a, b, 0, 8, 1, 9, 2, 10, 3, 11);
}
XE_NEON_INLINE int16x8x2_t vzipq_s16(int16x8_t a, int16x8_t b) {
	int16x8x2_t r;
	r.val[0] = __builtin_shufflevector(a, b, 0, 8, 1, 9, 2, 10, 3, 11);
	r.val[1] = __builtin_shufflevector(a, b, 4, 12, 5, 13, 6, 14, 7, 15);
	return r;
}

/* -- widening multiply / add -------------------------------------------- */
XE_NEON_INLINE uint16x8_t vmull_u8(uint8x8_t a, uint8x8_t b) { return vmovl_u8(a) * vmovl_u8(b); }
XE_NEON_INLINE uint16x8_t vmull_high_u8(uint8x16_t a, uint8x16_t b) {
	return vmull_u8(__xe_get_high_u8(a), __xe_get_high_u8(b));
}
XE_NEON_INLINE uint16x8_t vaddw_u8(uint16x8_t a, uint8x8_t b) { return a + vmovl_u8(b); }
XE_NEON_INLINE uint16x8_t vaddw_high_u8(uint16x8_t a, uint8x16_t b) { return a + vmovl_u8(__xe_get_high_u8(b)); }

/* -- lanes, reinterpret, convert ---------------------------------------- */
#define vgetq_lane_u64(v, lane) ((uint64_t)(v)[(lane)])
#define vgetq_lane_s32(v, lane) ((int32_t)(v)[(lane)])
#define vget_lane_u64(v, lane) ((uint64_t)(v)[(lane)])

XE_NEON_INLINE uint64x2_t vreinterpretq_u64_u32(uint32x4_t a) { return (uint64x2_t)a; }
XE_NEON_INLINE uint8x16_t vreinterpretq_u8_u32(uint32x4_t a) { return (uint8x16_t)a; }
XE_NEON_INLINE uint32x4_t vreinterpretq_u32_u8(uint8x16_t a) { return (uint32x4_t)a; }
XE_NEON_INLINE int16x8_t vreinterpretq_s16_u16(uint16x8_t a) { return (int16x8_t)a; }
XE_NEON_INLINE uint64x1_t vreinterpret_u64_u8(uint8x8_t a) { return (uint64x1_t)a; }

/* float -> int truncates toward zero (cvttps2dq); out of range lanes give
 * INT32_MIN where NEON saturates */
XE_NEON_INLINE int32x4_t vcvtq_s32_f32(float32x4_t a) { return __builtin_convertvector(a, int32x4_t); }
XE_NEON_INLINE float32x4_t vcvtq_f32_s32(int32x4_t a) { return __builtin_convertvector(a, float32x4_t); }

/* round toward minus infinity without SSE4.1 roundps (|a| < 2^31) */
XE_NEON_INLINE float32x4_t vrndmq_f32(float32x4_t a) {
	float32x4_t t = __builtin_convertvector(__builtin_convertvector(a, int32x4_t), float32x4_t);
	return t - (float32x4_t)((uint32x4_t)(t > a) & (uint32x4_t)vdupq_n_f32(1.0f));
}

/* table lookup: index >= 16 gives 0 */
XE_NEON_INLINE uint8x16_t vqtbl1q_u8(uint8x16_t t, uint8x16_t idx) {
	uint8x16_t r;
	for (int i = 0; i < 16; i++)
		r[i] = idx[i] < 16 ? t[idx[i] & 15] : 0;
	return r;
}

#endif /* AArch64 */

#endif
