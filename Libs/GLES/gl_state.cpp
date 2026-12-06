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
 * The OpenGL ES 1.1 API: state, matrices, arrays, buffer objects and
 * textures. Drawing and clearing go to the context's renderer.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <_xeneva.h>
#include "gles_internal.h"

#define CTX_OR_RETURN(...)                                                                         \
	XEGLContext* c = gl_current();                                                                 \
	if (!c)                                                                                        \
		return __VA_ARGS__;

void gl_error(XEGLContext* c, GLenum e) {
	if (c && c->error == GL_NO_ERROR)
		c->error = e;
}

static void changed(XEGLContext* c) {
	c->generation++;
}

/* drawing already asked for may still read what is about to change */
static void sync(XEGLContext* c) {
	if (c->backend && c->backend->finish)
		c->backend->finish(c);
}

/* ---- matrices ---- */

void gl_mat_identity(GLMat* m) {
	memset(m, 0, sizeof(*m));
	m->m[0] = m->m[5] = m->m[10] = m->m[15] = 1.0f;
}

void gl_mat_mul(GLMat* r, const GLMat* a, const GLMat* b) {
	GLMat t;
	for (int col = 0; col < 4; col++)
		for (int row = 0; row < 4; row++) {
			float s = 0.0f;
			for (int k = 0; k < 4; k++)
				s += a->m[k * 4 + row] * b->m[col * 4 + k];
			t.m[col * 4 + row] = s;
		}
	*r = t;
}

void gl_mat_xform(const GLMat* m, const float in[4], float out[4]) {
	const float* a = m->m;
	float x = in[0], y = in[1], z = in[2], w = in[3];
	out[0] = a[0] * x + a[4] * y + a[8] * z + a[12] * w;
	out[1] = a[1] * x + a[5] * y + a[9] * z + a[13] * w;
	out[2] = a[2] * x + a[6] * y + a[10] * z + a[14] * w;
	out[3] = a[3] * x + a[7] * y + a[11] * z + a[15] * w;
}

bool gl_mat_is_identity(const GLMat* m) {
	for (int i = 0; i < 16; i++)
		if (m->m[i] != ((i % 5) == 0 ? 1.0f : 0.0f))
			return false;
	return true;
}

static GLMat* top(XEGLContext* c) {
	switch (c->matrix_mode) {
	case GL_PROJECTION:
		return &c->projection[c->proj_top];
	case GL_TEXTURE:
		return &c->texture[c->tex_top];
	default:
		return &c->modelview[c->mv_top];
	}
}

static void mult_top(XEGLContext* c, const GLMat* m) {
	GLMat* t = top(c);
	gl_mat_mul(t, t, m);
	changed(c);
}

void glMatrixMode(GLenum mode) {
	CTX_OR_RETURN();
	if (mode != GL_MODELVIEW && mode != GL_PROJECTION && mode != GL_TEXTURE) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	c->matrix_mode = mode;
}

void glLoadIdentity(void) {
	CTX_OR_RETURN();
	gl_mat_identity(top(c));
	changed(c);
}

void glLoadMatrixf(const GLfloat* m) {
	CTX_OR_RETURN();
	gl_copy(top(c)->m, m, sizeof(float) * 16);
	changed(c);
}

void glMultMatrixf(const GLfloat* m) {
	CTX_OR_RETURN();
	GLMat t;
	gl_copy(t.m, m, sizeof(float) * 16);
	mult_top(c, &t);
}

void glPushMatrix(void) {
	CTX_OR_RETURN();
	int* depth;
	int limit;
	GLMat* stack;
	switch (c->matrix_mode) {
	case GL_PROJECTION:
		depth = &c->proj_top, limit = GL_PROJECTION_DEPTH, stack = c->projection;
		break;
	case GL_TEXTURE:
		depth = &c->tex_top, limit = GL_TEXTURE_DEPTH, stack = c->texture;
		break;
	default:
		depth = &c->mv_top, limit = GL_MODELVIEW_DEPTH, stack = c->modelview;
		break;
	}
	if (*depth + 1 >= limit) {
		gl_error(c, GL_STACK_OVERFLOW);
		return;
	}
	stack[*depth + 1] = stack[*depth];
	(*depth)++;
}

void glPopMatrix(void) {
	CTX_OR_RETURN();
	int* depth = c->matrix_mode == GL_PROJECTION ? &c->proj_top
				 : c->matrix_mode == GL_TEXTURE	 ? &c->tex_top
												 : &c->mv_top;
	if (*depth == 0) {
		gl_error(c, GL_STACK_UNDERFLOW);
		return;
	}
	(*depth)--;
	changed(c);
}

void glTranslatef(GLfloat x, GLfloat y, GLfloat z) {
	CTX_OR_RETURN();
	GLMat t;
	gl_mat_identity(&t);
	t.m[12] = x;
	t.m[13] = y;
	t.m[14] = z;
	mult_top(c, &t);
}

void glScalef(GLfloat x, GLfloat y, GLfloat z) {
	CTX_OR_RETURN();
	GLMat t;
	gl_mat_identity(&t);
	t.m[0] = x;
	t.m[5] = y;
	t.m[10] = z;
	mult_top(c, &t);
}

void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z) {
	CTX_OR_RETURN();
	float len = sqrtf(x * x + y * y + z * z);
	if (len == 0.0f)
		return;
	x /= len;
	y /= len;
	z /= len;
	float a = angle * 3.14159265358979f / 180.0f;
	float s = sinf(a), co = cosf(a), t = 1.0f - co;
	GLMat r;
	gl_mat_identity(&r);
	r.m[0] = x * x * t + co;
	r.m[1] = y * x * t + z * s;
	r.m[2] = x * z * t - y * s;
	r.m[4] = x * y * t - z * s;
	r.m[5] = y * y * t + co;
	r.m[6] = y * z * t + x * s;
	r.m[8] = x * z * t + y * s;
	r.m[9] = y * z * t - x * s;
	r.m[10] = z * z * t + co;
	mult_top(c, &r);
}

