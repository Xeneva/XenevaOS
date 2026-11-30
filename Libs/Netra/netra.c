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

#include "netra.h"
#include <stdlib.h>
#include <string.h>

/*
 * Operator semantics follow TensorFlow Lite's reference kernels: SAME
 * padding puts the odd pixel after, max pooling ignores padding, average
 * pooling divides by the pixels inside the image, bilinear resizing uses
 * the clamped lower neighbour as the interpolation origin.
 *
 * Convolution weights are HWIO (the converter transposes TFLite's OHWI),
 * so the innermost loop runs over output channels with contiguous loads
 * and stores: the compiler turns it into NEON multiply-adds. Four output
 * pixels are computed together so every weight row is loaded once for
 * four pixels.
 */

typedef struct {
	int32_t shape[4];
	uint32_t kind;
	uint32_t off;
	uint32_t bytes;
	float* data;
} nn_tensor;

typedef struct {
	uint32_t type;
	int32_t in[4];
	int32_t out;
	int32_t p[12];
} nn_op;

struct netra_net {
	uint32_t ntensors, nops, nin, nout;
	const uint32_t* ins;
	const uint32_t* outs;
	nn_tensor* t;
	nn_op* ops;
	float* arena;
	int threads;
	NetraRunner runner;
	NetraClock clock;
	uint64_t prof[NETRA_OP_COUNT];
};

#define ACT_NONE  0
#define ACT_RELU  1
#define ACT_RELU6 3

static inline float act_apply(float v, int act) {
	if (act == ACT_RELU)
		return v < 0.f ? 0.f : v;
	if (act == ACT_RELU6)
		return v < 0.f ? 0.f : (v > 6.f ? 6.f : v);
	return v;
}

static void act_row(float* v, int n, int act) {
	if (act == ACT_NONE)
		return;
	for (int i = 0; i < n; i++)
		v[i] = act_apply(v[i], act);
}

/* e^x, relative error ~1e-7 over the float range */
static float nn_expf(float x) {
	if (x > 88.f)
		x = 88.f;
	if (x < -87.f)
		return 0.f;
	float kf = x * 1.44269504089f;
	int k = (int)(kf + (kf >= 0.f ? 0.5f : -0.5f));
	float r = x - (float)k * 0.693145751953125f - (float)k * 1.428606765330187e-06f;
	float p = 1.f + r * (1.f + r * (0.5f + r * (1.f / 6.f + r * (1.f / 24.f +
			  r * (1.f / 120.f + r * (1.f / 720.f))))));
	union {
		float f;
		int32_t i;
	} u;
	u.i = (k + 127) << 23;
	return p * u.f;
}

/* TFLite SAME / VALID output size and leading padding */
static void pad_calc(int in, int k, int s, int same, int* out, int* before) {
	if (same) {
		*out = (in + s - 1) / s;
		int total = (*out - 1) * s + k - in;
		*before = total > 0 ? total / 2 : 0;
	} else {
		*out = (in - k) / s + 1;
		*before = 0;
	}
}

/* ------------------------------------------------------------------
 * convolution
 * ------------------------------------------------------------------ */

typedef struct {
	const float* in;
	int H, W, CI;
	const float* w;
	const float* b;
	int KH, KW, SY, SX, PT, PL;
	float* out;
	int OH, OW, CO;
	int act;
} conv_job;

