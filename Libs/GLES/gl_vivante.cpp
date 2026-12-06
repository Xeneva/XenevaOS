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
 * OpenGL ES on the Vivante GC7000UL 3D core (/dev/vivante,
 * VIVANTE_IOC_3D_SUBMIT).
 *
 * The split of the work: the CPU does what it does fast and the GPU
 * would need a shader compiler for -- per vertex transform, lighting and
 * fog (gl_cpu_triangles, the CPU renderer's own vertex stage) -- and the
 * 3D core does what costs the CPU: clipping, rasterizing, texturing, fog
 * per pixel, the depth test and blending. The kernel's fixed shaders do
 * the per-pixel part.
 *
 * The pixel engine wants rows that start on 64 bytes. When the context's
 * buffer has them the 3D core draws straight into it (a compositor's
 * screen); otherwise into an own buffer that glFinish copies over with the
 * 2D core. Depth (D24S8, tiled) is always an own buffer. Clears use the 2D
 * core's fill. Textures are copied once per upload into aligned buffers;
 * external ones (XEGLTexImageExternal) are read in place when their rows
 * suit the texture unit. Every buffer the GPU touches is mapped
 * (VIVANTE_IOC_MAP) and named by its handle; the driver may give a mapping
 * away under memory pressure, so a refused submit maps everything again
 * and draws the rest once more before it counts as a failure.
 *
 * Draws queue until a clear, glFinish, a full vertex buffer or 16 draws.
 * A submit that fails three times in a row hands the context to the CPU
 * renderer, which carries on from the same state.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <_xeneva.h>
#include <sys/_kefile.h>
#include <sys/mman.h>
#include <sys/iocodes.h>
#include <Drivers/vivante_ioctl.h>
#include <chgpu.h>
#include "gles_internal.h"

#define VB_VERTICES 32760	/* a mapping is at most 32767 rows */
#define TEX_CACHE	32
#define FAIL_LIMIT	3

typedef struct {
	GLuint name;		/* 0: slot free */
	uint32_t version;
	const uint32_t* src;	/* the texture's pixels when this was made */
	uint32_t* px;		/* own copy, NULL: the texture's pixels mapped in place */
	size_t bytes;
	int w, h, pitch;
	uint32_t handle;
	uint64_t used;
} VivTex;

typedef struct {
	uint32_t* color;	/* target: own (aw x ah) or, direct, the context's */
	uint32_t* depth;	/* own, aw x ah */
	size_t bytes;
	int aw, ah;
	int cpitch;			/* the target's pixels per row */
	bool direct;		/* drawing straight into the context's buffer */
	uint32_t color_h, depth_h;
	float* vb;
	uint32_t vb_h;
	int vcount;
	vivante_3d_draw_t q[VIVANTE_3D_DRAWS_MAX];
	int nq;
	VivTex tex[TEX_CACHE];
	uint64_t clock;
	int fails;
	bool warned_prim;
	bool warned_remap;
} VivPriv;

static int viv_fd = -1;

static uint32_t map_surface(const void* px, int w, int h, int pitch) {
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.ulong_1 = (uint64_t)px;
	io.uint_1 = (uint32_t)w;
	io.uint_2 = (uint32_t)h;
	io.ushort_1 = (uint16_t)pitch;
	if (_KeFileIoControl(viv_fd, VIVANTE_IOC_MAP, &io) != 0)
		return 0;
	return (uint32_t)io.ulong_2;
}

static void unmap_surface(uint32_t h) {
	if (!h)
		return;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.ulong_1 = h;
	_KeFileIoControl(viv_fd, VIVANTE_IOC_UNMAP, &io);
}

static void* pages(size_t bytes) {
	return _KeMemMap(NULL, bytes, 0, 0, MEMMAP_NO_FILEDESC, 0);
}

/* rows the pixel engine and the texture unit take as they are: 64 byte
 * aligned start and pitch */
static bool gpu_rows(const void* px, int pitch) {
	return !((uintptr_t)px & 63) && !(((uint32_t)pitch * 4) & 63);
}

/* the 2D core's operations run now even when the application is batching
 * them: the 3D core reads what they wrote right after */
static const ChGpuOps* gpu2d() {
	if (ChGpuBatching())
		ChGpuBatchFlush();
	return ChGpuOpen(NULL);
}

static void gpu2d_done() {
	if (ChGpuBatching())
		ChGpuBatchFlush();
}

static void free_targets(VivPriv* p) {
	unmap_surface(p->color_h);
	unmap_surface(p->depth_h);
	if (p->color && !p->direct)
		_KeMemUnmap(p->color, p->bytes);
	if (p->depth)
		_KeMemUnmap(p->depth, p->bytes);
	p->color = p->depth = NULL;
	p->color_h = p->depth_h = 0;
	p->direct = false;
}

/* the target (the context's buffer when its rows suit the pixel engine, an
 * own one otherwise) and the depth buffer for the context's size */
static bool make_targets(XEGLContext* c, VivPriv* p) {
	free_targets(p);
	p->aw = (c->width + 15) & ~15;
	p->ah = (c->height + 3) & ~3;
	p->bytes = ((size_t)p->aw * p->ah * 4 + 4095) & ~(size_t)4095;
	p->direct = gpu_rows(c->color, c->pitch);
	if (!p->direct && (c->flags & XEGL_DIRECT))
		return false;
	if (p->direct) {
		p->color = c->color;
		p->cpitch = c->pitch;
	} else {
		p->color = (uint32_t*)pages(p->bytes);
		p->cpitch = p->aw;
	}
	p->depth = (c->flags & XEGL_DEPTH) ? (uint32_t*)pages(p->bytes) : NULL;
	if (!p->color || ((c->flags & XEGL_DEPTH) && !p->depth))
		return false;
	if (p->direct)
		p->color_h = map_surface(p->color, c->width, c->height, c->pitch);
	else
		p->color_h = map_surface(p->color, p->aw, p->ah, p->aw);
	p->depth_h = p->depth ? map_surface(p->depth, p->aw, p->ah, p->aw) : 0;
	return p->color_h && (!p->depth || p->depth_h);
}

/* ---- submitting ---- */

static void to_cpu(XEGLContext* c);

/* every mapping made again: the driver gives the least recently used ones
 * of all processes away when it runs out, and a draw naming one fails */
static bool remap(XEGLContext* c, VivPriv* p) {
	uint32_t from[3 + TEX_CACHE], to[3 + TEX_CACHE];
	int n = 0;
	from[n] = p->color_h;
	unmap_surface(p->color_h);
	p->color_h = p->direct ? map_surface(p->color, c->width, c->height, c->pitch)
						   : map_surface(p->color, p->aw, p->ah, p->aw);
	to[n++] = p->color_h;
	if (p->depth) {
		from[n] = p->depth_h;
		unmap_surface(p->depth_h);
		p->depth_h = map_surface(p->depth, p->aw, p->ah, p->aw);
		to[n++] = p->depth_h;
	}
	from[n] = p->vb_h;
	unmap_surface(p->vb_h);
	p->vb_h = map_surface(p->vb, VIVANTE_3D_VERTEX_WORDS, VB_VERTICES, VIVANTE_3D_VERTEX_WORDS);
	to[n++] = p->vb_h;
	bool ok = p->color_h && (!p->depth || p->depth_h) && p->vb_h;
	for (int i = 0; i < TEX_CACHE; i++) {
		VivTex* t = &p->tex[i];
		if (!t->name)
			continue;
		from[n] = t->handle;
		unmap_surface(t->handle);
		t->handle = map_surface(t->px ? t->px : t->src, t->w, t->h, t->pitch);
		to[n++] = t->handle;
		ok = ok && t->handle;
	}
	for (int k = 0; k < p->nq; k++) {
		vivante_3d_draw_t* d = &p->q[k];
		for (int i = 0; i < n; i++) {
			if (d->target == from[i])
				d->target = to[i];
			if (d->depth == from[i])
				d->depth = to[i];
			if (d->vertices == from[i])
				d->vertices = to[i];
			if (d->texture == from[i])
				d->texture = to[i];
		}
	}
	return ok;
}

static void submit(XEGLContext* c, VivPriv* p) {
	if (!p->nq)
		return;
	int start = 0;
	bool retried = false;
	while (1) {
		XEFileIOControl io;
		memset(&io, 0, sizeof(io));
		io.syscall_magic = AURORA_SYSCALL_MAGIC;
		io.ulong_1 = (uint64_t)(p->q + start);
		io.uint_1 = (uint32_t)(p->nq - start);
		int r = _KeFileIoControl(viv_fd, VIVANTE_IOC_3D_SUBMIT, &io);
		int done = (int)io.uint_2;
		if (done > p->nq - start)
			done = p->nq - start;
		start += done < 0 ? 0 : done;
		if (r == 0 && start == p->nq) {
			p->fails = 0;
			break;
		}
		/* the rest once more after making the mappings again (the drawn
		 * ones stay drawn: blending twice would show) */
		if (!retried) {
			retried = true;
			if (remap(c, p)) {
				if (!p->warned_remap)
					_KePrint("[gles]: vivante: mappings made again after a refused submit \r\n");
				p->warned_remap = true;
				continue;
			}
		}
		_KePrint("[gles]: vivante: a submit drew %d of %d draws \r\n", start, p->nq);
		p->fails++;
		break;
	}
	p->nq = 0;
	if (p->fails >= FAIL_LIMIT)
		to_cpu(c);
}

/* everything queued drawn, the vertex buffer free again */
static void drain(XEGLContext* c, VivPriv* p) {
	submit(c, p);
	p->vcount = 0;
}

/* the result into the application's buffer (an own target only) */
static void present(XEGLContext* c, VivPriv* p) {
	if (p->direct)
		return;
	const ChGpuOps* g = gpu2d();
	ChGpuSurface dst = {c->color, c->width, c->height, c->pitch};
	ChGpuSurface src = {p->color, p->aw, p->ah, p->aw};
	if (g && g->copy && g->copy(&dst, 0, 0, &src, 0, 0, c->width, c->height)) {
		gpu2d_done();
		return;
	}
	for (int y = 0; y < c->height; y++)
		memcpy(c->color + (size_t)y * c->pitch, p->color + (size_t)y * p->aw,
			   (size_t)c->width * 4);
}

/* ---- textures ---- */

static void tex_release(VivTex* t) {
	unmap_surface(t->handle);
	if (t->px)
		_KeMemUnmap(t->px, t->bytes);
	memset(t, 0, sizeof(*t));
}

/* texture 'name' as the GPU reads it: mapped in place when its rows suit
 * the texture unit, else an aligned copy made once per change. A slot in
 * use by a queued draw is only given away after the queue is drawn. */
static VivTex* texture(XEGLContext* c, VivPriv* p, GLuint name, const GLTexture* t) {
	VivTex* slot = NULL;
	for (int i = 0; i < TEX_CACHE; i++)
		if (p->tex[i].name == name) {
			slot = &p->tex[i];
			break;
		}
	bool in_place = t->external && gpu_rows(t->pixels, t->pitch);
	if (slot && slot->src == t->pixels && slot->w == t->width && slot->h == t->height &&
		(in_place ? (!slot->px && slot->pitch == t->pitch) : (slot->px && slot->version == t->version))) {
		slot->used = ++p->clock;
		return slot;
	}
	if (!slot) {
		for (int i = 0; i < TEX_CACHE && !slot; i++)
			if (!p->tex[i].name)
				slot = &p->tex[i];
		if (!slot) {
			slot = &p->tex[0];
			for (int i = 1; i < TEX_CACHE; i++)
				if (p->tex[i].used < slot->used)
					slot = &p->tex[i];
		}
	}
	if (slot->name)
		drain(c, p); /* queued draws may name the old mapping */
	if (c->backend != c->priv_backend)
		return NULL;
	tex_release(slot);
	if (in_place) {
		slot->handle = map_surface(t->pixels, t->width, t->height, t->pitch);
		slot->pitch = t->pitch;
	} else {
		int pitch = (t->width + 15) & ~15;
		slot->bytes = ((size_t)pitch * t->height * 4 + 4095) & ~(size_t)4095;
		slot->px = (uint32_t*)pages(slot->bytes);
		if (!slot->px)
			return NULL;
		const ChGpuOps* g = t->external ? gpu2d() : NULL;
		ChGpuSurface dst = {slot->px, t->width, t->height, pitch};
		ChGpuSurface src = {t->pixels, t->width, t->height, t->pitch};
		if (g && g->copy && g->copy(&dst, 0, 0, &src, 0, 0, t->width, t->height))
			gpu2d_done();
		else
			for (int y = 0; y < t->height; y++)
				memcpy(slot->px + (size_t)y * pitch, t->pixels + (size_t)y * t->pitch,
					   (size_t)t->width * 4);
		slot->handle = map_surface(slot->px, t->width, t->height, pitch);
		slot->pitch = pitch;
	}
	if (!slot->handle) {
		tex_release(slot);
		return NULL;
	}
	slot->name = name;
	slot->src = t->pixels;
	slot->version = t->version;
	slot->w = t->width;
	slot->h = t->height;
	slot->used = ++p->clock;
	return slot;
}

static void viv_texture_gone(XEGLContext* c, GLuint name) {
	VivPriv* p = (VivPriv*)c->priv;
	if (!p || c->backend != c->priv_backend)
		return;
	for (int i = 0; i < TEX_CACHE; i++)
		if (p->tex[i].name == name) {
			drain(c, p);
			tex_release(&p->tex[i]);
		}
}

/* ---- the backend ---- */

static uint8_t blend_factor(GLenum f) {
	switch (f) {
	case GL_ZERO:
		return 0;
	case GL_ONE:
		return 1;
	case GL_SRC_ALPHA_SATURATE:
		return 10;
	default:
		return (uint8_t)(f - GL_SRC_COLOR + 2); /* GL_SRC_COLOR .. GL_ONE_MINUS_DST_COLOR */
	}
}

static uint32_t argb(const float* c) {
	uint32_t v = 0;
	for (int i = 0; i < 4; i++) {
		float f = c[i] < 0.0f ? 0.0f : (c[i] > 1.0f ? 1.0f : c[i]);
		uint32_t b = (uint32_t)(f * 255.0f + 0.5f);
		v |= b << (i == 3 ? 24 : 16 - 8 * i);
	}
	return v;
}

static void viv_draw(XEGLContext* c, GLenum mode, GLint first, GLsizei count, GLenum itype,
					 const void* indices) {
	VivPriv* p = (VivPriv*)c->priv;
	if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP && mode != GL_TRIANGLE_FAN) {
		if (!p->warned_prim)
			_KePrint("[gles]: vivante: points and lines are not drawn on the GPU yet \r\n");
		p->warned_prim = true;
		return;
	}
	if (c->cull_face && c->cull_mode == GL_FRONT_AND_BACK)
		return;
	int need = gl_cpu_triangle_vertices(mode, count);
	if (!need)
		return;
	if (need > VB_VERTICES)
		return; /* one draw larger than the whole buffer */
	if (p->vcount + need > VB_VERTICES || p->nq == VIVANTE_3D_DRAWS_MAX)
		drain(c, p);
	if (c->backend != c->priv_backend)
		return; /* handed to the CPU meanwhile */

	const GLTexture* t = c->texture_2d ? gl_bound_texture(c) : NULL;
	VivTex* vt = t ? texture(c, p, c->bound_texture, t) : NULL;
	if (c->backend != c->priv_backend)
		return;

	int n = gl_cpu_triangles(c, mode, first, count, itype, indices,
							 p->vb + (size_t)p->vcount * VIVANTE_3D_VERTEX_WORDS, VB_VERTICES - p->vcount);
	if (n <= 0)
		return;

	/* viewport and scissor, GL's y up to the buffer's y down, inside it */
	int vx = c->vp_x, vy = c->height - (c->vp_y + c->vp_h), vw = c->vp_w, vh = c->vp_h;
	int x0 = vx, y0 = vy, x1 = vx + vw, y1 = vy + vh;
	if (c->scissor_test) {
		int sy = c->height - (c->sc_y + c->sc_h);
		x0 = x0 > c->sc_x ? x0 : c->sc_x;
		y0 = y0 > sy ? y0 : sy;
		x1 = x1 < c->sc_x + c->sc_w ? x1 : c->sc_x + c->sc_w;
		y1 = y1 < sy + c->sc_h ? y1 : sy + c->sc_h;
	}
	x0 = x0 < 0 ? 0 : x0;
	y0 = y0 < 0 ? 0 : y0;
	x1 = x1 > c->width ? c->width : x1;
	y1 = y1 > c->height ? c->height : y1;
	if (x1 <= x0 || y1 <= y0 || vx < 0 || vy < 0 || vw <= 0 || vh <= 0)
		return;

	vivante_3d_draw_t* d = &p->q[p->nq];
	memset(d, 0, sizeof(*d));
	d->target = p->color_h;
	d->depth = p->depth_h;
	d->vertices = p->vb_h;
	d->first = (uint32_t)p->vcount;
	d->count = (uint32_t)n;
	d->vp_x = (uint16_t)vx, d->vp_y = (uint16_t)vy, d->vp_w = (uint16_t)vw, d->vp_h = (uint16_t)vh;
	d->sc_x = (uint16_t)x0, d->sc_y = (uint16_t)y0;
	d->sc_w = (uint16_t)(x1 - x0), d->sc_h = (uint16_t)(y1 - y0);
	uint32_t f = 0;
	if (c->depth && c->depth_test)
		f |= VIVANTE_3D_DEPTH_TEST;
	if (c->depth && c->depth_test && c->depth_mask)
		f |= VIVANTE_3D_DEPTH_WRITE;
	d->depth_func = (uint8_t)(c->depth_func - GL_NEVER);
	if (c->cull_face) {
		/* the flags name the winding as seen on screen, which the y flip of
		 * the numbers does not change: GL's counterclockwise front faces
		 * are counterclockwise there too, back faces clockwise */
		bool front_ccw = c->front_face == GL_CCW;
		bool cull_back = c->cull_mode == GL_BACK;
		f |= (front_ccw == cull_back) ? VIVANTE_3D_CULL_CW : VIVANTE_3D_CULL_CCW;
	}
	if (c->shade_model == GL_FLAT)
		f |= VIVANTE_3D_FLAT;
	if (vt) {
		d->texture = vt->handle;
		if (t->mag_filter == GL_LINEAR)
			f |= VIVANTE_3D_TEX_LINEAR;
		if (t->wrap_s == GL_CLAMP_TO_EDGE)
			f |= VIVANTE_3D_TEX_CLAMP;
		if (c->tex_env_mode == GL_REPLACE)
			f |= VIVANTE_3D_TEX_REPLACE;
	}
	if (c->fog) {
		f |= VIVANTE_3D_FOG;
		d->fog_color = argb(c->fog_color);
	}
	if (c->blend && !(c->blend_src == GL_ONE && c->blend_dst == GL_ZERO)) {
		f |= VIVANTE_3D_BLEND;
		d->blend_src = blend_factor(c->blend_src);
		d->blend_dst = blend_factor(c->blend_dst);
	}
	d->flags = f;
	p->nq++;
	p->vcount += n;
}