void glFrustumf(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {
	CTX_OR_RETURN();
	if (n <= 0.0f || f <= 0.0f || l == r || b == t || n == f) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	GLMat m;
	memset(&m, 0, sizeof(m));
	m.m[0] = 2.0f * n / (r - l);
	m.m[5] = 2.0f * n / (t - b);
	m.m[8] = (r + l) / (r - l);
	m.m[9] = (t + b) / (t - b);
	m.m[10] = -(f + n) / (f - n);
	m.m[11] = -1.0f;
	m.m[14] = -2.0f * f * n / (f - n);
	mult_top(c, &m);
}

void glOrthof(GLfloat l, GLfloat r, GLfloat b, GLfloat t, GLfloat n, GLfloat f) {
	CTX_OR_RETURN();
	if (l == r || b == t || n == f) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	GLMat m;
	gl_mat_identity(&m);
	m.m[0] = 2.0f / (r - l);
	m.m[5] = 2.0f / (t - b);
	m.m[10] = -2.0f / (f - n);
	m.m[12] = -(r + l) / (r - l);
	m.m[13] = -(t + b) / (t - b);
	m.m[14] = -(f + n) / (f - n);
	mult_top(c, &m);
}

/* ---- defaults ---- */

static void set4(float* d, float a, float b, float c_, float e) {
	d[0] = a;
	d[1] = b;
	d[2] = c_;
	d[3] = e;
}

void gl_state_init(XEGLContext* c) {
	c->error = GL_NO_ERROR;
	for (int i = 0; i < GL_MODELVIEW_DEPTH; i++)
		gl_mat_identity(&c->modelview[i]);
	for (int i = 0; i < GL_PROJECTION_DEPTH; i++)
		gl_mat_identity(&c->projection[i]);
	for (int i = 0; i < GL_TEXTURE_DEPTH; i++)
		gl_mat_identity(&c->texture[i]);
	c->mv_top = c->proj_top = c->tex_top = 0;
	c->matrix_mode = GL_MODELVIEW;
	c->vp_x = c->vp_y = 0;
	c->vp_w = c->width;
	c->vp_h = c->height;
	c->depth_near = 0.0f;
	c->depth_far = 1.0f;
	c->sc_x = c->sc_y = 0;
	c->sc_w = c->width;
	c->sc_h = c->height;
	set4(c->clear_color, 0, 0, 0, 0);
	c->clear_depth = 1.0f;
	c->depth_func = GL_LESS;
	c->depth_mask = true;
	c->color_mask[0] = c->color_mask[1] = c->color_mask[2] = c->color_mask[3] = true;
	c->cull_mode = GL_BACK;
	c->front_face = GL_CCW;
	c->shade_model = GL_SMOOTH;
	c->blend_src = GL_ONE;
	c->blend_dst = GL_ZERO;
	c->alpha_func = GL_ALWAYS;
	c->alpha_ref = 0.0f;
	c->point_size = c->line_width = 1.0f;
	set4(c->cur_color, 1, 1, 1, 1);
	c->cur_normal[0] = c->cur_normal[1] = 0.0f;
	c->cur_normal[2] = 1.0f;
	set4(c->cur_tex, 0, 0, 0, 1);
	for (int i = 0; i < GL_MAX_LIGHTS_N; i++) {
		GLLight* l = &c->lights[i];
		set4(l->ambient, 0, 0, 0, 1);
		if (i == 0) {
			set4(l->diffuse, 1, 1, 1, 1);
			set4(l->specular, 1, 1, 1, 1);
		} else {
			set4(l->diffuse, 0, 0, 0, 1);
			set4(l->specular, 0, 0, 0, 1);
		}
		set4(l->position, 0, 0, 1, 0);
		l->spot_dir[0] = l->spot_dir[1] = 0.0f;
		l->spot_dir[2] = -1.0f;
		l->spot_exponent = 0.0f;
		l->spot_cutoff = 180.0f;
		l->attenuation[0] = 1.0f;
		l->attenuation[1] = l->attenuation[2] = 0.0f;
		c->light_on[i] = false;
	}
	set4(c->model_ambient, 0.2f, 0.2f, 0.2f, 1.0f);
	c->two_side = false;
	for (int f = 0; f < 2; f++) {
		set4(c->material[f].ambient, 0.2f, 0.2f, 0.2f, 1.0f);
		set4(c->material[f].diffuse, 0.8f, 0.8f, 0.8f, 1.0f);
		set4(c->material[f].specular, 0, 0, 0, 1);
		set4(c->material[f].emission, 0, 0, 0, 1);
		c->material[f].shininess = 0.0f;
	}
	c->fog_mode = GL_EXP;
	c->fog_density = 1.0f;
	c->fog_start = 0.0f;
	c->fog_end = 1.0f;
	set4(c->fog_color, 0, 0, 0, 0);
	memset(&c->vertex_array, 0, sizeof(GLArray));
	memset(&c->normal_array, 0, sizeof(GLArray));
	memset(&c->color_array, 0, sizeof(GLArray));
	memset(&c->texcoord_array, 0, sizeof(GLArray));
	c->vertex_array.size = 4;
	c->vertex_array.type = GL_FLOAT;
	c->normal_array.size = 3;
	c->normal_array.type = GL_FLOAT;
	c->color_array.size = 4;
	c->color_array.type = GL_FLOAT;
	c->texcoord_array.size = 4;
	c->texcoord_array.type = GL_FLOAT;
	c->tex_env_mode = GL_MODULATE;
	set4(c->tex_env_color, 0, 0, 0, 0);
	c->generation = 1;
}

void gl_state_free(XEGLContext* c) {
	for (int i = 0; i < c->buffer_count; i++)
		free(c->buffers[i].data);
	free(c->buffers);
	for (int i = 0; i < c->texture_count; i++)
		if (!c->textures[i].external)
			free(c->textures[i].pixels);
	free(c->textures);
	c->buffers = NULL;
	c->textures = NULL;
	c->buffer_count = c->texture_count = 0;
}

/* ---- errors, strings, queries ---- */

GLenum glGetError(void) {
	CTX_OR_RETURN(GL_NO_ERROR);
	GLenum e = c->error;
	c->error = GL_NO_ERROR;
	return e;
}

const GLubyte* glGetString(GLenum name) {
	XEGLContext* c = gl_current();
	switch (name) {
	case GL_VENDOR:
		return (const GLubyte*)"XenevaOS";
	case GL_RENDERER:
		return (const GLubyte*)(c && c->backend ? c->backend->name : "none");
	case GL_VERSION:
		return (const GLubyte*)"OpenGL ES-CM 1.1";
	case GL_EXTENSIONS:
		return (const GLubyte*)"GL_OES_element_index_uint";
	default:
		gl_error(c, GL_INVALID_ENUM);
		return NULL;
	}
}

static bool* cap_flag(XEGLContext* c, GLenum cap) {
	if (cap >= GL_LIGHT0 && cap < GL_LIGHT0 + GL_MAX_LIGHTS_N)
		return &c->light_on[cap - GL_LIGHT0];
	switch (cap) {
	case GL_DEPTH_TEST:
		return &c->depth_test;
	case GL_CULL_FACE:
		return &c->cull_face;
	case GL_LIGHTING:
		return &c->lighting;
	case GL_TEXTURE_2D:
		return &c->texture_2d;
	case GL_BLEND:
		return &c->blend;
	case GL_FOG:
		return &c->fog;
	case GL_COLOR_MATERIAL:
		return &c->color_material;
	case GL_NORMALIZE:
		return &c->normalize;
	case GL_RESCALE_NORMAL:
		return &c->rescale_normal;
	case GL_SCISSOR_TEST:
		return &c->scissor_test;
	case GL_ALPHA_TEST:
		return &c->alpha_test;
	case GL_POLYGON_OFFSET_FILL:
		return &c->polygon_offset;
	default:
		return NULL;
	}
}

/* accepted, nothing to do: dithering, smoothing, multisampling, stencil */
static bool cap_ignored(GLenum cap) {
	return cap == GL_DITHER || cap == GL_POINT_SMOOTH || cap == GL_LINE_SMOOTH ||
		   cap == GL_MULTISAMPLE || cap == GL_STENCIL_TEST;
}

static void set_cap(GLenum cap, bool on) {
	CTX_OR_RETURN();
	bool* f = cap_flag(c, cap);
	if (!f) {
		if (!cap_ignored(cap))
			gl_error(c, GL_INVALID_ENUM);
		return;
	}
	*f = on;
	changed(c);
}

void glEnable(GLenum cap) {
	set_cap(cap, true);
}

void glDisable(GLenum cap) {
	set_cap(cap, false);
}

GLboolean glIsEnabled(GLenum cap) {
	CTX_OR_RETURN(GL_FALSE);
	bool* f = cap_flag(c, cap);
	return f && *f ? GL_TRUE : GL_FALSE;
}

void glGetIntegerv(GLenum pname, GLint* p) {
	CTX_OR_RETURN();
	switch (pname) {
	case GL_VIEWPORT:
		p[0] = c->vp_x, p[1] = c->vp_y, p[2] = c->vp_w, p[3] = c->vp_h;
		break;
	case GL_SCISSOR_BOX:
		p[0] = c->sc_x, p[1] = c->sc_y, p[2] = c->sc_w, p[3] = c->sc_h;
		break;
	case GL_MAX_LIGHTS:
		p[0] = GL_MAX_LIGHTS_N;
		break;
	case GL_MAX_TEXTURE_SIZE:
		p[0] = GL_MAX_TEX_SIZE;
		break;
	case GL_MAX_MODELVIEW_STACK_DEPTH:
		p[0] = GL_MODELVIEW_DEPTH;
		break;
	case GL_MATRIX_MODE:
		p[0] = (GLint)c->matrix_mode;
		break;
	case GL_DEPTH_FUNC:
		p[0] = (GLint)c->depth_func;
		break;
	case GL_CULL_FACE_MODE:
		p[0] = (GLint)c->cull_mode;
		break;
	case GL_FRONT_FACE:
		p[0] = (GLint)c->front_face;
		break;
	case GL_SHADE_MODEL:
		p[0] = (GLint)c->shade_model;
		break;
	default:
		gl_error(c, GL_INVALID_ENUM);
		break;
	}
}

void glGetFloatv(GLenum pname, GLfloat* p) {
	CTX_OR_RETURN();
	switch (pname) {
	case GL_DEPTH_RANGE:
		p[0] = c->depth_near, p[1] = c->depth_far;
		break;
	case GL_DEPTH_CLEAR_VALUE:
		p[0] = c->clear_depth;
		break;
	case GL_FOG_COLOR:
		gl_copy(p, c->fog_color, sizeof(float) * 4);
		break;
	case GL_LIGHT_MODEL_AMBIENT:
		gl_copy(p, c->model_ambient, sizeof(float) * 4);
		break;
	default:
		gl_error(c, GL_INVALID_ENUM);
		break;
	}
}

void glFinish(void) {
	CTX_OR_RETURN();
	if (c->backend && c->backend->finish)
		c->backend->finish(c);
}

void glFlush(void) {
	glFinish();
}

void glHint(GLenum target, GLenum mode) {
	(void)target;
	(void)mode;
}

/* ---- per fragment, rasterization ---- */

static float clampf01(float v) {
	return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

void glViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
	CTX_OR_RETURN();
	if (width < 0 || height < 0) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	c->vp_x = x, c->vp_y = y, c->vp_w = width, c->vp_h = height;
	changed(c);
}

void glScissor(GLint x, GLint y, GLsizei width, GLsizei height) {
	CTX_OR_RETURN();
	if (width < 0 || height < 0) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	c->sc_x = x, c->sc_y = y, c->sc_w = width, c->sc_h = height;
	changed(c);
}

void glDepthRangef(GLclampf n, GLclampf f) {
	CTX_OR_RETURN();
	c->depth_near = clampf01(n);
	c->depth_far = clampf01(f);
	changed(c);
}

void glClearColor(GLclampf r, GLclampf g, GLclampf b, GLclampf a) {
	CTX_OR_RETURN();
	set4(c->clear_color, clampf01(r), clampf01(g), clampf01(b), clampf01(a));
}

void glClearDepthf(GLclampf d) {
	CTX_OR_RETURN();
	c->clear_depth = clampf01(d);
}

void glClear(GLbitfield mask) {
	CTX_OR_RETURN();
	if (mask & ~(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	if (c->backend)
		c->backend->clear(c, mask);
}

static bool is_compare(GLenum f) {
	return f >= GL_NEVER && f <= GL_ALWAYS;
}

void glDepthFunc(GLenum func) {
	CTX_OR_RETURN();
	if (!is_compare(func)) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	c->depth_func = func;
	changed(c);
}

void glDepthMask(GLboolean flag) {
	CTX_OR_RETURN();
	c->depth_mask = flag != GL_FALSE;
	changed(c);
}

void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
	CTX_OR_RETURN();
	c->color_mask[0] = r != GL_FALSE;
	c->color_mask[1] = g != GL_FALSE;
	c->color_mask[2] = b != GL_FALSE;
	c->color_mask[3] = a != GL_FALSE;
	changed(c);
}

void glCullFace(GLenum mode) {
	CTX_OR_RETURN();
	if (mode != GL_FRONT && mode != GL_BACK && mode != GL_FRONT_AND_BACK) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	c->cull_mode = mode;
	changed(c);
}

void glFrontFace(GLenum mode) {
	CTX_OR_RETURN();
	if (mode != GL_CW && mode != GL_CCW) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	c->front_face = mode;
	changed(c);
}

void glShadeModel(GLenum mode) {
	CTX_OR_RETURN();
	if (mode != GL_FLAT && mode != GL_SMOOTH) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	c->shade_model = mode;
	changed(c);
}

static bool is_blend_factor(GLenum f, bool src) {
	if (f == GL_ZERO || f == GL_ONE)
		return true;
	if (f >= GL_SRC_COLOR && f <= GL_ONE_MINUS_DST_COLOR)
		return true;
	return src && f == GL_SRC_ALPHA_SATURATE;
}

void glBlendFunc(GLenum sfactor, GLenum dfactor) {
	CTX_OR_RETURN();
	if (!is_blend_factor(sfactor, true) || !is_blend_factor(dfactor, false)) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	c->blend_src = sfactor;
	c->blend_dst = dfactor;
	changed(c);
}

void glAlphaFunc(GLenum func, GLclampf ref) {
	CTX_OR_RETURN();
	if (!is_compare(func)) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	c->alpha_func = func;
	c->alpha_ref = clampf01(ref);
	changed(c);
}

void glPolygonOffset(GLfloat factor, GLfloat units) {
	CTX_OR_RETURN();
	c->offset_factor = factor;
	c->offset_units = units;
	changed(c);
}

void glPointSize(GLfloat size) {
	CTX_OR_RETURN();
	if (size <= 0.0f) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	c->point_size = size;
}

void glLineWidth(GLfloat width) {
	CTX_OR_RETURN();
	if (width <= 0.0f) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	c->line_width = width;
}

/* ---- current attributes ---- */

void glColor4f(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {
	CTX_OR_RETURN();
	set4(c->cur_color, r, g, b, a);
}

void glColor4ub(GLubyte r, GLubyte g, GLubyte b, GLubyte a) {
	glColor4f(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}

void glNormal3f(GLfloat x, GLfloat y, GLfloat z) {
	CTX_OR_RETURN();
	c->cur_normal[0] = x;
	c->cur_normal[1] = y;
	c->cur_normal[2] = z;
}

void glMultiTexCoord4f(GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q) {
	CTX_OR_RETURN();
	if (target != GL_TEXTURE0) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	set4(c->cur_tex, s, t, r, q);
}

/* ---- lighting, materials, fog ---- */

static GLLight* light_of(XEGLContext* c, GLenum light) {
	if (light < GL_LIGHT0 || light >= GL_LIGHT0 + GL_MAX_LIGHTS_N) {
		gl_error(c, GL_INVALID_ENUM);
		return NULL;
	}
	return &c->lights[light - GL_LIGHT0];
}

void glLightfv(GLenum light, GLenum pname, const GLfloat* p) {
	CTX_OR_RETURN();
	GLLight* l = light_of(c, light);
	if (!l)
		return;
	const GLMat* mv = &c->modelview[c->mv_top];
	switch (pname) {
	case GL_AMBIENT:
		gl_copy(l->ambient, p, sizeof(float) * 4);
		break;
	case GL_DIFFUSE:
		gl_copy(l->diffuse, p, sizeof(float) * 4);
		break;
	case GL_SPECULAR:
		gl_copy(l->specular, p, sizeof(float) * 4);
		break;
	case GL_POSITION:
		/* kept in eye coordinates: the modelview of the moment applies */
		gl_mat_xform(mv, p, l->position);
		break;
	case GL_SPOT_DIRECTION: {
		const float* m = mv->m;
		l->spot_dir[0] = m[0] * p[0] + m[4] * p[1] + m[8] * p[2];
		l->spot_dir[1] = m[1] * p[0] + m[5] * p[1] + m[9] * p[2];
		l->spot_dir[2] = m[2] * p[0] + m[6] * p[1] + m[10] * p[2];
		break;
	}
	case GL_SPOT_EXPONENT:
		if (p[0] < 0.0f || p[0] > 128.0f) {
			gl_error(c, GL_INVALID_VALUE);
			return;
		}
		l->spot_exponent = p[0];
		break;
	case GL_SPOT_CUTOFF:
		if ((p[0] < 0.0f || p[0] > 90.0f) && p[0] != 180.0f) {
			gl_error(c, GL_INVALID_VALUE);
			return;
		}
		l->spot_cutoff = p[0];
		break;
	case GL_CONSTANT_ATTENUATION:
	case GL_LINEAR_ATTENUATION:
	case GL_QUADRATIC_ATTENUATION:
		if (p[0] < 0.0f) {
			gl_error(c, GL_INVALID_VALUE);
			return;
		}
		l->attenuation[pname - GL_CONSTANT_ATTENUATION] = p[0];
		break;
	default:
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	changed(c);
}

void glLightf(GLenum light, GLenum pname, GLfloat param) {
	if (pname == GL_AMBIENT || pname == GL_DIFFUSE || pname == GL_SPECULAR ||
		pname == GL_POSITION || pname == GL_SPOT_DIRECTION) {
		gl_error(gl_current(), GL_INVALID_ENUM);
		return;
	}
	glLightfv(light, pname, &param);
}

void glLightModelfv(GLenum pname, const GLfloat* p) {
	CTX_OR_RETURN();
	switch (pname) {
	case GL_LIGHT_MODEL_AMBIENT:
		gl_copy(c->model_ambient, p, sizeof(float) * 4);
		break;
	case GL_LIGHT_MODEL_TWO_SIDE:
		c->two_side = p[0] != 0.0f;
		break;
	default:
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	changed(c);
}

void glLightModelf(GLenum pname, GLfloat param) {
	if (pname != GL_LIGHT_MODEL_TWO_SIDE) {
		gl_error(gl_current(), GL_INVALID_ENUM);
		return;
	}
	glLightModelfv(pname, &param);
}

void glMaterialfv(GLenum face, GLenum pname, const GLfloat* p) {
	CTX_OR_RETURN();
	if (face != GL_FRONT_AND_BACK && face != GL_FRONT && face != GL_BACK) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	for (int f = 0; f < 2; f++) {
		if ((f == 0 && face == GL_BACK) || (f == 1 && face == GL_FRONT))
			continue;
		GLMaterial* m = &c->material[f];
		switch (pname) {
		case GL_AMBIENT:
			gl_copy(m->ambient, p, sizeof(float) * 4);
			break;
		case GL_DIFFUSE:
			gl_copy(m->diffuse, p, sizeof(float) * 4);
			break;
		case GL_AMBIENT_AND_DIFFUSE:
			gl_copy(m->ambient, p, sizeof(float) * 4);
			gl_copy(m->diffuse, p, sizeof(float) * 4);
			break;
		case GL_SPECULAR:
			gl_copy(m->specular, p, sizeof(float) * 4);
			break;
		case GL_EMISSION:
			gl_copy(m->emission, p, sizeof(float) * 4);
			break;
		case GL_SHININESS:
			if (p[0] < 0.0f || p[0] > 128.0f) {
				gl_error(c, GL_INVALID_VALUE);
				return;
			}
			m->shininess = p[0];
			break;
		default:
			gl_error(c, GL_INVALID_ENUM);
			return;
		}
	}
	changed(c);
}

void glMaterialf(GLenum face, GLenum pname, GLfloat param) {
	if (pname != GL_SHININESS) {
		gl_error(gl_current(), GL_INVALID_ENUM);
		return;
	}
	glMaterialfv(face, pname, &param);
}

void glFogfv(GLenum pname, const GLfloat* p) {
	CTX_OR_RETURN();
	switch (pname) {
	case GL_FOG_MODE: {
		GLenum m = (GLenum)p[0];
		if (m != GL_LINEAR && m != GL_EXP && m != GL_EXP2) {
			gl_error(c, GL_INVALID_ENUM);
			return;
		}
		c->fog_mode = m;
		break;
	}
	case GL_FOG_DENSITY:
		if (p[0] < 0.0f) {
			gl_error(c, GL_INVALID_VALUE);
			return;
		}
		c->fog_density = p[0];
		break;
	case GL_FOG_START:
		c->fog_start = p[0];
		break;
	case GL_FOG_END:
		c->fog_end = p[0];
		break;
	case GL_FOG_COLOR:
		set4(c->fog_color, clampf01(p[0]), clampf01(p[1]), clampf01(p[2]), clampf01(p[3]));
		break;
	default:
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	changed(c);
}

void glFogf(GLenum pname, GLfloat param) {
	if (pname == GL_FOG_COLOR) {
		gl_error(gl_current(), GL_INVALID_ENUM);
		return;
	}
	glFogfv(pname, &param);
}

/* ---- vertex arrays ---- */

static GLArray* array_of(XEGLContext* c, GLenum array) {
	switch (array) {
	case GL_VERTEX_ARRAY:
		return &c->vertex_array;
	case GL_NORMAL_ARRAY:
		return &c->normal_array;
	case GL_COLOR_ARRAY:
		return &c->color_array;
	case GL_TEXTURE_COORD_ARRAY:
		return &c->texcoord_array;
	default:
		return NULL;
	}
}

void glEnableClientState(GLenum array) {
	CTX_OR_RETURN();
	GLArray* a = array_of(c, array);
	if (!a) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	a->enabled = true;
}

void glDisableClientState(GLenum array) {
	CTX_OR_RETURN();
	GLArray* a = array_of(c, array);
	if (!a) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	a->enabled = false;
}

static void set_array(XEGLContext* c, GLArray* a, GLint size, GLenum type, GLsizei stride,
					  const void* p) {
	if (stride < 0) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	a->size = size;
	a->type = type;
	a->stride = stride;
	a->pointer = p;
	a->buffer = c->array_buffer;
}

void glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* p) {
	CTX_OR_RETURN();
	if (size < 2 || size > 4) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	if (type != GL_FLOAT && type != GL_FIXED && type != GL_SHORT && type != GL_BYTE) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	set_array(c, &c->vertex_array, size, type, stride, p);
}

void glNormalPointer(GLenum type, GLsizei stride, const GLvoid* p) {
	CTX_OR_RETURN();
	if (type != GL_FLOAT && type != GL_FIXED && type != GL_SHORT && type != GL_BYTE) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	set_array(c, &c->normal_array, 3, type, stride, p);
}

void glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* p) {
	CTX_OR_RETURN();
	if (size != 4 && size != 3) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	if (type != GL_FLOAT && type != GL_FIXED && type != GL_UNSIGNED_BYTE) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	set_array(c, &c->color_array, size, type, stride, p);
}

void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* p) {
	CTX_OR_RETURN();
	if (size < 2 || size > 4) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	if (type != GL_FLOAT && type != GL_FIXED && type != GL_SHORT && type != GL_BYTE) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	set_array(c, &c->texcoord_array, size, type, stride, p);
}

void glClientActiveTexture(GLenum texture) {
	if (texture != GL_TEXTURE0)
		gl_error(gl_current(), GL_INVALID_ENUM);
}

void glActiveTexture(GLenum texture) {
	if (texture != GL_TEXTURE0)
		gl_error(gl_current(), GL_INVALID_ENUM);
}

static int type_size(GLenum type) {
	switch (type) {
	case GL_BYTE:
	case GL_UNSIGNED_BYTE:
		return 1;
	case GL_SHORT:
	case GL_UNSIGNED_SHORT:
		return 2;
	default:
		return 4;
	}
}

const uint8_t* gl_array_base(XEGLContext* c, const GLArray* a) {
	if (a->buffer) {
		if ((int)a->buffer > c->buffer_count || !c->buffers[a->buffer - 1].data)
			return NULL;
		return c->buffers[a->buffer - 1].data + (uintptr_t)a->pointer;
	}
	return (const uint8_t*)a->pointer;
}

const uint8_t* gl_index_base(XEGLContext* c, const void* indices) {
	if (c->element_buffer) {
		if ((int)c->element_buffer > c->buffer_count || !c->buffers[c->element_buffer - 1].data)
			return NULL;
		return c->buffers[c->element_buffer - 1].data + (uintptr_t)indices;
	}
	return (const uint8_t*)indices;
}

/* component i of one element; 'normalized' maps integers to -1..1 / 0..1 */
static float component(const uint8_t* p, GLenum type, int i, bool normalized) {
	switch (type) {
	case GL_FLOAT:
		return ((const float*)p)[i];
	case GL_FIXED:
		return (float)((const int32_t*)p)[i] / 65536.0f;
	case GL_SHORT: {
		float v = (float)((const int16_t*)p)[i];
		return normalized ? v / 32767.0f : v;
	}
	case GL_BYTE: {
		float v = (float)((const int8_t*)p)[i];
		return normalized ? v / 127.0f : v;
	}
	case GL_UNSIGNED_BYTE: {
		float v = (float)p[i];
		return normalized ? v / 255.0f : v;
	}
	default:
		return 0.0f;
	}
}

static const uint8_t* element(XEGLContext* c, const GLArray* a, GLint index) {
	const uint8_t* base = gl_array_base(c, a);
	if (!base)
		return NULL;
	int stride = a->stride ? a->stride : a->size * type_size(a->type);
	return base + (size_t)index * (size_t)stride;
}

void gl_fetch(XEGLContext* c, GLint index, GLVertexIn* v) {
	const uint8_t* p;
	v->pos[0] = v->pos[1] = v->pos[2] = 0.0f;
	v->pos[3] = 1.0f;
	if (c->vertex_array.enabled && (p = element(c, &c->vertex_array, index)) != NULL)
		for (int i = 0; i < c->vertex_array.size; i++)
			v->pos[i] = component(p, c->vertex_array.type, i, false);

	if (c->normal_array.enabled && (p = element(c, &c->normal_array, index)) != NULL)
		for (int i = 0; i < 3; i++)
			v->normal[i] = component(p, c->normal_array.type, i, true);
	else
		gl_copy(v->normal, c->cur_normal, sizeof(float) * 3);

	if (c->color_array.enabled && (p = element(c, &c->color_array, index)) != NULL) {
		v->color[3] = 1.0f;
		for (int i = 0; i < c->color_array.size; i++)
			v->color[i] = component(p, c->color_array.type, i, true);
	} else {
		gl_copy(v->color, c->cur_color, sizeof(float) * 4);
	}

	if (c->texcoord_array.enabled && (p = element(c, &c->texcoord_array, index)) != NULL) {
		v->tex[2] = 0.0f;
		v->tex[3] = 1.0f;
		for (int i = 0; i < c->texcoord_array.size; i++)
			v->tex[i] = component(p, c->texcoord_array.type, i, false);
	} else {
		gl_copy(v->tex, c->cur_tex, sizeof(float) * 4);
	}
}

static bool is_mode(GLenum mode) {
	return mode <= GL_TRIANGLE_FAN;
}

void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
	CTX_OR_RETURN();
	if (!is_mode(mode)) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	if (first < 0 || count < 0) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	if (!count || !c->vertex_array.enabled || !c->backend)
		return;
	c->backend->draw(c, mode, first, count, 0, NULL);
}

void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices) {
	CTX_OR_RETURN();
	if (!is_mode(mode) ||
		(type != GL_UNSIGNED_BYTE && type != GL_UNSIGNED_SHORT && type != GL_UNSIGNED_INT)) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	if (count < 0) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	if (!count || !c->vertex_array.enabled || !c->backend)
		return;
	const uint8_t* base = gl_index_base(c, indices);
	if (!base) {
		gl_error(c, GL_INVALID_OPERATION);
		return;
	}
	c->backend->draw(c, mode, 0, count, type, base);
}

/* ---- buffer objects (names are 1 + their slot) ---- */

static int grow(void** table, int* count, size_t elem) {
	int n = *count ? *count * 2 : 16;
	void* t = realloc(*table, (unsigned int)(n * elem));
	if (!t)
		return -1;
	memset((uint8_t*)t + (size_t)*count * elem, 0, (size_t)(n - *count) * elem);
	*table = t;
	int first = *count;
	*count = n;
	return first;
}

void glGenBuffers(GLsizei n, GLuint* out) {
	CTX_OR_RETURN();
	for (GLsizei k = 0; k < n; k++) {
		int slot = -1;
		for (int i = 0; i < c->buffer_count && slot < 0; i++)
			if (!c->buffers[i].used)
				slot = i;
		if (slot < 0 && (slot = grow((void**)&c->buffers, &c->buffer_count, sizeof(GLBuffer))) < 0) {
			gl_error(c, GL_OUT_OF_MEMORY);
			return;
		}
		c->buffers[slot].used = true;
		out[k] = (GLuint)slot + 1;
	}
}

void glDeleteBuffers(GLsizei n, const GLuint* names) {
	CTX_OR_RETURN();
	for (GLsizei k = 0; k < n; k++) {
		GLuint b = names[k];
		if (!b || (int)b > c->buffer_count)
			continue;
		free(c->buffers[b - 1].data);
		memset(&c->buffers[b - 1], 0, sizeof(GLBuffer));
		if (c->array_buffer == b)
			c->array_buffer = 0;
		if (c->element_buffer == b)
			c->element_buffer = 0;
	}
}

void glBindBuffer(GLenum target, GLuint buffer) {
	CTX_OR_RETURN();
	if (buffer && ((int)buffer > c->buffer_count || !c->buffers[buffer - 1].used)) {
		gl_error(c, GL_INVALID_OPERATION);
		return;
	}
	if (target == GL_ARRAY_BUFFER)
		c->array_buffer = buffer;
	else if (target == GL_ELEMENT_ARRAY_BUFFER)
		c->element_buffer = buffer;
	else
		gl_error(c, GL_INVALID_ENUM);
}

static GLBuffer* bound_buffer(XEGLContext* c, GLenum target) {
	GLuint b = target == GL_ARRAY_BUFFER			? c->array_buffer
			   : target == GL_ELEMENT_ARRAY_BUFFER ? c->element_buffer
												   : 0xFFFFFFFFu;
	if (b == 0xFFFFFFFFu) {
		gl_error(c, GL_INVALID_ENUM);
		return NULL;
	}
	if (!b) {
		gl_error(c, GL_INVALID_OPERATION);
		return NULL;
	}
	return &c->buffers[b - 1];
}

void glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage) {
	CTX_OR_RETURN();
	(void)usage;
	if (size < 0) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	GLBuffer* b = bound_buffer(c, target);
	if (!b)
		return;
	uint8_t* mem = size ? (uint8_t*)malloc((unsigned int)size) : NULL;
	if (size && !mem) {
		gl_error(c, GL_OUT_OF_MEMORY);
		return;
	}
	if (mem && data)
		gl_copy(mem, data, (size_t)size);
	free(b->data);
	b->data = mem;
	b->size = (size_t)size;
	changed(c);
}

void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data) {
	CTX_OR_RETURN();
	GLBuffer* b = bound_buffer(c, target);
	if (!b)
		return;
	if (offset < 0 || size < 0 || (size_t)(offset + size) > b->size) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	gl_copy(b->data + offset, data, (size_t)size);
	changed(c);
}

