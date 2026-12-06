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
 * The CPU renderer: the whole OpenGL ES 1.1 fixed-function pipeline in
 * software, the renderer every context can fall back to.
 *
 * Per draw: each vertex the draw uses is fetched and transformed once
 * (modelview, projection, the normal by the modelview's inverse
 * transpose), lit (emission, scene ambient, per light ambient + diffuse +
 * Blinn specular with attenuation and spot cone, a back color for two-sided
 * lighting), its fog factor and texture coordinates computed. Primitives
 * are then assembled from the cache.
 *
 * Triangles are clipped against the six planes of the view volume in clip
 * space (a vertex inside every plane skips that), projected, culled by
 * their window-space winding, and rasterized with edge functions in 28.4
 * fixed point (pixel centers, top-left rule, so neighbours share no
 * pixel). Depth is interpolated linearly in window space; colors too
 * (Gouraud), unless texturing or fog is on, when every attribute is
 * interpolated over w and divided per pixel (perspective correct). Per
 * fragment: depth test, texture (nearest or bilinear, repeat or clamp;
 * modulate, replace, decal, add), fog, alpha test, blending, masks.
 *
 * Clears of large areas go to Chitralekha's GPU 2D fill when there is one.
 *
 * Threads: triangles are not rasterized as they come but binned -- each
 * with the state of its draw -- and the bin is rasterized when its result
 * is needed (glClear, glFinish, a texture changing, a line or point, a
 * full bin). Then every thread of the context's pool (and the caller)
 * takes its share of the buffer, interleaved bands of 16 rows, and runs
 * the whole bin over it in order, so each pixel still sees its triangles
 * in the order they were drawn.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <pthread.h>
#include <_xeneva.h>
#include <chgpu.h>
#include "gles_internal.h"

/* attributes a vertex carries to the rasterizer */
enum { A_R, A_G, A_B, A_A, A_BR, A_BG, A_BB, A_BA, A_U, A_V, A_FOG, A_N };

typedef struct {
	float clip[4];
	float at[A_N];
} CVert;

/* projected: window position (y down, as the buffer), depth, 1 / w */
typedef struct {
	float x, y, z, invw;
	float at[A_N];
} SVert;


typedef struct {
	bool positional;
	float dir[3];	/* toward the light (directional) */
	float pos[3];	/* eye position (positional) */
	bool spot;
	float spot_dir[3];
	float spot_cos;
	const GLLight* l;
} LightSetup;

/* everything a draw needs, worked out once */
typedef struct {
	XEGLContext* c;
	GLMat mv, proj;
	float nm[9];	/* normal matrix, row major */
	bool normalize;
	bool lighting, two_side;
	LightSetup lights[GL_MAX_LIGHTS_N];
	int nlights;
	bool tex;
	const GLTexture* texture;
	bool tex_ident;
	bool fog;
	bool persp;	/* attributes interpolated over w */
	bool flat;
	/* drawable area in buffer coordinates, [x0, x1) x [y0, y1) */
	int x0, y0, x1, y1;
	/* viewport mapping */
	float vx, vy, vw, vh, dn, df;
	/* fragment state */
	bool depth_test, depth_write, blend, alpha_test, opaque, full_mask;
	uint32_t write_mask;
	float offset;	/* polygon offset units part */
} Setup;

/* a triangle waiting in the bin: projected, culled, colored */
typedef struct {
	SVert v[3];
	float zoff;
	int setup;	/* its draw's state, in CpuPriv.setups */
} BinTri;

#define BIN_MAX	   (64 * 1024)
#define BAND_SHIFT 4	/* bands of 16 rows */
#define THREADS_MAX 8

typedef struct _cpu_priv_ CpuPriv;

typedef struct {
	CpuPriv* p;
	int index;
	pthread_t thread;
} Worker;

struct _cpu_priv_ {
	CVert* cache;
	int cap;
	/* the bin */
	Setup* setups;
	int nsetups, capsetups;
	BinTri* tris;
	int ntris, captris;
	/* the pool: nthreads bands, band 0 the caller's */
	int nthreads;
	Worker workers[THREADS_MAX];
	pthread_mutex_t mu;
	pthread_cond_t go, done;
	uint32_t job;
	int pending;
	bool quit;
};

/* ---- small math ---- */

/* 28.4 fixed point, rounded */
static inline int64_t fx16(float v) {
	float f = v * 16.0f;
	return (int64_t)(f >= 0.0f ? f + 0.5f : f - 0.5f);
}