static void conv_rows(const conv_job* a, int y0, int y1) {
	const int CI = a->CI, CO = a->CO;
	float acc[4][CO];
	for (int oy = y0; oy < y1; oy++) {
		for (int ox0 = 0; ox0 < a->OW; ox0 += 4) {
			int n = a->OW - ox0 < 4 ? a->OW - ox0 : 4;
			for (int p = 0; p < n; p++)
				memcpy(acc[p], (void*)a->b, sizeof(float) * CO);
			for (int ky = 0; ky < a->KH; ky++) {
				int iy = oy * a->SY - a->PT + ky;
				if (iy < 0 || iy >= a->H)
					continue;
				for (int kx = 0; kx < a->KW; kx++) {
					const float* ip[4];
					int all = (n == 4);
					for (int p = 0; p < n; p++) {
						int ix = (ox0 + p) * a->SX - a->PL + kx;
						ip[p] = (ix >= 0 && ix < a->W) ? a->in + ((size_t)iy * a->W + ix) * CI : NULL;
						if (!ip[p])
							all = 0;
					}
					const float* wp = a->w + (size_t)(ky * a->KW + kx) * CI * CO;
					if (all) {
						float* __restrict a0 = acc[0];
						float* __restrict a1 = acc[1];
						float* __restrict a2 = acc[2];
						float* __restrict a3 = acc[3];
						for (int ci = 0; ci < CI; ci++) {
							const float v0 = ip[0][ci], v1 = ip[1][ci], v2 = ip[2][ci], v3 = ip[3][ci];
							const float* __restrict wr = wp + (size_t)ci * CO;
							for (int co = 0; co < CO; co++) {
								float wv = wr[co];
								a0[co] += v0 * wv;
								a1[co] += v1 * wv;
								a2[co] += v2 * wv;
								a3[co] += v3 * wv;
							}
						}
					} else {
						for (int p = 0; p < n; p++) {
							if (!ip[p])
								continue;
							float* __restrict ap = acc[p];
							for (int ci = 0; ci < CI; ci++) {
								const float v = ip[p][ci];
								const float* __restrict wr = wp + (size_t)ci * CO;
								for (int co = 0; co < CO; co++)
									ap[co] += v * wr[co];
							}
						}
					}
				}
			}
			for (int p = 0; p < n; p++) {
				float* o = a->out + ((size_t)oy * a->OW + ox0 + p) * CO;
				memcpy(o, acc[p], sizeof(float) * CO);
				act_row(o, CO, a->act);
			}
		}
	}
}

static void dw_rows(const conv_job* a, int y0, int y1) {
	const int C = a->CO;
	for (int oy = y0; oy < y1; oy++) {
		for (int ox = 0; ox < a->OW; ox++) {
			float* __restrict o = a->out + ((size_t)oy * a->OW + ox) * C;
			memcpy(o, (void*)a->b, sizeof(float) * C);
			for (int ky = 0; ky < a->KH; ky++) {
				int iy = oy * a->SY - a->PT + ky;
				if (iy < 0 || iy >= a->H)
					continue;
				for (int kx = 0; kx < a->KW; kx++) {
					int ix = ox * a->SX - a->PL + kx;
					if (ix < 0 || ix >= a->W)
						continue;
					const float* __restrict ip = a->in + ((size_t)iy * a->W + ix) * C;
					const float* __restrict wp = a->w + (size_t)(ky * a->KW + kx) * C;
					for (int c = 0; c < C; c++)
						o[c] += ip[c] * wp[c];
				}
			}
			act_row(o, C, a->act);
		}
	}
}

/*
 * 1x1 convolution, stride 1: a matrix product, pixels x CI times CI x CO.
 * Register blocked: 4 pixels by 16 output channels live in 16 vector
 * registers while CI runs, so each step is 16 multiply-adds for 4 weight
 * and 4 input loads. Output channel blocks are the outer loop: a block's
 * weight panel (CI x 16) stays in L1 while every pixel streams past it.
 */
#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>