/* ---- textures (names are 1 + their slot; 0 is the default texture) ---- */

/* every upload gets a new number, so a copy made elsewhere (a GPU's) knows
 * it is stale even when a deleted texture's slot was reused */
static uint32_t texture_serial;

GLTexture* gl_bound_texture(XEGLContext* c) {
	if (!c->bound_texture || (int)c->bound_texture > c->texture_count)
		return NULL;
	GLTexture* t = &c->textures[c->bound_texture - 1];
	return t->used && t->pixels ? t : NULL;
}

void glGenTextures(GLsizei n, GLuint* out) {
	CTX_OR_RETURN();
	sync(c);
	for (GLsizei k = 0; k < n; k++) {
		int slot = -1;
		for (int i = 0; i < c->texture_count && slot < 0; i++)
			if (!c->textures[i].used)
				slot = i;
		if (slot < 0 &&
			(slot = grow((void**)&c->textures, &c->texture_count, sizeof(GLTexture))) < 0) {
			gl_error(c, GL_OUT_OF_MEMORY);
			return;
		}
		GLTexture* t = &c->textures[slot];
		t->used = true;
		t->min_filter = GL_NEAREST_MIPMAP_LINEAR;
		t->mag_filter = GL_LINEAR;
		t->wrap_s = t->wrap_t = GL_REPEAT;
		out[k] = (GLuint)slot + 1;
	}
}

