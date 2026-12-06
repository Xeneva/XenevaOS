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

#ifndef __XENEVA_XEGL_H__
#define __XENEVA_XEGL_H__

/*
 * XEGL: OpenGL ES contexts on XenevaOS (what EGL is elsewhere).
 *
 * A context draws into a pixel buffer -- normally the part of a
 * Chitralekha window's canvas the scene covers, so a frame is: GL calls,
 * glFinish(), ChWindowUpdate(). Drawing may still be under way until
 * glFinish() returns: the buffer is only complete then. It picks its renderer from the GL table
 * (xegl.cpp): one entry per GPU driver node with an OpenGL ES backend, the
 * CPU rasterizer last, which always works. The application does not know
 * which one it got (XEGLRendererName tells, for a log line).
 */

#include <stdint.h>
#include <_xeneva.h>
#include "GLES/gl.h"

typedef struct _xegl_context_ XEGLContext;

#define XEGL_DEPTH	1	/* a depth buffer */
#define XEGL_OPAQUE 2	/* alpha written as 255 (the buffer is a window's) */
/* drawing lands in the buffer itself, never through a copy of the whole
 * buffer at glFinish: the caller mixes its own CPU drawing in (after
 * glFinish) and must not lose it (a compositor). A GPU renderer that
 * cannot draw there declines the context; the CPU renderer always can. */
#define XEGL_DIRECT 4
/* threads the CPU renderer draws with (1..8), XEGL_THREADS_DEFAULT if 0 */
#define XEGL_THREADS_SHIFT	 8
#define XEGL_THREADS(n)		 ((uint32_t)(n) << XEGL_THREADS_SHIFT)
#define XEGL_THREADS_DEFAULT 4

#ifdef __cplusplus
XE_EXTERN {
#endif

/**
 * @brief XEGLCreateContext -- a context drawing into pixels (A8R8G8B8,
 * pitch in pixels, the caller's memory); pixels NULL: the context makes
 * its own buffer. NULL when out of memory.
 */
XE_LIB XEGLContext* XEGLCreateContext(uint32_t* pixels, int width, int height, int pitch,
									  uint32_t flags);

/**
 * @brief XEGLSetTarget -- draw into another buffer from now on (the window
 * was resized); the depth buffer follows the size, the viewport does not
 */
XE_LIB bool XEGLSetTarget(XEGLContext* ctx, uint32_t* pixels, int width, int height, int pitch);

XE_LIB void XEGLMakeCurrent(XEGLContext* ctx);
XE_LIB XEGLContext* XEGLGetCurrent(void);
XE_LIB void XEGLDestroyContext(XEGLContext* ctx);

/* the renderer drawing for the context ("cpu", "vivante-gc7000", ...) */
XE_LIB const char* XEGLRendererName(XEGLContext* ctx);

/* the color buffer the context draws into */
XE_LIB uint32_t* XEGLColorBuffer(XEGLContext* ctx);

/**
 * @brief XEGLTexImageExternal -- the bound texture samples the caller's
 * pixels in place (A8R8G8B8, pitch in pixels), no copy: a compositor's
 * window buffers. They must stay valid until the texture is deleted or
 * respecified; after writing them call XEGLTextureChanged. A GPU renderer
 * reads them directly when their rows suit it, else it copies them once
 * per change.
 */
XE_LIB bool XEGLTexImageExternal(const uint32_t* pixels, int width, int height, int pitch);
XE_LIB void XEGLTextureChanged(GLuint texture);

/* helpers in the spirit of GLU, on the current matrix */
XE_LIB void xeglPerspective(GLfloat fovy_degrees, GLfloat aspect, GLfloat zNear, GLfloat zFar);
XE_LIB void xeglLookAt(GLfloat eyeX, GLfloat eyeY, GLfloat eyeZ, GLfloat centerX, GLfloat centerY,
					   GLfloat centerZ, GLfloat upX, GLfloat upY, GLfloat upZ);

#ifdef __cplusplus
}
#endif

#endif