static void pw_tile4x16(const float* in, int CI, const float* w, int CO, const float* b,
						float* out, int act) {
	float32x4_t c00 = vld1q_f32(b), c01 = vld1q_f32(b + 4), c02 = vld1q_f32(b + 8),
				c03 = vld1q_f32(b + 12);
	float32x4_t c10 = c00, c11 = c01, c12 = c02, c13 = c03;
	float32x4_t c20 = c00, c21 = c01, c22 = c02, c23 = c03;
	float32x4_t c30 = c00, c31 = c01, c32 = c02, c33 = c03;
	const float* i0 = in;
	const float* i1 = in + CI;
	const float* i2 = in + 2 * CI;
	const float* i3 = in + 3 * CI;
	for (int ci = 0; ci < CI; ci++) {
		const float* wr = w + (size_t)ci * CO;
		float32x4_t w0 = vld1q_f32(wr), w1 = vld1q_f32(wr + 4), w2 = vld1q_f32(wr + 8),
					w3 = vld1q_f32(wr + 12);
		float32x4_t a = vdupq_n_f32(i0[ci]);
		c00 = vfmaq_f32(c00, a, w0);
		c01 = vfmaq_f32(c01, a, w1);
		c02 = vfmaq_f32(c02, a, w2);
		c03 = vfmaq_f32(c03, a, w3);
		a = vdupq_n_f32(i1[ci]);
		c10 = vfmaq_f32(c10, a, w0);
		c11 = vfmaq_f32(c11, a, w1);
		c12 = vfmaq_f32(c12, a, w2);
		c13 = vfmaq_f32(c13, a, w3);
		a = vdupq_n_f32(i2[ci]);
		c20 = vfmaq_f32(c20, a, w0);
		c21 = vfmaq_f32(c21, a, w1);
		c22 = vfmaq_f32(c22, a, w2);
		c23 = vfmaq_f32(c23, a, w3);
		a = vdupq_n_f32(i3[ci]);
		c30 = vfmaq_f32(c30, a, w0);
		c31 = vfmaq_f32(c31, a, w1);
		c32 = vfmaq_f32(c32, a, w2);
		c33 = vfmaq_f32(c33, a, w3);
	}
	if (act != ACT_NONE) {
		float32x4_t z = vdupq_n_f32(0.f);
		float32x4_t* r[16] = {&c00, &c01, &c02, &c03, &c10, &c11, &c12, &c13,
							  &c20, &c21, &c22, &c23, &c30, &c31, &c32, &c33};
		for (int k = 0; k < 16; k++) {
			*r[k] = vmaxq_f32(*r[k], z);
			if (act == ACT_RELU6)
				*r[k] = vminq_f32(*r[k], vdupq_n_f32(6.f));
		}
	}
	vst1q_f32(out, c00);
	vst1q_f32(out + 4, c01);
	vst1q_f32(out + 8, c02);
	vst1q_f32(out + 12, c03);
	out += CO;
	vst1q_f32(out, c10);
	vst1q_f32(out + 4, c11);
	vst1q_f32(out + 8, c12);
	vst1q_f32(out + 12, c13);
	out += CO;
	vst1q_f32(out, c20);
	vst1q_f32(out + 4, c21);
	vst1q_f32(out + 8, c22);
	vst1q_f32(out + 12, c23);
	out += CO;
	vst1q_f32(out, c30);
	vst1q_f32(out + 4, c31);
	vst1q_f32(out + 8, c32);
	vst1q_f32(out + 12, c33);
}
#else
static void pw_tile4x16(const float* in, int CI, const float* w, int CO, const float* b,
						float* out, int act) {
	float acc[4][16];
	for (int p = 0; p < 4; p++)
		for (int k = 0; k < 16; k++)
			acc[p][k] = b[k];
	for (int ci = 0; ci < CI; ci++) {
		const float* wr = w + (size_t)ci * CO;
		for (int p = 0; p < 4; p++) {
			float a = in[(size_t)p * CI + ci];
			for (int k = 0; k < 16; k++)
				acc[p][k] += a * wr[k];
		}
	}
	for (int p = 0; p < 4; p++)
		for (int k = 0; k < 16; k++)
			out[(size_t)p * CO + k] = act_apply(acc[p][k], act);
}
#endif