void glDeleteTextures(GLsizei n, const GLuint* names) {
	CTX_OR_RETURN();
	sync(c);
	for (GLsizei k = 0; k < n; k++) {
		GLuint t = names[k];
		if (!t || (int)t > c->texture_count)
			continue;
		if (c->backend && c->backend->texture_gone)
			c->backend->texture_gone(c, t);
		if (!c->textures[t - 1].external)
			free(c->textures[t - 1].pixels);
		memset(&c->textures[t - 1], 0, sizeof(GLTexture));
		if (c->bound_texture == t)
			c->bound_texture = 0;
	}
	changed(c);
}

void glBindTexture(GLenum target, GLuint texture) {
	CTX_OR_RETURN();
	if (target != GL_TEXTURE_2D) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	if (texture && ((int)texture > c->texture_count || !c->textures[texture - 1].used)) {
		gl_error(c, GL_INVALID_OPERATION);
		return;
	}
	c->bound_texture = texture;
	changed(c);
}

static int format_bytes(GLenum format) {
	switch (format) {
	case GL_RGBA:
		return 4;
	case GL_RGB:
		return 3;
	case GL_LUMINANCE_ALPHA:
		return 2;
	case GL_LUMINANCE:
	case GL_ALPHA:
		return 1;
	default:
		return 0;
	}
}