static void viv_clear(XEGLContext* c, GLbitfield mask) {
	VivPriv* p = (VivPriv*)c->priv;
	drain(c, p);
	if (c->backend != c->priv_backend) {
		c->backend->clear(c, mask);
		return;
	}
	int x0 = 0, y0 = 0, x1 = c->width, y1 = c->height;
	if (c->scissor_test) {
		int sy = c->height - (c->sc_y + c->sc_h);
		x0 = c->sc_x > 0 ? c->sc_x : 0;
		y0 = sy > 0 ? sy : 0;
		x1 = c->sc_x + c->sc_w < c->width ? c->sc_x + c->sc_w : c->width;
		y1 = sy + c->sc_h < c->height ? sy + c->sc_h : c->height;
	}
	if (x1 <= x0 || y1 <= y0)
		return;
	const ChGpuOps* g = gpu2d();
	if ((mask & GL_COLOR_BUFFER_BIT) && c->color_mask[0] && c->color_mask[1] &&
		c->color_mask[2]) {
		float cc[4] = {c->clear_color[0], c->clear_color[1], c->clear_color[2],
					   (c->flags & XEGL_OPAQUE) ? 1.0f : c->clear_color[3]};
		uint32_t v = argb(cc);
		ChGpuSurface s = {p->color, p->direct ? c->width : p->aw, p->direct ? c->height : p->ah,
						  p->cpitch};
		if (!(g && g->fill && g->fill(&s, x0, y0, x1 - x0, y1 - y0, v)))
			for (int y = y0; y < y1; y++)
				for (int x = x0; x < x1; x++)
					p->color[(size_t)y * p->cpitch + x] = v;
	}
	if ((mask & GL_DEPTH_BUFFER_BIT) && p->depth && c->depth_mask) {
		/* the tiled layout works four rows at a time: whole tiles */
		y0 &= ~3;
		y1 = (y1 + 3) & ~3;
		if (y1 > p->ah)
			y1 = p->ah;
		/* in double: 1.0f * 16777215.0f + 0.5f rounds up to 2^24 in single
		 * precision, and 2^24 << 8 is 0 -- a clear to the near plane */
		double cd = (double)c->clear_depth;
		uint32_t d24 = cd >= 1.0 ? 0xFFFFFFu : cd <= 0.0 ? 0u : (uint32_t)(cd * 16777215.0 + 0.5);
		uint32_t v = (d24 & 0xFFFFFFu) << 8;
		ChGpuSurface s = {p->depth, p->aw, p->ah, p->aw};
		if (!(g && g->fill && g->fill(&s, 0, y0, p->aw, y1 - y0, v)))
			for (int y = y0; y < y1; y++)
				for (int x = 0; x < p->aw; x++)
					p->depth[(size_t)y * p->aw + x] = v;
	}
	gpu2d_done();
}