/* one pixel x up to 16 channels, for the edges of the tiling */
static void pw_tile1(const float* in, int CI, const float* w, int CO, const float* b, float* out,
					 int nco, int act) {
	float acc[16];
	for (int k = 0; k < nco; k++)
		acc[k] = b[k];
	for (int ci = 0; ci < CI; ci++) {
		const float* wr = w + (size_t)ci * CO;
		float a = in[ci];
		for (int k = 0; k < nco; k++)
			acc[k] += a * wr[k];
	}
	for (int k = 0; k < nco; k++)
		out[k] = act_apply(acc[k], act);
}

static void pw_pixels(const conv_job* a, int p0, int p1) {
	const int CI = a->CI, CO = a->CO;
	for (int co = 0; co < CO; co += 16) {
		int nco = CO - co < 16 ? CO - co : 16;
		const float* w = a->w + co;
		const float* b = a->b + co;
		int p = p0;
		if (nco == 16)
			for (; p + 4 <= p1; p += 4)
				pw_tile4x16(a->in + (size_t)p * CI, CI, w, CO, b, a->out + (size_t)p * CO + co,
							a->act);
		for (; p < p1; p++)
			pw_tile1(a->in + (size_t)p * CI, CI, w, CO, b, a->out + (size_t)p * CO + co, nco,
					 a->act);
	}
}

static int is_pointwise(const conv_job* j) {
	return j->KH == 1 && j->KW == 1 && j->SY == 1 && j->SX == 1 && j->PT == 0 && j->PL == 0;
}

typedef struct {
	const conv_job* job;
	int depthwise;
} conv_task;

static void conv_task_run(void* arg, int index, int count) {
	conv_task* t = (conv_task*)arg;
	int OH = t->job->OH;
	int y0 = (int)((long)OH * index / count);
	int y1 = (int)((long)OH * (index + 1) / count);
	if (t->depthwise)
		dw_rows(t->job, y0, y1);
	else if (is_pointwise(t->job))
		pw_pixels(t->job, y0 * t->job->OW, y1 * t->job->OW);
	else
		conv_rows(t->job, y0, y1);
}

static void run_conv(NetraNet* net, const conv_job* job, int depthwise) {
	conv_task t = {job, depthwise};
	int n = net->threads;
	if (n > job->OH)
		n = job->OH;
	if (n > 1 && net->runner)
		net->runner(conv_task_run, &t, n);
	else
		conv_task_run(&t, 0, 1);
}

/* ------------------------------------------------------------------
 * the other operators
 * ------------------------------------------------------------------ */

static size_t count4(const int32_t* s) {
	return (size_t)s[0] * s[1] * s[2] * s[3];
}

static void op_add(nn_tensor* a, nn_tensor* b, nn_tensor* o, int act) {
	size_t n = count4(o->shape);
	if (count4(a->shape) == n && count4(b->shape) == n) {
		const float* __restrict x = a->data;
		const float* __restrict y = b->data;
		float* __restrict z = o->data;
		for (size_t i = 0; i < n; i++)
			z[i] = act_apply(x[i] + y[i], act);
		return;
	}
	/* broadcast: a dimension of 1 repeats */
	const int32_t* s = o->shape;
	size_t i = 0;
	for (int d0 = 0; d0 < s[0]; d0++)
		for (int d1 = 0; d1 < s[1]; d1++)
			for (int d2 = 0; d2 < s[2]; d2++)
				for (int d3 = 0; d3 < s[3]; d3++, i++) {
					const int32_t* sa = a->shape;
					const int32_t* sb = b->shape;
					size_t ia = (((size_t)(sa[0] > 1 ? d0 : 0) * sa[1] + (sa[1] > 1 ? d1 : 0)) * sa[2] +
								 (sa[2] > 1 ? d2 : 0)) * sa[3] + (sa[3] > 1 ? d3 : 0);
					size_t ib = (((size_t)(sb[0] > 1 ? d0 : 0) * sb[1] + (sb[1] > 1 ? d1 : 0)) * sb[2] +
								 (sb[2] > 1 ? d2 : 0)) * sb[3] + (sb[3] > 1 ? d3 : 0);
					o->data[i] = act_apply(a->data[ia] + b->data[ib], act);
				}
}