/* one texel of client data as A8R8G8B8 */
static uint32_t texel(const uint8_t* p, GLenum format) {
	uint32_t r, g, b, a = 255;
	switch (format) {
	case GL_RGBA:
		r = p[0], g = p[1], b = p[2], a = p[3];
		break;
	case GL_RGB:
		r = p[0], g = p[1], b = p[2];
		break;
	case GL_LUMINANCE_ALPHA:
		r = g = b = p[0], a = p[1];
		break;
	case GL_LUMINANCE:
		r = g = b = p[0];
		break;
	default: /* GL_ALPHA */
		r = g = b = 255, a = p[0];
		break;
	}
	return (a << 24) | (r << 16) | (g << 8) | b;
}

static void store_texels(uint32_t* dst, int dpitch, int x, int y, int w, int h, GLenum format,
						 const uint8_t* src) {
	int bpp = format_bytes(format);
	/* client rows are 4 byte aligned (GL_UNPACK_ALIGNMENT's default) */
	int spitch = (w * bpp + 3) & ~3;
	for (int j = 0; j < h; j++)
		for (int i = 0; i < w; i++)
			dst[(size_t)(y + j) * dpitch + x + i] = texel(src + (size_t)j * spitch + i * bpp, format);
}

void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
				  GLint border, GLenum format, GLenum type, const GLvoid* pixels) {
	CTX_OR_RETURN();
	if (target != GL_TEXTURE_2D || type != GL_UNSIGNED_BYTE || !format_bytes(format) ||
		(GLenum)internalformat != format) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	if (level < 0 || border != 0 || width < 0 || height < 0 || width > GL_MAX_TEX_SIZE ||
		height > GL_MAX_TEX_SIZE) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	/* level 0 only: smaller levels are accepted and not kept */
	if (level > 0)
		return;
	if (!c->bound_texture) {
		gl_error(c, GL_INVALID_OPERATION);
		return;
	}
	sync(c);
	GLTexture* t = &c->textures[c->bound_texture - 1];
	uint32_t* mem = NULL;
	if (width && height) {
		mem = (uint32_t*)malloc((unsigned int)((size_t)width * height * 4));
		if (!mem) {
			gl_error(c, GL_OUT_OF_MEMORY);
			return;
		}
		if (pixels)
			store_texels(mem, width, 0, 0, width, height, format, (const uint8_t*)pixels);
		else
			memset(mem, 0, (size_t)width * height * 4);
	}
	if (c->backend && c->backend->texture_gone)
		c->backend->texture_gone(c, c->bound_texture);
	if (!t->external)
		free(t->pixels);
	t->pixels = mem;
	t->width = width;
	t->height = height;
	t->pitch = width;
	t->external = false;
	t->version = ++texture_serial;
	changed(c);
}