static inline float clamp01(float v) {
	return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline uint32_t pack(float r, float g, float b, float a) {
	uint32_t R = (uint32_t)(clamp01(r) * 255.0f + 0.5f);
	uint32_t G = (uint32_t)(clamp01(g) * 255.0f + 0.5f);
	uint32_t B = (uint32_t)(clamp01(b) * 255.0f + 0.5f);
	uint32_t A = (uint32_t)(clamp01(a) * 255.0f + 0.5f);
	return (A << 24) | (R << 16) | (G << 8) | B;
}

static void normalize3(float* v) {
	float l = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (l > 0.0f) {
		float inv = 1.0f / l;
		v[0] *= inv;
		v[1] *= inv;
		v[2] *= inv;
	}
}

/* inverse transpose of the modelview's upper 3x3, row major */
static void normal_matrix(const GLMat* mv, float* out) {
	const float* m = mv->m;
	/* a = the 3x3 in row major: a[r][c] = m[c * 4 + r] */
	float a00 = m[0], a01 = m[4], a02 = m[8];
	float a10 = m[1], a11 = m[5], a12 = m[9];
	float a20 = m[2], a21 = m[6], a22 = m[10];
	float c00 = a11 * a22 - a12 * a21, c01 = a12 * a20 - a10 * a22, c02 = a10 * a21 - a11 * a20;
	float c10 = a02 * a21 - a01 * a22, c11 = a00 * a22 - a02 * a20, c12 = a01 * a20 - a00 * a21;
	float c20 = a01 * a12 - a02 * a11, c21 = a02 * a10 - a00 * a12, c22 = a00 * a11 - a01 * a10;
	float det = a00 * c00 + a01 * c01 + a02 * c02;
	float inv = det != 0.0f ? 1.0f / det : 0.0f;
	/* (A^-1)^T = cofactor matrix / det */
	out[0] = c00 * inv, out[1] = c01 * inv, out[2] = c02 * inv;
	out[3] = c10 * inv, out[4] = c11 * inv, out[5] = c12 * inv;
	out[6] = c20 * inv, out[7] = c21 * inv, out[8] = c22 * inv;
}

/* ---- per draw setup ---- */

static void setup_draw(Setup* s, XEGLContext* c) {
	memset(s, 0, sizeof(*s));
	s->c = c;
	s->mv = c->modelview[c->mv_top];
	s->proj = c->projection[c->proj_top];
	s->lighting = c->lighting;
	s->two_side = c->lighting && c->two_side;
	s->normalize = c->normalize || c->rescale_normal;
	if (s->lighting) {
		normal_matrix(&s->mv, s->nm);
		for (int i = 0; i < GL_MAX_LIGHTS_N; i++) {
			if (!c->light_on[i])
				continue;
			const GLLight* l = &c->lights[i];
			LightSetup* ls = &s->lights[s->nlights++];
			ls->l = l;
			ls->positional = l->position[3] != 0.0f;
			if (ls->positional) {
				float w = l->position[3];
				ls->pos[0] = l->position[0] / w;
				ls->pos[1] = l->position[1] / w;
				ls->pos[2] = l->position[2] / w;
			} else {
				gl_copy(ls->dir, l->position, sizeof(float) * 3);
				normalize3(ls->dir);
			}
			ls->spot = l->spot_cutoff != 180.0f;
			if (ls->spot) {
				gl_copy(ls->spot_dir, l->spot_dir, sizeof(float) * 3);
				normalize3(ls->spot_dir);
				ls->spot_cos = cosf(l->spot_cutoff * 3.14159265358979f / 180.0f);
			}
		}
	}
	s->texture = c->texture_2d ? gl_bound_texture(c) : NULL;
	s->tex = s->texture != NULL;
	s->tex_ident = gl_mat_is_identity(&c->texture[c->tex_top]);
	s->fog = c->fog;
	s->persp = s->tex || s->fog;
	s->flat = c->shade_model == GL_FLAT;

	s->x0 = 0;
	s->y0 = 0;
	s->x1 = c->width;
	s->y1 = c->height;
	/* the viewport and the scissor bound what is drawn (GL y is up) */
	int vx0 = c->vp_x, vy0 = c->height - (c->vp_y + c->vp_h);
	if (vx0 > s->x0)
		s->x0 = vx0;
	if (vy0 > s->y0)
		s->y0 = vy0;
	if (vx0 + c->vp_w < s->x1)
		s->x1 = vx0 + c->vp_w;
	if (vy0 + c->vp_h < s->y1)
		s->y1 = vy0 + c->vp_h;
	if (c->scissor_test) {
		int sx0 = c->sc_x, sy0 = c->height - (c->sc_y + c->sc_h);
		if (sx0 > s->x0)
			s->x0 = sx0;
		if (sy0 > s->y0)
			s->y0 = sy0;
		if (sx0 + c->sc_w < s->x1)
			s->x1 = sx0 + c->sc_w;
		if (sy0 + c->sc_h < s->y1)
			s->y1 = sy0 + c->sc_h;
	}
	s->vx = (float)c->vp_x;
	s->vy = (float)c->vp_y;
	s->vw = (float)c->vp_w;
	s->vh = (float)c->vp_h;
	s->dn = c->depth_near;
	s->df = c->depth_far;

	s->depth_test = c->depth_test && c->depth;
	s->depth_write = s->depth_test && c->depth_mask;
	s->blend = c->blend && !(c->blend_src == GL_ONE && c->blend_dst == GL_ZERO);
	s->alpha_test = c->alpha_test && c->alpha_func != GL_ALWAYS;
	s->opaque = (c->flags & XEGL_OPAQUE) != 0;
	s->write_mask = (c->color_mask[3] ? 0xFF000000u : 0) | (c->color_mask[0] ? 0x00FF0000u : 0) |
					(c->color_mask[1] ? 0x0000FF00u : 0) | (c->color_mask[2] ? 0x000000FFu : 0);
	s->full_mask = s->write_mask == 0xFFFFFFFFu;
	s->offset = c->polygon_offset ? c->offset_units / 65536.0f : 0.0f;
}

/* ---- vertices ---- */

static void light_color(Setup* s, const float* n, const float* eye, const float* vcol,
						const GLMaterial* m, float* out) {
	XEGLContext* c = s->c;
	const float* amb = c->color_material ? vcol : m->ambient;
	const float* dif = c->color_material ? vcol : m->diffuse;
	float r = m->emission[0] + c->model_ambient[0] * amb[0];
	float g = m->emission[1] + c->model_ambient[1] * amb[1];
	float b = m->emission[2] + c->model_ambient[2] * amb[2];
	for (int i = 0; i < s->nlights; i++) {
		const LightSetup* ls = &s->lights[i];
		const GLLight* l = ls->l;
		float L[3], att = 1.0f;
		if (ls->positional) {
			L[0] = ls->pos[0] - eye[0];
			L[1] = ls->pos[1] - eye[1];
			L[2] = ls->pos[2] - eye[2];
			float d2 = L[0] * L[0] + L[1] * L[1] + L[2] * L[2];
			float d = sqrtf(d2);
			if (d > 0.0f) {
				float inv = 1.0f / d;
				L[0] *= inv, L[1] *= inv, L[2] *= inv;
			}
			float k = l->attenuation[0] + l->attenuation[1] * d + l->attenuation[2] * d2;
			att = k > 0.0f ? 1.0f / k : 1.0f;
		} else {
			L[0] = ls->dir[0], L[1] = ls->dir[1], L[2] = ls->dir[2];
		}
		if (ls->spot) {
			float cs = -(L[0] * ls->spot_dir[0] + L[1] * ls->spot_dir[1] + L[2] * ls->spot_dir[2]);
			if (cs < ls->spot_cos)
				continue;
			if (l->spot_exponent > 0.0f)
				att *= powf(cs, l->spot_exponent);
		}
		r += att * l->ambient[0] * amb[0];
		g += att * l->ambient[1] * amb[1];
		b += att * l->ambient[2] * amb[2];
		float ndl = n[0] * L[0] + n[1] * L[1] + n[2] * L[2];
		if (ndl <= 0.0f)
			continue;
		r += att * ndl * l->diffuse[0] * dif[0];
		g += att * ndl * l->diffuse[1] * dif[1];
		b += att * ndl * l->diffuse[2] * dif[2];
		if (m->specular[0] == 0.0f && m->specular[1] == 0.0f && m->specular[2] == 0.0f)
			continue;
		/* viewer at infinity on +z: half vector of L and (0, 0, 1) */
		float H[3] = {L[0], L[1], L[2] + 1.0f};
		normalize3(H);
		float ndh = n[0] * H[0] + n[1] * H[1] + n[2] * H[2];
		if (ndh <= 0.0f)
			continue;
		float sp = m->shininess > 0.0f ? powf(ndh, m->shininess) : 1.0f;
		r += att * sp * l->specular[0] * m->specular[0];
		g += att * sp * l->specular[1] * m->specular[1];
		b += att * sp * l->specular[2] * m->specular[2];
	}
	out[0] = clamp01(r);
	out[1] = clamp01(g);
	out[2] = clamp01(b);
	out[3] = clamp01(dif[3]);
}

static void process_vertex(Setup* s, GLint index, CVert* out) {
	XEGLContext* c = s->c;
	GLVertexIn in;
	gl_fetch(c, index, &in);
	float eye[4];
	gl_mat_xform(&s->mv, in.pos, eye);
	gl_mat_xform(&s->proj, eye, out->clip);
	float ew = eye[3] != 0.0f ? eye[3] : 1.0f;
	float e3[3] = {eye[0] / ew, eye[1] / ew, eye[2] / ew};

	if (s->lighting) {
		const float* nm = s->nm;
		float n[3] = {nm[0] * in.normal[0] + nm[1] * in.normal[1] + nm[2] * in.normal[2],
					  nm[3] * in.normal[0] + nm[4] * in.normal[1] + nm[5] * in.normal[2],
					  nm[6] * in.normal[0] + nm[7] * in.normal[1] + nm[8] * in.normal[2]};
		if (s->normalize)
			normalize3(n);
		light_color(s, n, e3, in.color, &c->material[0], &out->at[A_R]);
		if (s->two_side) {
			float nb[3] = {-n[0], -n[1], -n[2]};
			light_color(s, nb, e3, in.color, &c->material[1], &out->at[A_BR]);
		}
	} else {
		for (int i = 0; i < 4; i++)
			out->at[A_R + i] = clamp01(in.color[i]);
	}

	if (s->tex) {
		float t[4];
		if (s->tex_ident)
			gl_copy(t, in.tex, sizeof(t));
		else
			gl_mat_xform(&c->texture[c->tex_top], in.tex, t);
		float q = t[3] != 0.0f ? t[3] : 1.0f;
		out->at[A_U] = t[0] / q;
		out->at[A_V] = t[1] / q;
	}

	if (s->fog) {
		float d = fabsf(e3[2]), f;
		switch (c->fog_mode) {
		case GL_LINEAR:
			f = c->fog_end != c->fog_start ? (c->fog_end - d) / (c->fog_end - c->fog_start) : 1.0f;
			break;
		case GL_EXP:
			f = expf(-c->fog_density * d);
			break;
		default: {
			float k = c->fog_density * d;
			f = expf(-k * k);
			break;
		}
		}
		out->at[A_FOG] = clamp01(f);
	}
}

/* ---- clipping ---- */

/* signed distance to clip plane p (inside >= 0) */
static inline float plane_dist(const float* v, int p) {
	switch (p) {
	case 0:
		return v[3] + v[0];
	case 1:
		return v[3] - v[0];
	case 2:
		return v[3] + v[1];
	case 3:
		return v[3] - v[1];
	case 4:
		return v[3] + v[2];
	default:
		return v[3] - v[2];
	}
}

static inline unsigned outcode(const float* v) {
	unsigned code = 0;
	for (int p = 0; p < 6; p++)
		if (plane_dist(v, p) < 0.0f)
			code |= 1u << p;
	return code;
}

static void lerp_vert(CVert* out, const CVert* a, const CVert* b, float t) {
	for (int i = 0; i < 4; i++)
		out->clip[i] = a->clip[i] + (b->clip[i] - a->clip[i]) * t;
	for (int i = 0; i < A_N; i++)
		out->at[i] = a->at[i] + (b->at[i] - a->at[i]) * t;
}

#define CLIP_MAX 12

/* Sutherland-Hodgman against every plane in 'planes'; returns the count */
static int clip_polygon(CVert* poly, int n, unsigned planes) {
	CVert tmp[CLIP_MAX];
	CVert* in = poly;
	CVert* out = tmp;
	for (int p = 0; p < 6 && n >= 3; p++) {
		if (!(planes & (1u << p)))
			continue;
		int m = 0;
		for (int i = 0; i < n; i++) {
			const CVert* a = &in[i];
			const CVert* b = &in[(i + 1) % n];
			float da = plane_dist(a->clip, p), db = plane_dist(b->clip, p);
			if (da >= 0.0f && m < CLIP_MAX)
				out[m++] = *a;
			if ((da >= 0.0f) != (db >= 0.0f) && m < CLIP_MAX)
				lerp_vert(&out[m++], a, b, da / (da - db));
		}
		n = m;
		CVert* t = in;
		in = out;
		out = t;
	}
	if (in != poly)
		gl_copy(poly, in, sizeof(CVert) * (size_t)n);
	return n;
}

static void project(const Setup* s, const CVert* v, SVert* o) {
	float invw = v->clip[3] != 0.0f ? 1.0f / v->clip[3] : 0.0f;
	float nx = v->clip[0] * invw, ny = v->clip[1] * invw, nz = v->clip[2] * invw;
	o->x = s->vx + (nx + 1.0f) * 0.5f * s->vw;
	o->y = (float)s->c->height - (s->vy + (ny + 1.0f) * 0.5f * s->vh);
	o->z = s->dn + (nz + 1.0f) * 0.5f * (s->df - s->dn);
	o->invw = invw;
	gl_copy(o->at, v->at, sizeof(o->at));
}

/* ---- fragments ---- */

static inline bool compare(GLenum f, float a, float b) {
	switch (f) {
	case GL_NEVER:
		return false;
	case GL_LESS:
		return a < b;
	case GL_EQUAL:
		return a == b;
	case GL_LEQUAL:
		return a <= b;
	case GL_GREATER:
		return a > b;
	case GL_NOTEQUAL:
		return a != b;
	case GL_GEQUAL:
		return a >= b;
	default:
		return true;
	}
}

static inline float wrap(float u, GLenum mode) {
	if (mode == GL_CLAMP_TO_EDGE)
		return clamp01(u);
	return u - floorf(u);
}

static inline uint32_t texel_at(const GLTexture* t, int x, int y) {
	if (t->wrap_s == GL_CLAMP_TO_EDGE)
		x = x < 0 ? 0 : (x >= t->width ? t->width - 1 : x);
	else
		x = ((x % t->width) + t->width) % t->width;
	if (t->wrap_t == GL_CLAMP_TO_EDGE)
		y = y < 0 ? 0 : (y >= t->height ? t->height - 1 : y);
	else
		y = ((y % t->height) + t->height) % t->height;
	return t->pixels[(size_t)y * t->pitch + x];
}

static void sample(const GLTexture* t, float u, float v, float* out) {
	u = wrap(u, t->wrap_s) * (float)t->width;
	v = wrap(v, t->wrap_t) * (float)t->height;
	if (t->mag_filter != GL_LINEAR) {
		int x = (int)u, y = (int)v;
		uint32_t p = texel_at(t, x, y);
		out[0] = ((p >> 16) & 0xFF) * (1.0f / 255.0f);
		out[1] = ((p >> 8) & 0xFF) * (1.0f / 255.0f);
		out[2] = (p & 0xFF) * (1.0f / 255.0f);
		out[3] = (p >> 24) * (1.0f / 255.0f);
		return;
	}
	u -= 0.5f;
	v -= 0.5f;
	float fu = floorf(u), fv = floorf(v);
	int x = (int)fu, y = (int)fv;
	float ax = u - fu, ay = v - fv;
	uint32_t p00 = texel_at(t, x, y), p10 = texel_at(t, x + 1, y);
	uint32_t p01 = texel_at(t, x, y + 1), p11 = texel_at(t, x + 1, y + 1);
	for (int ch = 0; ch < 4; ch++) {
		int shift = ch == 0 ? 16 : ch == 1 ? 8 : ch == 2 ? 0 : 24;
		float a = (float)((p00 >> shift) & 0xFF), b = (float)((p10 >> shift) & 0xFF);
		float c = (float)((p01 >> shift) & 0xFF), d = (float)((p11 >> shift) & 0xFF);
		float top = a + (b - a) * ax, bot = c + (d - c) * ax;
		out[ch] = (top + (bot - top) * ay) * (1.0f / 255.0f);
	}
}

static void texenv(GLenum mode, const float* env, float* c, const float* t) {
	switch (mode) {
	case GL_REPLACE:
		c[0] = t[0], c[1] = t[1], c[2] = t[2], c[3] = t[3];
		break;
	case GL_DECAL:
		for (int i = 0; i < 3; i++)
			c[i] = c[i] * (1.0f - t[3]) + t[i] * t[3];
		break;
	case GL_ADD:
		for (int i = 0; i < 3; i++)
			c[i] = clamp01(c[i] + t[i]);
		c[3] *= t[3];
		break;
	default: /* GL_MODULATE */
		for (int i = 0; i < 4; i++)
			c[i] *= t[i];
		break;
	}
	(void)env;
}

static void factor(GLenum f, const float* s, const float* d, float* out) {
	switch (f) {
	case GL_ZERO:
		out[0] = out[1] = out[2] = out[3] = 0.0f;
		break;
	case GL_ONE:
		out[0] = out[1] = out[2] = out[3] = 1.0f;
		break;
	case GL_SRC_COLOR:
		gl_copy(out, s, sizeof(float) * 4);
		break;
	case GL_ONE_MINUS_SRC_COLOR:
		for (int i = 0; i < 4; i++)
			out[i] = 1.0f - s[i];
		break;
	case GL_SRC_ALPHA:
		out[0] = out[1] = out[2] = out[3] = s[3];
		break;
	case GL_ONE_MINUS_SRC_ALPHA:
		out[0] = out[1] = out[2] = out[3] = 1.0f - s[3];
		break;
	case GL_DST_ALPHA:
		out[0] = out[1] = out[2] = out[3] = d[3];
		break;
	case GL_ONE_MINUS_DST_ALPHA:
		out[0] = out[1] = out[2] = out[3] = 1.0f - d[3];
		break;
	case GL_DST_COLOR:
		gl_copy(out, d, sizeof(float) * 4);
		break;
	case GL_ONE_MINUS_DST_COLOR:
		for (int i = 0; i < 4; i++)
			out[i] = 1.0f - d[i];
		break;
	default: { /* GL_SRC_ALPHA_SATURATE */
		float k = s[3] < 1.0f - d[3] ? s[3] : 1.0f - d[3];
		out[0] = out[1] = out[2] = k;
		out[3] = 1.0f;
		break;
	}
	}
}

/* color (non premultiplied 0..1) through fog, alpha test, blending and the
 * masks into *dst; false: discarded */
static inline bool fragment_out(const Setup* s, float* col, float fogf, uint32_t* dst) {
	const XEGLContext* c = s->c;
	if (s->fog) {
		for (int i = 0; i < 3; i++)
			col[i] = fogf * col[i] + (1.0f - fogf) * c->fog_color[i];
	}
	if (s->alpha_test && !compare(c->alpha_func, col[3], c->alpha_ref))
		return false;
	if (s->blend) {
		uint32_t p = *dst;
		float d[4] = {((p >> 16) & 0xFF) * (1.0f / 255.0f), ((p >> 8) & 0xFF) * (1.0f / 255.0f),
					  (p & 0xFF) * (1.0f / 255.0f), (p >> 24) * (1.0f / 255.0f)};
		float sf[4], df[4];
		factor(c->blend_src, col, d, sf);
		factor(c->blend_dst, col, d, df);
		for (int i = 0; i < 4; i++)
			col[i] = col[i] * sf[i] + d[i] * df[i];
	}
	uint32_t out = pack(col[0], col[1], col[2], s->opaque ? 1.0f : col[3]);
	if (s->full_mask)
		*dst = out;
	else
		*dst = (*dst & ~s->write_mask) | (out & s->write_mask);
	return true;
}

/* ---- the fast path ----
 *
 * Most drawing is opaque, depth tested with LESS or LEQUAL, all channels
 * written. For it a span of pixels runs through a loop specialised (at
 * compile time) for texturing and fog: colors in 0..255 floats, w divided
 * once per 8 pixels with the attributes stepped linearly in between
 * (subdivided affine, invisible at this size), power of two textures
 * sampled in fixed point.
 */

typedef struct {
	const uint32_t* px;
	int w, h;
	uint32_t wmask, hmask;
	bool repeat_s, repeat_t;
	bool linear;
	float fw, fh;
} FastTex;

/* both texture sizes powers of two: the fixed point sampler applies */
static bool fast_tex(const GLTexture* t, FastTex* f) {
	if (!t || (t->width & (t->width - 1)) || (t->height & (t->height - 1)) ||
		t->pitch != t->width)
		return false;
	f->px = t->pixels;
	f->w = t->width;
	f->h = t->height;
	f->wmask = (uint32_t)t->width - 1;
	f->hmask = (uint32_t)t->height - 1;
	f->repeat_s = t->wrap_s != GL_CLAMP_TO_EDGE;
	f->repeat_t = t->wrap_t != GL_CLAMP_TO_EDGE;
	f->linear = t->mag_filter == GL_LINEAR;
	f->fw = (float)t->width;
	f->fh = (float)t->height;
	return true;
}

/* a + (b - a) * w / 256 per channel, w in 0..256 */
static inline uint32_t lerp_px(uint32_t a, uint32_t b, uint32_t w) {
	uint32_t rb = (((a & 0xFF00FFu) * (256 - w) + (b & 0xFF00FFu) * w) >> 8) & 0xFF00FFu;
	uint32_t ag = (((a >> 8) & 0xFF00FFu) * (256 - w) + ((b >> 8) & 0xFF00FFu) * w) & 0xFF00FF00u;
	return rb | ag;
}

#define TEX_BIAS 8388608.0f /* 2^23: floor by truncation for |coord| < 2^15 texels */

static inline int wrap_i(int i, uint32_t mask, int size, bool repeat) {
	if (repeat)
		return (int)((uint32_t)i & mask);
	return i < 0 ? 0 : (i >= size ? size - 1 : i);
}

static inline uint32_t fast_sample(const FastTex* t, float u, float v) {
	if (!t->linear) {
		int x = (int)(u * t->fw + 32768.0f) - 32768;
		int y = (int)(v * t->fh + 32768.0f) - 32768;
		x = wrap_i(x, t->wmask, t->w, t->repeat_s);
		y = wrap_i(y, t->hmask, t->h, t->repeat_t);
		return t->px[y * t->w + x];
	}
	/* 8 bit fraction */
	int iu = (int)((u * t->fw - 0.5f) * 256.0f + TEX_BIAS) - (int)TEX_BIAS;
	int iv = (int)((v * t->fh - 0.5f) * 256.0f + TEX_BIAS) - (int)TEX_BIAS;
	int x0 = iu >> 8, y0 = iv >> 8;
	uint32_t ax = (uint32_t)iu & 255, ay = (uint32_t)iv & 255;
	int x1 = wrap_i(x0 + 1, t->wmask, t->w, t->repeat_s);
	int y1 = wrap_i(y0 + 1, t->hmask, t->h, t->repeat_t);
	x0 = wrap_i(x0, t->wmask, t->w, t->repeat_s);
	y0 = wrap_i(y0, t->hmask, t->h, t->repeat_t);
	const uint32_t* r0 = t->px + y0 * t->w;
	const uint32_t* r1 = t->px + y1 * t->w;
	return lerp_px(lerp_px(r0[x0], r0[x1], ax), lerp_px(r1[x0], r1[x1], ax), ay);
}

static inline uint32_t sat255(float v) {
	return v <= 0.0f ? 0u : (v >= 255.0f ? 255u : (uint32_t)(v + 0.5f));
}

typedef struct {
	const Setup* s;
	const FastTex* tex;
	GLenum env;
	float fog_rgb[3];	/* 0..255 */
	uint32_t amask;		/* alpha forced to 255 */
	bool zwrite;
} FastCtx;

/* one span of 'count' pixels from v (the interpolants at its first pixel);
 * DF: 0 no depth test, 1 LESS, 2 LEQUAL */
template <bool TEX, bool FOG, int DF>
static void span_fast(const FastCtx* f, float* v, const float* g, int count, uint32_t* c,
					  float* z) {
	constexpr bool P = TEX || FOG;
	constexpr int IC = P ? 2 : 1;
	constexpr int IUV = IC + 4;
	constexpr int IFOG = IUV + (TEX ? 2 : 0);
	constexpr int NA = 4 + (TEX ? 2 : 0) + (FOG ? 1 : 0);
	float zz = v[0], dz = g[0];
	if (!P) {
		float r = v[IC] * 255.0f, gg = v[IC + 1] * 255.0f, b = v[IC + 2] * 255.0f,
			  a = v[IC + 3] * 255.0f;
		float dr = g[IC] * 255.0f, dg = g[IC + 1] * 255.0f, db = g[IC + 2] * 255.0f,
			  da = g[IC + 3] * 255.0f;
		for (int i = 0; i < count; i++) {
			if (DF == 0 || (DF == 1 ? zz < z[i] : zz <= z[i])) {
				c[i] = (sat255(a) << 24 | sat255(r) << 16 | sat255(gg) << 8 | sat255(b)) | f->amask;
				if (DF && f->zwrite)
					z[i] = zz;
			}
			zz += dz, r += dr, gg += dg, b += db, a += da;
		}
		return;
	}
	/* attributes at the current pixel (a) and their step (d), set every
	 * 8 pixels from exact values */
	float a[NA], d[NA];
	float w = 1.0f / v[1];
	for (int k = 0; k < NA; k++)
		a[k] = v[IC + k] * w;
	int i = 0;
	while (i < count) {
		int nb = count - i < 8 ? count - i : 8;
		float fnb = (float)nb;
		float w1 = 1.0f / (v[1] + g[1] * fnb);
		float inv = 1.0f / fnb;
		float end[NA];
		for (int k = 0; k < NA; k++) {
			end[k] = (v[IC + k] + g[IC + k] * fnb) * w1;
			d[k] = (end[k] - a[k]) * inv;
		}
		for (int j = 0; j < nb; j++, i++) {
			if (DF == 0 || (DF == 1 ? zz < z[i] : zz <= z[i])) {
				float r = a[0] * 255.0f, gg = a[1] * 255.0f, b = a[2] * 255.0f,
					  al = a[3] * 255.0f;
				if (TEX) {
					uint32_t t = fast_sample(f->tex, a[4], a[5]);
					float tr = (float)((t >> 16) & 0xFF), tg = (float)((t >> 8) & 0xFF);
					float tb = (float)(t & 0xFF), ta = (float)(t >> 24);
					if (f->env == GL_MODULATE) {
						const float k = 1.0f / 255.0f;
						r *= tr * k, gg *= tg * k, b *= tb * k, al *= ta * k;
					} else if (f->env == GL_REPLACE) {
						r = tr, gg = tg, b = tb, al = ta;
					} else if (f->env == GL_DECAL) {
						float k = ta / 255.0f;
						r += (tr - r) * k, gg += (tg - gg) * k, b += (tb - b) * k;
					} else { /* GL_ADD */
						r += tr, gg += tg, b += tb, al *= ta / 255.0f;
					}
				}
				if (FOG) {
					float fo = a[NA - 1];
					fo = fo < 0.0f ? 0.0f : (fo > 1.0f ? 1.0f : fo);
					r = f->fog_rgb[0] + (r - f->fog_rgb[0]) * fo;
					gg = f->fog_rgb[1] + (gg - f->fog_rgb[1]) * fo;
					b = f->fog_rgb[2] + (b - f->fog_rgb[2]) * fo;
				}
				c[i] = (sat255(al) << 24 | sat255(r) << 16 | sat255(gg) << 8 | sat255(b)) |
					   f->amask;
				if (DF && f->zwrite)
					z[i] = zz;
			}
			zz += dz;
			for (int k = 0; k < NA; k++)
				a[k] += d[k];
		}
		for (int k = 0; k < NA; k++) {
			v[IC + k] += g[IC + k] * fnb;
			a[k] = end[k];
		}
		v[1] += g[1] * fnb;
	}
}

typedef void (*SpanFn)(const FastCtx*, float*, const float*, int, uint32_t*, float*);

template <bool TEX, bool FOG>
static SpanFn span_for(int df) {
	return df == 0 ? span_fast<TEX, FOG, 0> : df == 1 ? span_fast<TEX, FOG, 1> : span_fast<TEX, FOG, 2>;
}

/* the fast span for this draw's state, NULL when it does not apply */
static SpanFn fast_span(const Setup* s, FastCtx* f, FastTex* ft) {
	const XEGLContext* c = s->c;
	if (s->blend || s->alpha_test || !s->full_mask)
		return NULL;
	int df = 0;
	if (s->depth_test) {
		if (c->depth_func == GL_LESS)
			df = 1;
		else if (c->depth_func == GL_LEQUAL)
			df = 2;
		else
			return NULL;
	}
	if (s->tex && !fast_tex(s->texture, ft))
		return NULL;
	f->s = s;
	f->tex = ft;
	f->env = c->tex_env_mode;
	for (int i = 0; i < 3; i++)
		f->fog_rgb[i] = c->fog_color[i] * 255.0f;
	f->amask = s->opaque ? 0xFF000000u : 0;
	f->zwrite = s->depth_write;
	if (s->tex)
		return s->fog ? span_for<true, true>(df) : span_for<true, false>(df);
	return s->fog ? span_for<false, true>(df) : span_for<false, false>(df);
}

/* ---- triangles ---- */

/* interpolants: z, then 1/w and the attributes (over w) or the colors */
#define IP_MAX 9

static void raster_triangle(const Setup* s, const SVert* v0, const SVert* v1, const SVert* v2,
							float zoffset, int band, int nbands) {
	XEGLContext* c = s->c;
	int64_t X0 = fx16(v0->x), Y0 = fx16(v0->y);
	int64_t X1 = fx16(v1->x), Y1 = fx16(v1->y);
	int64_t X2 = fx16(v2->x), Y2 = fx16(v2->y);
	int64_t area = (X1 - X0) * (Y2 - Y0) - (X2 - X0) * (Y1 - Y0);
	if (area == 0)
		return;
	if (area < 0) {
		const SVert* t = v1;
		v1 = v2;
		v2 = t;
		int64_t tx = X1, ty = Y1;
		X1 = X2, Y1 = Y2;
		X2 = tx, Y2 = ty;
	}

	/* bounding box, cut to the drawable area */
	int64_t minX = X0 < X1 ? (X0 < X2 ? X0 : X2) : (X1 < X2 ? X1 : X2);
	int64_t maxX = X0 > X1 ? (X0 > X2 ? X0 : X2) : (X1 > X2 ? X1 : X2);
	int64_t minY = Y0 < Y1 ? (Y0 < Y2 ? Y0 : Y2) : (Y1 < Y2 ? Y1 : Y2);
	int64_t maxY = Y0 > Y1 ? (Y0 > Y2 ? Y0 : Y2) : (Y1 > Y2 ? Y1 : Y2);
	int bx0 = (int)(minX >> 4), bx1 = (int)((maxX + 15) >> 4);
	int by0 = (int)(minY >> 4), by1 = (int)((maxY + 15) >> 4);
	if (bx0 < s->x0)
		bx0 = s->x0;
	if (by0 < s->y0)
		by0 = s->y0;
	if (bx1 > s->x1 - 1)
		bx1 = s->x1 - 1;
	if (by1 > s->y1 - 1)
		by1 = s->y1 - 1;
	if (bx1 < bx0 || by1 < by0)
		return;
	/* none of this thread's bands crosses the triangle: nothing to set up */
	if (nbands > 1) {
		int first = by0 >> BAND_SHIFT, last = by1 >> BAND_SHIFT;
		if (last - first + 1 < nbands) {
			bool mine = false;
			for (int b = first; b <= last && !mine; b++)
				mine = (b % nbands) == band;
			if (!mine)
				return;
		}
	}

	/* edges a -> b: E = A * x + B * y + C at pixel centers, inside >= 0
	 * after the top-left bias */
	int64_t ex[3][2] = {{X0, Y0}, {X1, Y1}, {X2, Y2}};
	int64_t EA[3], EB[3], E0[3];
	for (int e = 0; e < 3; e++) {
		int64_t xa = ex[e][0], ya = ex[e][1];
		int64_t xb = ex[(e + 1) % 3][0], yb = ex[(e + 1) % 3][1];
		int64_t dx = xb - xa, dy = yb - ya;
		EA[e] = -dy;
		EB[e] = dx;
		int64_t px = ((int64_t)bx0 << 4) + 8, py = ((int64_t)by0 << 4) + 8;
		int64_t bias = (dy < 0 || (dy == 0 && dx > 0)) ? 0 : -1;
		E0[e] = dx * (py - ya) - dy * (px - xa) + bias;
	}

	/* attribute planes over the snapped positions */
	float fx0 = (float)X0 / 16.0f, fy0 = (float)Y0 / 16.0f;
	float dx1 = (float)(X1 - X0) / 16.0f, dy1 = (float)(Y1 - Y0) / 16.0f;
	float dx2 = (float)(X2 - X0) / 16.0f, dy2 = (float)(Y2 - Y0) / 16.0f;
	float inv = 1.0f / (dx1 * dy2 - dx2 * dy1);

	float f0[IP_MAX], f1[IP_MAX], f2[IP_MAX];
	int n = 0;
	f0[n] = v0->z, f1[n] = v1->z, f2[n] = v2->z, n++;
	int ip_w = -1, ip_col = n, ip_uv = -1, ip_fog = -1;
	if (s->persp) {
		ip_w = n;
		f0[n] = v0->invw, f1[n] = v1->invw, f2[n] = v2->invw, n++;
		ip_col = n;
		for (int i = 0; i < 4; i++, n++)
			f0[n] = v0->at[A_R + i] * v0->invw, f1[n] = v1->at[A_R + i] * v1->invw,
			f2[n] = v2->at[A_R + i] * v2->invw;
		if (s->tex) {
			ip_uv = n;
			for (int i = 0; i < 2; i++, n++)
				f0[n] = v0->at[A_U + i] * v0->invw, f1[n] = v1->at[A_U + i] * v1->invw,
				f2[n] = v2->at[A_U + i] * v2->invw;
		}
		if (s->fog) {
			ip_fog = n;
			f0[n] = v0->at[A_FOG] * v0->invw, f1[n] = v1->at[A_FOG] * v1->invw,
			f2[n] = v2->at[A_FOG] * v2->invw;
			n++;
		}
	} else {
		for (int i = 0; i < 4; i++, n++)
			f0[n] = v0->at[A_R + i], f1[n] = v1->at[A_R + i], f2[n] = v2->at[A_R + i];
	}
	float gx[IP_MAX], gy[IP_MAX], base[IP_MAX];
	for (int k = 0; k < n; k++) {
		float a = f1[k] - f0[k], b = f2[k] - f0[k];
		gx[k] = (a * dy2 - b * dy1) * inv;
		gy[k] = (b * dx1 - a * dx2) * inv;
		base[k] = f0[k] + gx[k] * (0.5f - fx0) + gy[k] * (0.5f - fy0);
	}
	/* polygon offset: slope part plus units */
	if (zoffset != 0.0f || s->offset != 0.0f) {
		float slope = fabsf(gx[0]) > fabsf(gy[0]) ? fabsf(gx[0]) : fabsf(gy[0]);
		base[0] += c->offset_factor * slope * (zoffset != 0.0f ? 1.0f : 0.0f) + s->offset;
	}

	const GLTexture* tex = s->texture;
	float* depth = c->depth;
	FastCtx fc;
	FastTex ft;
	SpanFn span = fast_span(s, &fc, &ft);
	if (span) {
		/* a depth test needs a depth buffer: span_fast reads z only then */
		float* zrow0 = depth;
		for (int py = by0; py <= by1; py++) {
			if (nbands > 1 && ((py >> BAND_SHIFT) % nbands) != band)
				continue;
			int64_t row = (int64_t)(py - by0) << 4;
			int64_t e0 = E0[0] + EB[0] * row, e1 = E0[1] + EB[1] * row, e2 = E0[2] + EB[2] * row;
			int64_t s0 = EA[0] << 4, s1 = EA[1] << 4, s2 = EA[2] << 4;
			int px = bx0;
			while (px <= bx1 && (e0 | e1 | e2) < 0) {
				px++;
				e0 += s0, e1 += s1, e2 += s2;
			}
			if (px > bx1)
				continue;
			int start = px;
			while (px <= bx1 && (e0 | e1 | e2) >= 0) {
				px++;
				e0 += s0, e1 += s1, e2 += s2;
			}
			float v[IP_MAX];
			for (int k = 0; k < n; k++)
				v[k] = base[k] + gx[k] * (float)start + gy[k] * (float)py;
			span(&fc, v, gx, px - start, c->color + (size_t)py * c->pitch + start,
				 zrow0 ? zrow0 + (size_t)py * c->width + start : NULL);
		}
		return;
	}
	for (int py = by0; py <= by1; py++) {
		if (nbands > 1 && ((py >> BAND_SHIFT) % nbands) != band)
			continue;
		int64_t e0 = E0[0] + EB[0] * ((int64_t)(py - by0) << 4);
		int64_t e1 = E0[1] + EB[1] * ((int64_t)(py - by0) << 4);
		int64_t e2 = E0[2] + EB[2] * ((int64_t)(py - by0) << 4);
		int64_t s0 = EA[0] << 4, s1 = EA[1] << 4, s2 = EA[2] << 4;
		int px = bx0;
		while (px <= bx1 && (e0 | e1 | e2) < 0) {
			px++;
			e0 += s0, e1 += s1, e2 += s2;
		}
		if (px > bx1)
			continue;
		float v[IP_MAX];
		for (int k = 0; k < n; k++)
			v[k] = base[k] + gx[k] * (float)px + gy[k] * (float)py;
		uint32_t* crow = c->color + (size_t)py * c->pitch;
		float* drow = depth ? depth + (size_t)py * c->width : NULL;
		for (; px <= bx1 && (e0 | e1 | e2) >= 0; px++) {
			float z = v[0];
			if (!s->depth_test || compare(c->depth_func, z, drow[px])) {
				float col[4], fogf = 1.0f;
				if (s->persp) {
					float w = 1.0f / v[ip_w];
					col[0] = v[ip_col] * w, col[1] = v[ip_col + 1] * w;
					col[2] = v[ip_col + 2] * w, col[3] = v[ip_col + 3] * w;
					if (tex) {
						float t[4];
						sample(tex, v[ip_uv] * w, v[ip_uv + 1] * w, t);
						texenv(c->tex_env_mode, c->tex_env_color, col, t);
					}
					if (ip_fog >= 0)
						fogf = clamp01(v[ip_fog] * w);
				} else {
					col[0] = v[ip_col], col[1] = v[ip_col + 1];
					col[2] = v[ip_col + 2], col[3] = v[ip_col + 3];
				}
				if (fragment_out(s, col, fogf, crow + px) && s->depth_write)
					drow[px] = z;
			}
			e0 += s0, e1 += s1, e2 += s2;
			for (int k = 0; k < n; k++)
				v[k] += gx[k];
		}
	}
}

/* ---- the bin and the pool ---- */

static void raster_band(CpuPriv* p, int band, int nbands) {
	for (int i = 0; i < p->ntris; i++) {
		const BinTri* t = &p->tris[i];
		raster_triangle(&p->setups[t->setup], &t->v[0], &t->v[1], &t->v[2], t->zoff, band,
						nbands);
	}
}

static void* worker_main(void* arg) {
	Worker* w = (Worker*)arg;
	CpuPriv* p = w->p;
	uint32_t seen = 0;
	while (1) {
		pthread_mutex_lock(&p->mu);
		while (p->job == seen && !p->quit)
			pthread_cond_wait(&p->go, &p->mu);
		if (p->quit) {
			pthread_mutex_unlock(&p->mu);
			break;
		}
		seen = p->job;
		pthread_mutex_unlock(&p->mu);
		raster_band(p, w->index, p->nthreads);
		pthread_mutex_lock(&p->mu);
		if (--p->pending == 0)
			pthread_cond_signal(&p->done);
		pthread_mutex_unlock(&p->mu);
	}
	return NULL;
}

/* rasterize everything binned; 'keep' carries the newest draw's state
 * over (a draw still adding triangles) */
static void bin_flush(CpuPriv* p, bool keep) {
	if (p->ntris) {
		if (p->nthreads > 1) {
			pthread_mutex_lock(&p->mu);
			p->pending = p->nthreads - 1;
			p->job++;
			pthread_cond_broadcast(&p->go);
			pthread_mutex_unlock(&p->mu);
			raster_band(p, 0, p->nthreads);
			pthread_mutex_lock(&p->mu);
			while (p->pending)
				pthread_cond_wait(&p->done, &p->mu);
			pthread_mutex_unlock(&p->mu);
		} else {
			raster_band(p, 0, 1);
		}
		p->ntris = 0;
	}
	if (keep && p->nsetups) {
		p->setups[0] = p->setups[p->nsetups - 1];
		p->nsetups = 1;
	} else {
		p->nsetups = 0;
	}
}

/* the state of a new draw: its triangles refer to it */
static bool bin_setup(CpuPriv* p, const Setup* s) {
	if (p->nsetups == p->capsetups) {
		int n = p->capsetups ? p->capsetups * 2 : 32;
		Setup* t = (Setup*)realloc(p->setups, (unsigned int)(n * sizeof(Setup)));
		if (!t)
			return false;
		p->setups = t;
		p->capsetups = n;
	}
	p->setups[p->nsetups++] = *s;
	return true;
}

static void bin_push(CpuPriv* p, const SVert* a, const SVert* b, const SVert* c, float zoff) {
	if (p->ntris == p->captris) {
		if (p->captris >= BIN_MAX) {
			bin_flush(p, true);
		} else {
			int n = p->captris ? p->captris * 2 : 1024;
			BinTri* t = (BinTri*)realloc(p->tris, (unsigned int)(n * sizeof(BinTri)));
			if (!t) {
				bin_flush(p, true);
			} else {
				p->tris = t;
				p->captris = n;
			}
		}
	}
	BinTri* t = &p->tris[p->ntris++];
	t->v[0] = *a;
	t->v[1] = *b;
	t->v[2] = *c;
	t->zoff = zoff;
	t->setup = p->nsetups - 1;
}

static void pool_start(CpuPriv* p, int threads) {
	p->nthreads = 1;
	if (threads <= 1)
		return;
	if (threads > THREADS_MAX)
		threads = THREADS_MAX;
	pthread_mutex_init(&p->mu, NULL);
	pthread_cond_init(&p->go, NULL);
	pthread_cond_init(&p->done, NULL);
	for (int i = 1; i < threads; i++) {
		Worker* w = &p->workers[i];
		w->p = p;
		w->index = i;
		if (pthread_create(&w->thread, NULL, worker_main, w) != 0)
			break;
		p->nthreads = i + 1;
	}
}

static void pool_stop(CpuPriv* p) {
	if (p->nthreads <= 1)
		return;
	pthread_mutex_lock(&p->mu);
	p->quit = true;
	pthread_cond_broadcast(&p->go);
	pthread_mutex_unlock(&p->mu);
	for (int i = 1; i < p->nthreads; i++)
		pthread_join(p->workers[i].thread, NULL);
	p->nthreads = 1;
}

/* one triangle from the vertex cache: clip, project, cull, light side,
 * flat color, rasterize */
static void triangle(CpuPriv* p, Setup* s, const CVert* a, const CVert* b, const CVert* cv) {
	XEGLContext* c = s->c;
	unsigned oa = outcode(a->clip), ob = outcode(b->clip), oc = outcode(cv->clip);
	if (oa & ob & oc)
		return;
	CVert poly[CLIP_MAX];
	poly[0] = *a;
	poly[1] = *b;
	poly[2] = *cv;
	int n = 3;
	if (oa | ob | oc)
		n = clip_polygon(poly, 3, oa | ob | oc);
	if (n < 3)
		return;

	SVert sv[CLIP_MAX];
	for (int i = 0; i < n; i++)
		project(s, &poly[i], &sv[i]);

	/* winding in the buffer (y down): negative is counterclockwise in GL's
	 * window coordinates */
	float area = 0.0f;
	for (int i = 0; i < n; i++) {
		const SVert* p = &sv[i];
		const SVert* q = &sv[(i + 1) % n];
		area += p->x * q->y - q->x * p->y;
	}
	if (area == 0.0f)
		return;
	bool ccw = area < 0.0f;
	bool front = c->front_face == GL_CCW ? ccw : !ccw;
	if (c->cull_face) {
		if (c->cull_mode == GL_FRONT_AND_BACK)
			return;
		if ((c->cull_mode == GL_BACK && !front) || (c->cull_mode == GL_FRONT && front))
			return;
	}
	int side = (s->two_side && !front) ? A_BR : A_R;
	if (side != A_R || s->flat) {
		/* flat: the last vertex's color (GL's provoking vertex) */
		float flat[4];
		const float* src = &cv->at[side];
		gl_copy(flat, src, sizeof(flat));
		for (int i = 0; i < n; i++) {
			if (s->flat)
				gl_copy(&sv[i].at[A_R], flat, sizeof(flat));
			else
				gl_copy(&sv[i].at[A_R], &sv[i].at[side], sizeof(float) * 4);
		}
	}
	float zoff = c->polygon_offset ? 1.0f : 0.0f;
	for (int i = 1; i + 1 < n; i++)
		bin_push(p, &sv[0], &sv[i], &sv[i + 1], zoff);
}

/* ---- lines and points ---- */

static void raster_line(Setup* s, const CVert* a, const CVert* b) {
	XEGLContext* c = s->c;
	float t0 = 0.0f, t1 = 1.0f;
	for (int p = 0; p < 6; p++) {
		float da = plane_dist(a->clip, p), db = plane_dist(b->clip, p);
		if (da < 0.0f && db < 0.0f)
			return;
		if (da < 0.0f) {
			float t = da / (da - db);
			if (t > t0)
				t0 = t;
		} else if (db < 0.0f) {
			float t = da / (da - db);
			if (t < t1)
				t1 = t;
		}
	}
	if (t0 > t1)
		return;
	CVert ca, cb;
	lerp_vert(&ca, a, b, t0);
	lerp_vert(&cb, a, b, t1);
	SVert p, q;
	project(s, &ca, &p);
	project(s, &cb, &q);
	if (s->flat)
		gl_copy(p.at, q.at, sizeof(float) * 4);
	float dx = q.x - p.x, dy = q.y - p.y;
	int steps = (int)(fabsf(dx) > fabsf(dy) ? fabsf(dx) : fabsf(dy)) + 1;
	for (int i = 0; i < steps; i++) {
		float t = steps > 1 ? (float)i / (float)(steps - 1) : 0.0f;
		int x = (int)(p.x + dx * t), y = (int)(p.y + dy * t);
		if (x < s->x0 || y < s->y0 || x >= s->x1 || y >= s->y1)
			continue;
		float z = p.z + (q.z - p.z) * t;
		float* d = c->depth ? &c->depth[(size_t)y * c->width + x] : NULL;
		if (s->depth_test && !compare(c->depth_func, z, *d))
			continue;
		float col[4];
		for (int k = 0; k < 4; k++)
			col[k] = p.at[A_R + k] + (q.at[A_R + k] - p.at[A_R + k]) * t;
		float fogf = s->fog ? clamp01(p.at[A_FOG] + (q.at[A_FOG] - p.at[A_FOG]) * t) : 1.0f;
		if (fragment_out(s, col, fogf, c->color + (size_t)y * c->pitch + x) && s->depth_write)
			*d = z;
	}
}

static void raster_point(Setup* s, const CVert* v) {
	XEGLContext* c = s->c;
	if (outcode(v->clip))
		return;
	SVert p;
	project(s, v, &p);
	int size = (int)(c->point_size + 0.5f);
	if (size < 1)
		size = 1;
	int x0 = (int)(p.x - size * 0.5f + 0.5f), y0 = (int)(p.y - size * 0.5f + 0.5f);
	for (int y = y0; y < y0 + size; y++)
		for (int x = x0; x < x0 + size; x++) {
			if (x < s->x0 || y < s->y0 || x >= s->x1 || y >= s->y1)
				continue;
			float* d = c->depth ? &c->depth[(size_t)y * c->width + x] : NULL;
			if (s->depth_test && !compare(c->depth_func, p.z, *d))
				continue;
			float col[4] = {p.at[A_R], p.at[A_G], p.at[A_B], p.at[A_A]};
			float fogf = s->fog ? p.at[A_FOG] : 1.0f;
			if (fragment_out(s, col, fogf, c->color + (size_t)y * c->pitch + x) &&
				s->depth_write)
				*d = p.z;
		}
}

/* ---- the backend ---- */

static uint32_t index_at(GLenum type, const void* indices, GLint i) {
	switch (type) {
	case GL_UNSIGNED_BYTE:
		return ((const uint8_t*)indices)[i];
	case GL_UNSIGNED_SHORT:
		return ((const uint16_t*)indices)[i];
	default:
		return ((const uint32_t*)indices)[i];
	}
}

static void cpu_draw(XEGLContext* c, GLenum mode, GLint first, GLsizei count, GLenum itype,
					 const void* indices) {
	CpuPriv* p = (CpuPriv*)c->priv;
	Setup s;
	setup_draw(&s, c);
	if (s.x1 <= s.x0 || s.y1 <= s.y0)
		return;
	bool tris = mode == GL_TRIANGLES || mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN;
	if (tris) {
		/* triangles go to the bin, with this draw's state */
		if (!bin_setup(p, &s)) {
			bin_flush(p, false);
			if (!bin_setup(p, &s)) {
				gl_error(c, GL_OUT_OF_MEMORY);
				return;
			}
		}
	} else {
		/* lines and points are drawn now, over what is binned */
		bin_flush(p, false);
	}

	/* the vertices this draw uses: transformed and lit once each */
	uint32_t lo = (uint32_t)first, hi = (uint32_t)(first + count - 1);
	if (indices) {
		lo = 0xFFFFFFFFu, hi = 0;
		for (GLsizei i = 0; i < count; i++) {
			uint32_t k = index_at(itype, indices, i);
			lo = k < lo ? k : lo;
			hi = k > hi ? k : hi;
		}
	}
	uint32_t span = hi - lo + 1;
	if (span > 4u * 1024 * 1024) {
		gl_error(c, GL_OUT_OF_MEMORY);
		return;
	}
	if ((int)span > p->cap) {
		CVert* nc = (CVert*)realloc(p->cache, (unsigned int)(span * sizeof(CVert)));
		if (!nc) {
			gl_error(c, GL_OUT_OF_MEMORY);
			return;
		}
		p->cache = nc;
		p->cap = (int)span;
	}
	CVert* vc = p->cache;
	for (uint32_t i = 0; i < span; i++)
		process_vertex(&s, (GLint)(lo + i), &vc[i]);

#define V(i) (&vc[(indices ? index_at(itype, indices, (i)) : (uint32_t)(first + (i))) - lo])
	switch (mode) {
	case GL_TRIANGLES:
		for (GLsizei i = 0; i + 2 < count; i += 3)
			triangle(p, &s, V(i), V(i + 1), V(i + 2));
		break;
	case GL_TRIANGLE_STRIP:
		for (GLsizei i = 0; i + 2 < count; i++) {
			/* every other triangle swaps two vertices to keep the winding */
			if (i & 1)
				triangle(p, &s, V(i + 1), V(i), V(i + 2));
			else
				triangle(p, &s, V(i), V(i + 1), V(i + 2));
		}
		break;
	case GL_TRIANGLE_FAN:
		for (GLsizei i = 1; i + 1 < count; i++)
			triangle(p, &s, V(0), V(i), V(i + 1));
		break;
	case GL_LINES:
		for (GLsizei i = 0; i + 1 < count; i += 2)
			raster_line(&s, V(i), V(i + 1));
		break;
	case GL_LINE_STRIP:
	case GL_LINE_LOOP:
		for (GLsizei i = 0; i + 1 < count; i++)
			raster_line(&s, V(i), V(i + 1));
		if (mode == GL_LINE_LOOP && count > 2)
			raster_line(&s, V(count - 1), V(0));
		break;
	default: /* GL_POINTS */
		for (GLsizei i = 0; i < count; i++)
			raster_point(&s, V(i));
		break;
	}
#undef V
}

/* ---- for GPU backends: triangles with the vertex work done ---- */

static CVert* gpu_cache;
static int gpu_cache_cap;

int gl_cpu_triangle_vertices(GLenum mode, GLsizei count) {
	switch (mode) {
	case GL_TRIANGLES:
		return count / 3 * 3;
	case GL_TRIANGLE_STRIP:
	case GL_TRIANGLE_FAN:
		return count > 2 ? (count - 2) * 3 : 0;
	default:
		return 0;
	}
}

static void put_gpu(float* o, const CVert* v, bool opaque) {
	o[0] = v->clip[0];
	o[1] = v->clip[1];
	/* GL's -w..w depth range to the core's 0..w */
	o[2] = (v->clip[2] + v->clip[3]) * 0.5f;
	o[3] = v->clip[3];
	o[4] = v->at[A_R];
	o[5] = v->at[A_G];
	o[6] = v->at[A_B];
	o[7] = opaque ? 1.0f : v->at[A_A];
	o[8] = v->at[A_U];
	o[9] = v->at[A_V];
	o[10] = v->at[A_FOG];
	o[11] = 0.0f;
}

int gl_cpu_triangles(XEGLContext* c, GLenum mode, GLint first, GLsizei count, GLenum itype,
					 const void* indices, float* out, int room) {
	int need = gl_cpu_triangle_vertices(mode, count);
	if (need > room)
		return -1;
	if (!need)
		return 0;
	Setup s;
	setup_draw(&s, c);
	if (!s.fog) {
		/* the vertex's fog factor is read anyway: none */
	}
	uint32_t lo = (uint32_t)first, hi = (uint32_t)(first + count - 1);
	if (indices) {
		lo = 0xFFFFFFFFu, hi = 0;
		for (GLsizei i = 0; i < count; i++) {
			uint32_t k = index_at(itype, indices, i);
			lo = k < lo ? k : lo;
			hi = k > hi ? k : hi;
		}
	}
	uint32_t span = hi - lo + 1;
	if (span > 4u * 1024 * 1024)
		return -1;
	if ((int)span > gpu_cache_cap) {
		CVert* nc = (CVert*)realloc(gpu_cache, (unsigned int)(span * sizeof(CVert)));
		if (!nc)
			return -1;
		gpu_cache = nc;
		gpu_cache_cap = (int)span;
	}
	CVert* vc = gpu_cache;
	for (uint32_t i = 0; i < span; i++) {
		process_vertex(&s, (GLint)(lo + i), &vc[i]);
		if (!s.fog)
			vc[i].at[A_FOG] = 1.0f;
		if (!s.tex)
			vc[i].at[A_U] = vc[i].at[A_V] = 0.0f;
	}
	bool opaque = (c->flags & XEGL_OPAQUE) && !c->blend;
#define V(i) (&vc[(indices ? index_at(itype, indices, (i)) : (uint32_t)(first + (i))) - lo])
	int n = 0;
	switch (mode) {
	case GL_TRIANGLES:
		for (GLsizei i = 0; i + 2 < count; i += 3, n += 3) {
			put_gpu(out + (n + 0) * 12, V(i), opaque);
			put_gpu(out + (n + 1) * 12, V(i + 1), opaque);
			put_gpu(out + (n + 2) * 12, V(i + 2), opaque);
		}
		break;
	case GL_TRIANGLE_STRIP:
		for (GLsizei i = 0; i + 2 < count; i++, n += 3) {
			bool odd = i & 1;
			put_gpu(out + (n + 0) * 12, V(odd ? i + 1 : i), opaque);
			put_gpu(out + (n + 1) * 12, V(odd ? i : i + 1), opaque);
			put_gpu(out + (n + 2) * 12, V(i + 2), opaque);
		}
		break;
	default: /* GL_TRIANGLE_FAN */
		for (GLsizei i = 1; i + 1 < count; i++, n += 3) {
			put_gpu(out + (n + 0) * 12, V(0), opaque);
			put_gpu(out + (n + 1) * 12, V(i), opaque);
			put_gpu(out + (n + 2) * 12, V(i + 1), opaque);
		}
		break;
	}
#undef V
	return n;
}

static void cpu_clear(XEGLContext* c, GLbitfield mask) {
	bin_flush((CpuPriv*)c->priv, false);
	int x0 = 0, y0 = 0, x1 = c->width, y1 = c->height;
	if (c->scissor_test) {
		int sy0 = c->height - (c->sc_y + c->sc_h);
		x0 = c->sc_x > 0 ? c->sc_x : 0;
		y0 = sy0 > 0 ? sy0 : 0;
		x1 = c->sc_x + c->sc_w < c->width ? c->sc_x + c->sc_w : c->width;
		y1 = sy0 + c->sc_h < c->height ? sy0 + c->sc_h : c->height;
	}
	if (x1 <= x0 || y1 <= y0)
		return;
	if (mask & GL_COLOR_BUFFER_BIT) {
		const float* cc = c->clear_color;
		uint32_t v = pack(cc[0], cc[1], cc[2], (c->flags & XEGL_OPAQUE) ? 1.0f : cc[3]);
		uint32_t wm = (c->color_mask[3] ? 0xFF000000u : 0) | (c->color_mask[0] ? 0x00FF0000u : 0) |
					  (c->color_mask[1] ? 0x0000FF00u : 0) | (c->color_mask[2] ? 0x000000FFu : 0);
		ChGpuSurface surf = {c->color, c->width, c->height, c->pitch};
		if (wm == 0xFFFFFFFFu && ChGpuFill(&surf, x0, y0, x1 - x0, y1 - y0, v)) {
			/* the GPU filled it */
		} else if (wm) {
			for (int y = y0; y < y1; y++) {
				uint32_t* row = c->color + (size_t)y * c->pitch;
				if (wm == 0xFFFFFFFFu)
					for (int x = x0; x < x1; x++)
						row[x] = v;
				else
					for (int x = x0; x < x1; x++)
						row[x] = (row[x] & ~wm) | (v & wm);
			}
		}
	}
	if ((mask & GL_DEPTH_BUFFER_BIT) && c->depth && c->depth_mask) {
		float d = c->clear_depth;
		for (int y = y0; y < y1; y++) {
			float* row = c->depth + (size_t)y * c->width;
			for (int x = x0; x < x1; x++)
				row[x] = d;
		}
	}
}

static bool cpu_init(XEGLContext* c) {
	CpuPriv* p = (CpuPriv*)calloc(1, sizeof(CpuPriv));
	if (!p)
		return false;
	c->priv = p;
	int threads = (int)((c->flags >> XEGL_THREADS_SHIFT) & 0xF);
	pool_start(p, threads ? threads : XEGL_THREADS_DEFAULT);
	return true;
}

static void cpu_fini(XEGLContext* c) {
	CpuPriv* p = (CpuPriv*)c->priv;
	if (p) {
		bin_flush(p, false);
		pool_stop(p);
		free(p->cache);
		free(p->setups);
		free(p->tris);
		free(p);
	}
	c->priv = NULL;
}

static void cpu_retarget(XEGLContext* c) {
	/* XEGLSetTarget finished the bin before the buffer changed */
	(void)c;
}

static void cpu_finish(XEGLContext* c) {
	bin_flush((CpuPriv*)c->priv, false);
}

static const GLBackend cpu_backend = {
	"cpu", cpu_init, cpu_fini, cpu_retarget, cpu_clear, cpu_draw, cpu_finish, NULL,
};

const GLBackend* GlCpuProbe(int fd) {
	(void)fd;
	return &cpu_backend;
}