static void op_prelu(nn_tensor* x, nn_tensor* alpha, nn_tensor* o) {
	int C = x->shape[3];
	size_t n = count4(x->shape) / C;
	const float* __restrict al = alpha->data;
	for (size_t i = 0; i < n; i++) {
		const float* __restrict s = x->data + i * C;
		float* __restrict d = o->data + i * C;
		for (int c = 0; c < C; c++)
			d[c] = s[c] >= 0.f ? s[c] : s[c] * al[c];
	}
}

static void op_pool(nn_tensor* x, nn_tensor* o, const int32_t* p, int is_max) {
	int H = x->shape[1], W = x->shape[2], C = x->shape[3];
	int KH = p[0], KW = p[1], SY = p[2], SX = p[3], same = p[4], act = p[5];
	int OH, OW, PT, PL;
	pad_calc(H, KH, SY, same, &OH, &PT);
	pad_calc(W, KW, SX, same, &OW, &PL);
	for (int oy = 0; oy < OH; oy++)
		for (int ox = 0; ox < OW; ox++) {
			float* d = o->data + ((size_t)oy * OW + ox) * C;
			for (int c = 0; c < C; c++) {
				float m = is_max ? -3.4e38f : 0.f;
				int cnt = 0;
				for (int ky = 0; ky < KH; ky++) {
					int iy = oy * SY - PT + ky;
					if (iy < 0 || iy >= H)
						continue;
					for (int kx = 0; kx < KW; kx++) {
						int ix = ox * SX - PL + kx;
						if (ix < 0 || ix >= W)
							continue;
						float v = x->data[((size_t)iy * W + ix) * C + c];
						if (is_max)
							m = v > m ? v : m;
						else
							m += v;
						cnt++;
					}
				}
				if (!is_max)
					m = cnt ? m / cnt : 0.f;
				d[c] = act_apply(m, act);
			}
		}
}

static void op_pad(nn_tensor* x, nn_tensor* o, const int32_t* p) {
	const int32_t* s = x->shape;
	const int32_t* t = o->shape;
	memset(o->data, 0, count4(t) * sizeof(float));
	for (int a = 0; a < s[0]; a++)
		for (int b = 0; b < s[1]; b++)
			for (int c = 0; c < s[2]; c++) {
				const float* src = x->data + (((size_t)a * s[1] + b) * s[2] + c) * s[3];
				float* dst = o->data + ((((size_t)(a + p[0]) * t[1] + b + p[2]) * t[2] + c + p[4]) *
										t[3] + p[6]);
				memcpy(dst, (void*)src, sizeof(float) * s[3]);
			}
}

static void resize_axis(int out_i, int in_n, int out_n, int align, int half, int* lo, int* hi,
						float* frac) {
	float scale = (float)in_n / out_n;
	if (align && out_n > 1)
		scale = (float)(in_n - 1) / (out_n - 1);
	float v = half ? ((float)out_i + 0.5f) * scale - 0.5f : (float)out_i * scale;
	float fl = (float)(int)v;
	if (fl > v)
		fl -= 1.f;
	int l = (int)fl < 0 ? 0 : (int)fl;
	int h = (int)(v > fl ? fl + 1.f : fl);
	if (h > in_n - 1)
		h = in_n - 1;
	*lo = l;
	*hi = h;
	*frac = v - (float)l;
}

