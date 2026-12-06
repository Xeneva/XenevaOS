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
 * Contexts and the GL table.
 *
 * Like Chitralekha's GPU table (chgpu.cpp), the table lists the GPU driver
 * nodes with an OpenGL ES backend, in order; a context takes the first
 * whose probe accepts. The CPU renderer closes the table and always
 * accepts, so a context always gets a renderer.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <_xeneva.h>
#include <sys/_kefile.h>
#include "gles_internal.h"

static const GLNode gl_table[] = {
	/* i.MX8M Plus: GC7000UL 3D core, Drivers/GPU/vivante */
	{"/dev/vivante", "Vivante GC7000UL", GlVivanteProbe},
	/* always there */
	{NULL, "cpu", GlCpuProbe},
};

#define GL_TABLE_SIZE (sizeof(gl_table) / sizeof(gl_table[0]))

static XEGLContext* current;

XEGLContext* gl_current() {
	return current;
}

/* the first renderer in the table that accepts this context */
static const GLBackend* pick(XEGLContext* c) {
	for (uint32_t i = 0; i < GL_TABLE_SIZE; i++) {
		int fd = -1;
		if (gl_table[i].path) {
			fd = _KeOpenFile((char*)gl_table[i].path, FILE_OPEN_READ_ONLY);
			if (fd == -1)
				continue;
		}
		const GLBackend* b = gl_table[i].probe(fd);
		if (b) {
			c->backend = b;
			if (b->init(c)) {
				_KePrint("[gles]: OpenGL ES 1.1 context %dx%d on %s \r\n", c->width, c->height,
						 b->name);
				return b;
			}
			c->backend = NULL;
		}
		if (fd != -1)
			_KeCloseFile(fd);
	}
	return NULL;
}

static bool make_depth(XEGLContext* c) {
	free(c->depth);
	c->depth = NULL;
	if (!(c->flags & XEGL_DEPTH))
		return true;
	c->depth = (float*)malloc((unsigned int)((size_t)c->width * c->height * sizeof(float)));
	if (!c->depth)
		return false;
	for (size_t i = 0; i < (size_t)c->width * c->height; i++)
		c->depth[i] = 1.0f;
	return true;
}

static bool set_target(XEGLContext* c, uint32_t* pixels, int width, int height, int pitch) {
	if (width <= 0 || height <= 0)
		return false;
	if (c->own_color)
		free(c->color);
	c->own_color = false;
	c->color = pixels;
	if (!pixels) {
		c->color = (uint32_t*)calloc((size_t)width * height, 4);
		if (!c->color)
			return false;
		c->own_color = true;
		pitch = width;
	}
	c->width = width;
	c->height = height;
	c->pitch = pitch >= width ? pitch : width;
	return make_depth(c);
}

XEGLContext* XEGLCreateContext(uint32_t* pixels, int width, int height, int pitch,
							   uint32_t flags) {
	XEGLContext* c = (XEGLContext*)calloc(1, sizeof(XEGLContext));
	if (!c)
		return NULL;
	c->flags = flags;
	if (!set_target(c, pixels, width, height, pitch)) {
		XEGLDestroyContext(c);
		return NULL;
	}
	gl_state_init(c);
	if (!pick(c)) {
		XEGLDestroyContext(c);
		return NULL;
	}
	return c;
}

bool XEGLSetTarget(XEGLContext* c, uint32_t* pixels, int width, int height, int pitch) {
	if (!c)
		return false;
	if (c->backend && c->backend->finish)
		c->backend->finish(c);
	if (!set_target(c, pixels, width, height, pitch))
		return false;
	if (c->backend)
		c->backend->retarget(c);
	return true;
}

void XEGLMakeCurrent(XEGLContext* c) {
	current = c;
}

XEGLContext* XEGLGetCurrent(void) {
	return current;
}

void XEGLDestroyContext(XEGLContext* c) {
	if (!c)
		return;
	if (c->backend)
		c->backend->fini(c);
	gl_state_free(c);
	if (c->own_color)
		free(c->color);
	free(c->depth);
	if (current == c)
		current = NULL;
	free(c);
}

const char* XEGLRendererName(XEGLContext* c) {
	return c && c->backend ? c->backend->name : "none";
}

uint32_t* XEGLColorBuffer(XEGLContext* c) {
	return c ? c->color : NULL;
}

void xeglPerspective(GLfloat fovy, GLfloat aspect, GLfloat zNear, GLfloat zFar) {
	float t = zNear * tanf(fovy * 3.14159265358979f / 360.0f);
	float r = t * aspect;
	glFrustumf(-r, r, -t, t, zNear, zFar);
}

void xeglLookAt(GLfloat ex, GLfloat ey, GLfloat ez, GLfloat cx, GLfloat cy, GLfloat cz, GLfloat ux,
				GLfloat uy, GLfloat uz) {
	float f[3] = {cx - ex, cy - ey, cz - ez};
	float fl = sqrtf(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
	if (fl == 0.0f)
		return;
	f[0] /= fl, f[1] /= fl, f[2] /= fl;
	/* s = f x up, u = s x f */
	float s[3] = {f[1] * uz - f[2] * uy, f[2] * ux - f[0] * uz, f[0] * uy - f[1] * ux};
	float sl = sqrtf(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
	if (sl == 0.0f)
		return;
	s[0] /= sl, s[1] /= sl, s[2] /= sl;
	float u[3] = {s[1] * f[2] - s[2] * f[1], s[2] * f[0] - s[0] * f[2], s[0] * f[1] - s[1] * f[0]};
	GLfloat m[16] = {s[0], u[0], -f[0], 0, s[1], u[1], -f[1], 0,
					 s[2], u[2], -f[2], 0, 0,	 0,	   0,	  1};
	glMultMatrixf(m);
	glTranslatef(-ex, -ey, -ez);
}