/* the bound texture reads the application's pixels where they are */
bool XEGLTexImageExternal(const uint32_t* pixels, int width, int height, int pitch) {
	CTX_OR_RETURN(false);
	if (!c->bound_texture || !pixels || width <= 0 || height <= 0 || pitch < width ||
		width > GL_MAX_EXTERNAL_SIZE || height > GL_MAX_EXTERNAL_SIZE) {
		gl_error(c, GL_INVALID_VALUE);
		return false;
	}
	sync(c);
	GLTexture* t = &c->textures[c->bound_texture - 1];
	if (c->backend && c->backend->texture_gone)
		c->backend->texture_gone(c, c->bound_texture);
	if (!t->external)
		free(t->pixels);
	t->pixels = (uint32_t*)pixels;
	t->width = width;
	t->height = height;
	t->pitch = pitch;
	t->external = true;
	t->version = ++texture_serial;
	changed(c);
	return true;
}

void XEGLTextureChanged(GLuint texture) {
	CTX_OR_RETURN();
	if (!texture || (int)texture > c->texture_count || !c->textures[texture - 1].used)
		return;
	sync(c);
	c->textures[texture - 1].version = ++texture_serial;
	changed(c);
}

void glTexSubImage2D(GLenum target, GLint level, GLint x, GLint y, GLsizei width, GLsizei height,
					 GLenum format, GLenum type, const GLvoid* pixels) {
	CTX_OR_RETURN();
	if (target != GL_TEXTURE_2D || type != GL_UNSIGNED_BYTE || !format_bytes(format)) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	if (level > 0)
		return;
	GLTexture* t = gl_bound_texture(c);
	if (!t) {
		gl_error(c, GL_INVALID_OPERATION);
		return;
	}
	if (x < 0 || y < 0 || width < 0 || height < 0 || x + width > t->width ||
		y + height > t->height) {
		gl_error(c, GL_INVALID_VALUE);
		return;
	}
	sync(c);
	store_texels(t->pixels, t->pitch, x, y, width, height, format, (const uint8_t*)pixels);
	t->version = ++texture_serial;
	changed(c);
}