static void op_resize(nn_tensor* x, nn_tensor* o, const int32_t* p) {
	int H = x->shape[1], W = x->shape[2], C = x->shape[3];
	int OH = o->shape[1], OW = o->shape[2];
	for (int y = 0; y < OH; y++) {
		int y0, y1;
		float fy;
		resize_axis(y, H, OH, p[0], p[1], &y0, &y1, &fy);
		for (int xo = 0; xo < OW; xo++) {
			int x0, x1;
			float fx;
			resize_axis(xo, W, OW, p[0], p[1], &x0, &x1, &fx);
			const float* a = x->data + ((size_t)y0 * W + x0) * C;
			const float* b = x->data + ((size_t)y0 * W + x1) * C;
			const float* c = x->data + ((size_t)y1 * W + x0) * C;
			const float* d = x->data + ((size_t)y1 * W + x1) * C;
			float* r = o->data + ((size_t)y * OW + xo) * C;
			for (int k = 0; k < C; k++)
				r[k] = a[k] * (1.f - fy) * (1.f - fx) + b[k] * (1.f - fy) * fx +
					   c[k] * fy * (1.f - fx) + d[k] * fy * fx;
		}
	}
}

static void op_concat(NetraNet* net, const nn_op* op, nn_tensor* o) {
	int axis = op->p[0], n = op->p[1];
	size_t outer = 1;
	for (int d = 0; d < axis; d++)
		outer *= o->shape[d];
	float* dst = o->data;
	for (size_t i = 0; i < outer; i++)
		for (int k = 0; k < n; k++) {
			nn_tensor* x = &net->t[op->in[k]];
			size_t inner = 1;
			for (int d = axis; d < 4; d++)
				inner *= x->shape[d];
			memcpy(dst, x->data + i * inner, inner * sizeof(float));
			dst += inner;
		}
	act_row(o->data, (int)count4(o->shape), op->p[5]);
}

static void op_mean(nn_tensor* x, nn_tensor* o) {
	int HW = x->shape[1] * x->shape[2], C = x->shape[3];
	for (int c = 0; c < C; c++)
		o->data[c] = 0.f;
	for (int i = 0; i < HW; i++)
		for (int c = 0; c < C; c++)
			o->data[c] += x->data[(size_t)i * C + c];
	for (int c = 0; c < C; c++)
		o->data[c] /= (float)HW;
}

static void op_fc(nn_tensor* x, nn_tensor* w, nn_tensor* b, nn_tensor* o, const int32_t* p) {
	int I = p[0], O = p[1];
	for (int k = 0; k < O; k++) {
		const float* __restrict wr = w->data + (size_t)k * I;
		const float* __restrict xi = x->data;
		float s0 = 0.f, s1 = 0.f, s2 = 0.f, s3 = 0.f;
		int i = 0;
		for (; i + 4 <= I; i += 4) {
			s0 += xi[i] * wr[i];
			s1 += xi[i + 1] * wr[i + 1];
			s2 += xi[i + 2] * wr[i + 2];
			s3 += xi[i + 3] * wr[i + 3];
		}
		for (; i < I; i++)
			s0 += xi[i] * wr[i];
		o->data[k] = act_apply(s0 + s1 + s2 + s3 + b->data[k], p[5]);
	}
}

/* ------------------------------------------------------------------
 * network
 * ------------------------------------------------------------------ */