static void viv_finish(XEGLContext* c) {
	VivPriv* p = (VivPriv*)c->priv;
	drain(c, p);
	if (c->backend != c->priv_backend) {
		c->backend->finish(c);
		return;
	}
	present(c, p);
}

static void viv_fini(XEGLContext* c) {
	VivPriv* p = (VivPriv*)c->priv;
	if (!p)
		return;
	free_targets(p);
	unmap_surface(p->vb_h);
	if (p->vb)
		_KeMemUnmap(p->vb, (size_t)VB_VERTICES * VIVANTE_3D_VERTEX_WORDS * 4);
	for (int i = 0; i < TEX_CACHE; i++)
		tex_release(&p->tex[i]);
	free(p);
	c->priv = NULL;
}

static bool viv_init(XEGLContext* c) {
	VivPriv* p = (VivPriv*)calloc(1, sizeof(VivPriv));
	if (!p)
		return false;
	c->priv = p;
	size_t vb_bytes = (size_t)VB_VERTICES * VIVANTE_3D_VERTEX_WORDS * 4;
	p->vb = (float*)pages(vb_bytes);
	if (p->vb)
		p->vb_h = map_surface(p->vb, VIVANTE_3D_VERTEX_WORDS, VB_VERTICES, VIVANTE_3D_VERTEX_WORDS);
	if (!p->vb_h || !make_targets(c, p)) {
		if ((c->flags & XEGL_DIRECT) && p->vb_h && !gpu_rows(c->color, c->pitch))
			_KePrint("[gles]: vivante: the buffer's rows are not 64 byte aligned, no direct "
					 "drawing \r\n");
		else
			_KePrint("[gles]: vivante: could not set up the context's buffers \r\n");
		viv_fini(c);
		return false;
	}
	_KePrint("[gles]: vivante: drawing %s \r\n",
			 p->direct ? "straight into the buffer" : "into its own buffer, copied on glFinish");
	c->priv_backend = c->backend;
	return true;
}