void glTexParameteri(GLenum target, GLenum pname, GLint param) {
	CTX_OR_RETURN();
	if (target != GL_TEXTURE_2D) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	if (!c->bound_texture)
		return;
	sync(c);
	GLTexture* t = &c->textures[c->bound_texture - 1];
	GLenum p = (GLenum)param;
	switch (pname) {
	case GL_TEXTURE_MIN_FILTER:
		t->min_filter = p;
		break;
	case GL_TEXTURE_MAG_FILTER:
		t->mag_filter = p;
		break;
	case GL_TEXTURE_WRAP_S:
		t->wrap_s = p;
		break;
	case GL_TEXTURE_WRAP_T:
		t->wrap_t = p;
		break;
	case GL_GENERATE_MIPMAP:
		break;
	default:
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	changed(c);
}

void glTexParameterf(GLenum target, GLenum pname, GLfloat param) {
	glTexParameteri(target, pname, (GLint)param);
}

void glTexEnvfv(GLenum target, GLenum pname, const GLfloat* p) {
	CTX_OR_RETURN();
	if (target != GL_TEXTURE_ENV) {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	if (pname == GL_TEXTURE_ENV_MODE) {
		GLenum m = (GLenum)p[0];
		if (m != GL_MODULATE && m != GL_REPLACE && m != GL_DECAL && m != GL_ADD) {
			gl_error(c, GL_INVALID_ENUM);
			return;
		}
		c->tex_env_mode = m;
	} else if (pname == GL_TEXTURE_ENV_COLOR) {
		set4(c->tex_env_color, clampf01(p[0]), clampf01(p[1]), clampf01(p[2]), clampf01(p[3]));
	} else {
		gl_error(c, GL_INVALID_ENUM);
		return;
	}
	changed(c);
}

void glTexEnvf(GLenum target, GLenum pname, GLfloat param) {
	glTexEnvfv(target, pname, &param);
}

void glTexEnvi(GLenum target, GLenum pname, GLint param) {
	GLfloat f = (GLfloat)param;
	glTexEnvfv(target, pname, &f);
}