static int run_op(NetraNet* net, const nn_op* op) {
	nn_tensor* t = net->t;
	nn_tensor* o = &t[op->out];
	nn_tensor* x = op->in[0] >= 0 ? &t[op->in[0]] : NULL;
	switch (op->type) {
	case NETRA_OP_CONV_2D:
	case NETRA_OP_DEPTHWISE_CONV_2D: {
		conv_job j;
		j.in = x->data;
		j.H = x->shape[1];
		j.W = x->shape[2];
		j.CI = x->shape[3];
		j.w = t[op->in[1]].data;
		j.b = t[op->in[2]].data;
		j.KH = op->p[0];
		j.KW = op->p[1];
		j.SY = op->p[2];
		j.SX = op->p[3];
		pad_calc(j.H, j.KH, j.SY, op->p[4], &j.OH, &j.PT);
		pad_calc(j.W, j.KW, j.SX, op->p[4], &j.OW, &j.PL);
		j.out = o->data;
		j.CO = o->shape[3];
		j.act = op->p[5];
		if (j.OH != o->shape[1] || j.OW != o->shape[2])
			return -1;
		run_conv(net, &j, op->type == NETRA_OP_DEPTHWISE_CONV_2D);
		return 0;
	}
	case NETRA_OP_FULLY_CONNECTED:
		op_fc(x, &t[op->in[1]], &t[op->in[2]], o, op->p);
		return 0;
	case NETRA_OP_ADD:
		op_add(x, &t[op->in[1]], o, op->p[5]);
		return 0;
	case NETRA_OP_PRELU:
		op_prelu(x, &t[op->in[1]], o);
		return 0;
	case NETRA_OP_MAX_POOL_2D:
	case NETRA_OP_AVERAGE_POOL_2D:
		op_pool(x, o, op->p, op->type == NETRA_OP_MAX_POOL_2D);
		return 0;
	case NETRA_OP_PAD:
		op_pad(x, o, op->p);
		return 0;
	case NETRA_OP_RESIZE_BILINEAR:
		op_resize(x, o, op->p);
		return 0;
	case NETRA_OP_RESHAPE:
		if (o->data != x->data)
			memmove(o->data, x->data, count4(o->shape) * sizeof(float));
		return 0;
	case NETRA_OP_CONCATENATION:
		op_concat(net, op, o);
		return 0;
	case NETRA_OP_MEAN:
		op_mean(x, o);
		return 0;
	case NETRA_OP_LOGISTIC:
	case NETRA_OP_RELU:
	case NETRA_OP_RELU6: {
		size_t n = count4(o->shape);
		for (size_t i = 0; i < n; i++) {
			float v = x->data[i];
			if (op->type == NETRA_OP_LOGISTIC)
				v = 1.f / (1.f + nn_expf(-v));
			else
				v = act_apply(v, op->type == NETRA_OP_RELU ? ACT_RELU : ACT_RELU6);
			o->data[i] = v;
		}
		return 0;
	}
	default:
		return -1;
	}
}

int NetraRun(NetraNet* net) {
	if (!net)
		return -1;
	for (uint32_t i = 0; i < net->nops; i++) {
		uint64_t t0 = net->clock ? net->clock() : 0;
		if (run_op(net, &net->ops[i]) != 0)
			return -1;
		if (net->clock && net->ops[i].type < NETRA_OP_COUNT)
			net->prof[net->ops[i].type] += net->clock() - t0;
	}
	return 0;
}

void NetraSetClock(NetraNet* net, NetraClock clock) {
	if (net)
		net->clock = clock;
}

void NetraProfile(NetraNet* net, uint64_t* us_per_type) {
	if (!net)
		return;
	for (int i = 0; i < NETRA_OP_COUNT; i++) {
		us_per_type[i] = net->prof[i];
		net->prof[i] = 0;
	}
}

static uint32_t rd32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

