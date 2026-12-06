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
 * compose3d's windows on the 3D core (see compose3d_gpu.h).
 *
 * One OpenGL ES context draws straight into the screen canvas
 * (XEGL_DIRECT: the 3D core's pixel engine writes the canvas itself, so
 * the panorama, the HUD and the cursor the CPU draws stay where they are).
 * A window is a textured quad: its four corners in camera space under a
 * projection matrix that is the compositor's own pinhole camera, so the
 * core's perspective-correct texturing samples the very texels compose3d's
 * span mapper would. The texture is the window's shared buffer itself
 * (XEGLTexImageExternal): read in place when its rows suit the texture
 * unit, else copied by the 2D core when the window reports damage.
 * Blending is the CPU's source over (alpha, 1 - alpha), the window's
 * opacity multiplying its pixels' alpha.
 *
 * Without a 3D core, or when the GL context ends up on the CPU renderer
 * (the driver kept refusing), the module turns itself off and compose3d
 * draws every window with its CPU mapper as before.
 *
 * Built with LLVM (libGLES is LLVM only); the GCC build gets the off
 * switch below and keeps the CPU path.
 */

#include "compose3d_gpu.h"
#include <string.h>
#include <_xeneva.h>
#include <sys/_kefile.h>

#ifdef DEO_GLES

#include <xegl.h>
#include <GLES/gl.h>

#define GPU_TEXTURES 64
#define STATS_EVERY	 2000 /* frames between two log lines */

typedef struct {
	const void* key;
	uint32_t handle;
	GLuint tex;
	const uint32_t* pixels;
	int w, h;
	bool changed;
} GpuTex;

static XEGLContext* ctx;
static bool off;
static uint32_t* target;
static int tw, th, tpitch;
static GpuTex texs[GPU_TEXTURES];
static uint32_t frames, draws, declined;

static void drop_all() {
	if (ctx) {
		XEGLMakeCurrent(ctx);
		for (int i = 0; i < GPU_TEXTURES; i++)
			if (texs[i].key)
				glDeleteTextures(1, &texs[i].tex);
		XEGLDestroyContext(ctx);
	}
	memset(texs, 0, sizeof(texs));
	ctx = NULL;
}

static void turn_off(const char* why) {
	_KePrint("[deodhaiXR]: 3D windows on the cpu: %s \r\n", why);
	drop_all();
	off = true;
}

static bool on_gpu() {
	return ctx && strcmp(XEGLRendererName(ctx), "cpu") != 0;
}

bool Deo3DGpuBegin(ChCanvas* canvas, float f, float cx, float cy) {
	if (off || !canvas || !canvas->buffer)
		return false;
	int W = (int)canvas->canvasWidth, H = (int)canvas->canvasHeight;
	if (!ctx) {
		/* no GPU node: not even a CPU GL context (it starts threads) */
		int fd = _KeOpenFile((char*)"/dev/vivante", FILE_OPEN_READ_ONLY);
		if (fd == -1) {
			off = true;
			return false;
		}
		_KeCloseFile(fd);
		ctx = XEGLCreateContext(canvas->buffer, W, H, W, XEGL_DIRECT | XEGL_OPAQUE);
		if (!ctx) {
			turn_off("no OpenGL ES context");
			return false;
		}
		if (!on_gpu()) {
			turn_off("no 3D core to draw the screen with");
			return false;
		}
		target = canvas->buffer, tw = W, th = H, tpitch = W;
		_KePrint("[deodhaiXR]: 3D windows on the 3D core (%s), %dx%d \r\n", XEGLRendererName(ctx),
				 W, H);
	} else if (canvas->buffer != target || W != tw || H != th || W != tpitch) {
		XEGLMakeCurrent(ctx);
		if (!XEGLSetTarget(ctx, canvas->buffer, W, H, W)) {
			turn_off("the screen changed and the context could not follow");
			return false;
		}
		target = canvas->buffer, tw = W, th = H, tpitch = W;
	}
	XEGLMakeCurrent(ctx);
	if (!on_gpu()) {
		turn_off("the 3D core kept refusing draws");
		return false;
	}

	/* the compositor's camera: screen x = cx + f x / z, y = cy + f y / z
	 * (y down), as clip coordinates with w = z; GL's y is up */
	GLfloat m[16];
	memset(m, 0, sizeof(m));
	m[0] = 2.0f * f / (float)W;
	m[8] = 2.0f * cx / (float)W - 1.0f;
	m[5] = -2.0f * f / (float)H;
	m[9] = 1.0f - 2.0f * cy / (float)H;
	m[11] = 1.0f; /* w = z; z stays 0, mid depth range */
	glViewport(0, 0, W, H);
	glMatrixMode(GL_PROJECTION);
	glLoadMatrixf(m);
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_LIGHTING);
	glDisable(GL_FOG);
	glEnable(GL_TEXTURE_2D);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
	glEnable(GL_SCISSOR_TEST);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glDisableClientState(GL_COLOR_ARRAY);
	glDisableClientState(GL_NORMAL_ARRAY);

	/* windows that changed since their texture was made: refreshed now,
	 * before anything is queued (a refresh waits for the queue) */
	for (int i = 0; i < GPU_TEXTURES; i++)
		if (texs[i].key && texs[i].changed) {
			XEGLTextureChanged(texs[i].tex);
			texs[i].changed = false;
		}
	if (++frames % STATS_EVERY == 0)
		_KePrint("[deodhaiXR]: 3D windows: %d drawn on the 3D core, %d on the cpu (last %d "
				 "frames) \r\n",
				 draws, declined, STATS_EVERY);
	if (frames % STATS_EVERY == 0)
		draws = declined = 0;
	return true;
}