static void viv_retarget(XEGLContext* c) {
	VivPriv* p = (VivPriv*)c->priv;
	drain(c, p);
	if (c->backend != c->priv_backend) {
		c->backend->retarget(c);
		return;
	}
	if (!make_targets(c, p))
		to_cpu(c);
}

/* the GPU keeps failing: the CPU renderer takes the context over */
static void to_cpu(XEGLContext* c) {
	VivPriv* p = (VivPriv*)c->priv;
	_KePrint("[gles]: vivante: the GPU keeps failing, drawing on the cpu from now on \r\n");
	if (p && p->color)
		present(c, p);
	viv_fini(c);
	const GLBackend* cpu = GlCpuProbe(-1);
	c->backend = cpu;
	if (!cpu->init(c))
		c->backend = NULL;
}

static const GLBackend viv_backend = {
	"vivante-gc7000", viv_init,	 viv_fini,	 viv_retarget,
	viv_clear,		  viv_draw,	 viv_finish, viv_texture_gone,
};

const GLBackend* GlVivanteProbe(int fd) {
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	if (_KeFileIoControl(fd, VIVANTE_IOC_INFO, &io) != 0)
		return NULL;
	uint32_t caps = io.uint_1;
	uint64_t gpu3d = io.ulong_1;
	if (!(caps & VIVANTE_CAP_3D_CORE) || !gpu3d) {
		_KePrint("[gles]: vivante: no 3D core \r\n");
		return NULL;
	}
	if (!(caps & VIVANTE_CAP_3D_API)) {
		const char* stage = (caps & VIVANTE_CAP_3D_SHADER) ? "shaders work, textures do not"
							: (caps & VIVANTE_CAP_3D_MMU)	 ? "draws through its MMU"
							: (caps & VIVANTE_CAP_3D_DRAW)	 ? "draws"
															 : "does not draw yet";
		/* %x takes 64 bit arguments */
		_KePrint("[gles]: vivante: GC%x rev %x: 3D core %s, not used (caps %x) \r\n",
				 (uint64_t)(gpu3d & 0xFFFFFFFF), (uint64_t)(gpu3d >> 32), stage, (uint64_t)caps);
		return NULL;
	}
	viv_fd = fd;
	_KePrint("[gles]: vivante: GC%x rev %x: rasterizing on the 3D core (caps %x) \r\n",
			 (uint64_t)(gpu3d & 0xFFFFFFFF), (uint64_t)(gpu3d >> 32), (uint64_t)caps);
	return &viv_backend;
}