NetraNet* NetraLoad(const void* image, size_t size) {
	const uint8_t* b = (const uint8_t*)image;
	if (!b || size < 36 || memcmp(b, "NETRANN1", 8) != 0 || rd32(b + 8) != 1)
		return NULL;
	uint32_t nt = rd32(b + 12), no = rd32(b + 16), ni = rd32(b + 20), nout = rd32(b + 24);
	uint32_t arena = rd32(b + 28), wbytes = rd32(b + 32);
	size_t pos = 36;
	size_t need = pos + 4ull * (ni + nout) + 28ull * nt + 72ull * no;
	if (need > size || !ni || !nout)
		return NULL;
	size_t wpos = (need + 63) & ~(size_t)63;
	if (wpos + wbytes > size)
		return NULL;

	NetraNet* net = (NetraNet*)calloc(1, sizeof(NetraNet));
	if (!net)
		return NULL;
	net->ntensors = nt;
	net->nops = no;
	net->nin = ni;
	net->nout = nout;
	net->ins = (const uint32_t*)(b + pos);
	pos += 4ull * ni;
	net->outs = (const uint32_t*)(b + pos);
	pos += 4ull * nout;
	net->t = (nn_tensor*)calloc(nt, sizeof(nn_tensor));
	net->ops = (nn_op*)calloc(no, sizeof(nn_op));
	net->arena = (float*)malloc(arena ? arena : 64);
	net->threads = 1;
	if (!net->t || !net->ops || !net->arena) {
		NetraFree(net);
		return NULL;
	}
	const float* weights = (const float*)(b + wpos);
	for (uint32_t i = 0; i < nt; i++, pos += 28) {
		nn_tensor* t = &net->t[i];
		for (int d = 0; d < 4; d++)
			t->shape[d] = (int32_t)rd32(b + pos + 4 * d);
		t->kind = rd32(b + pos + 16);
		t->off = rd32(b + pos + 20);
		t->bytes = rd32(b + pos + 24);
		if ((t->kind == 0 && (uint64_t)t->off + t->bytes > arena) ||
			(t->kind == 1 && (uint64_t)t->off + t->bytes > wbytes) || t->kind > 1 ||
			(uint64_t)count4(t->shape) * 4 != t->bytes) {
			NetraFree(net);
			return NULL;
		}
		t->data = t->kind == 0 ? (float*)((uint8_t*)net->arena + t->off)
							   : (float*)((uint8_t*)weights + t->off);
	}
	for (uint32_t i = 0; i < no; i++, pos += 72) {
		nn_op* op = &net->ops[i];
		op->type = rd32(b + pos);
		for (int k = 0; k < 4; k++)
			op->in[k] = (int32_t)rd32(b + pos + 4 + 4 * k);
		op->out = (int32_t)rd32(b + pos + 20);
		for (int k = 0; k < 12; k++)
			op->p[k] = (int32_t)rd32(b + pos + 24 + 4 * k);
		if (op->out < 0 || (uint32_t)op->out >= nt) {
			NetraFree(net);
			return NULL;
		}
		for (int k = 0; k < 4; k++)
			if (op->in[k] >= (int32_t)nt) {
				NetraFree(net);
				return NULL;
			}
	}
	for (uint32_t i = 0; i < ni + nout; i++) {
		uint32_t id = i < ni ? net->ins[i] : net->outs[i - ni];
		if (id >= nt) {
			NetraFree(net);
			return NULL;
		}
	}
	return net;
}

void NetraFree(NetraNet* net) {
	if (!net)
		return;
	free(net->arena);
	free(net->t);
	free(net->ops);
	free(net);
}

float* NetraInput(NetraNet* net, int index, int* shape) {
	if (!net || index < 0 || (uint32_t)index >= net->nin)
		return NULL;
	nn_tensor* t = &net->t[net->ins[index]];
	if (shape)
		memcpy(shape, t->shape, sizeof(t->shape));
	return t->data;
}

const float* NetraOutput(NetraNet* net, int index, int* shape) {
	if (!net || index < 0 || (uint32_t)index >= net->nout)
		return NULL;
	nn_tensor* t = &net->t[net->outs[index]];
	if (shape)
		memcpy(shape, t->shape, sizeof(t->shape));
	return t->data;
}

int NetraInputCount(NetraNet* net) {
	return net ? (int)net->nin : 0;
}

int NetraOutputCount(NetraNet* net) {
	return net ? (int)net->nout : 0;
}

void NetraSetThreads(NetraNet* net, int n, NetraRunner runner) {
	if (!net)
		return;
	net->threads = n < 1 ? 1 : n;
	net->runner = runner;
}