static GpuTex* find(const void* key) {
	for (int i = 0; i < GPU_TEXTURES; i++)
		if (texs[i].key == key)
			return &texs[i];
	return NULL;
}

void Deo3DGpuChanged(const void* key) {
	GpuTex* t = find(key);
	if (t)
		t->changed = true;
}

/* the window's texture, (re)made when the window or its buffer is new */
static GpuTex* texture_of(const Deo3DGpuQuad* q) {
	GpuTex* t = find(q->key);
	if (t && t->handle == q->handle && t->pixels == q->pixels && t->w == q->width &&
		t->h == q->height) {
		glBindTexture(GL_TEXTURE_2D, t->tex);
		return t;
	}
	if (!t) {
		t = find(NULL);
		if (!t)
			return NULL;
		glGenTextures(1, &t->tex);
		if (!t->tex)
			return NULL;
	}
	t->key = q->key;
	t->handle = q->handle;
	t->pixels = q->pixels;
	t->w = q->width;
	t->h = q->height;
	t->changed = false;
	glBindTexture(GL_TEXTURE_2D, t->tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	if (!XEGLTexImageExternal(q->pixels, q->width, q->height, q->width)) {
		glDeleteTextures(1, &t->tex);
		memset(t, 0, sizeof(*t));
		return NULL;
	}
	return t;
}

bool Deo3DGpuDraw(const Deo3DGpuQuad* q, const Rect* clip) {
	if (!ctx || off || !q->pixels || q->width <= 0 || q->height <= 0 || clip->w <= 0 ||
		clip->h <= 0) {
		declined++;
		return false;
	}
	if (!texture_of(q)) {
		declined++;
		return false;
	}
	GLfloat pos[12];
	for (int k = 0; k < 4; k++)
		for (int i = 0; i < 3; i++)
			pos[k * 3 + i] = q->corner[k][i];
	static const GLfloat uv[8] = {0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
	glColor4f(1.0f, 1.0f, 1.0f, q->opacity);
	glScissor(clip->x, th - (clip->y + clip->h), clip->w, clip->h);
	glVertexPointer(3, GL_FLOAT, 0, pos);
	glTexCoordPointer(2, GL_FLOAT, 0, uv);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
	draws++;
	return true;
}

void Deo3DGpuFlush() {
	if (ctx && !off)
		glFinish();
}

void Deo3DGpuEnd() {
	Deo3DGpuFlush();
}

void Deo3DGpuForget(const void* key) {
	GpuTex* t = find(key);
	if (!t || !ctx)
		return;
	XEGLMakeCurrent(ctx);
	glDeleteTextures(1, &t->tex); /* waits for draws reading it */
	memset(t, 0, sizeof(*t));
}

const char* Deo3DGpuRenderer() {
	return on_gpu() ? XEGLRendererName(ctx) : "cpu";
}

#else /* no libGLES in this build: compose3d's CPU mapper draws */

bool Deo3DGpuBegin(ChCanvas*, float, float, float) {
	return false;
}
void Deo3DGpuChanged(const void*) {}
bool Deo3DGpuDraw(const Deo3DGpuQuad*, const Rect*) {
	return false;
}
void Deo3DGpuFlush() {}
void Deo3DGpuEnd() {}
void Deo3DGpuForget(const void*) {}
const char* Deo3DGpuRenderer() {
	return "cpu";
}

#endif
