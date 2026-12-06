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

#ifndef __XENEVA_GLES_INTERNAL_H__
#define __XENEVA_GLES_INTERNAL_H__

/*
 * Inside the OpenGL ES library.
 *
 *   gl_state.cpp    the API: every gl* call, the state they set, vertex
 *                   fetch from arrays and buffer objects
 *   gl_cpu.cpp      the CPU renderer: transform, lighting, fog, clipping,
 *                   rasterization, texturing, depth, blending
 *   gl_vivante.cpp  the Vivante GC7000 3D core (/dev/vivante), when its
 *                   driver offers OpenGL ES
 *   xegl.cpp        contexts and the GL table
 *
 * The split follows Mesa's: the API and its state are shared, a renderer
 * (backend) only clears and draws from that state. A GPU backend turns
 * the fixed-function state into its own shaders; the CPU one runs it
 * directly.
 */

#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "GLES/gl.h"
#include "xegl.h"

/* XEClib's memcpy takes a non-const source */
#define gl_copy(d, s, n) memcpy((d), (void*)(s), (n))

#define GL_MAX_LIGHTS_N	   8
#define GL_MODELVIEW_DEPTH 32
#define GL_PROJECTION_DEPTH 4
#define GL_TEXTURE_DEPTH   4
#define GL_MAX_TEX_SIZE	   2048
#define GL_MAX_EXTERNAL_SIZE 8192	/* XEGLTexImageExternal: window sized */

/* column major, as GL keeps them: m[column * 4 + row] */
typedef struct {
	float m[16];
} GLMat;

typedef struct {
	bool enabled;
	GLint size;
	GLenum type;
	GLsizei stride;
	const void* pointer;
	GLuint buffer;	/* buffer object it reads from, 0: client memory */
} GLArray;

typedef struct {
	float ambient[4], diffuse[4], specular[4];
	float position[4];	/* eye coordinates */
	float spot_dir[3];	/* eye coordinates */
	float spot_exponent, spot_cutoff;
	float attenuation[3];	/* constant, linear, quadratic */
} GLLight;

typedef struct {
	float ambient[4], diffuse[4], specular[4], emission[4];
	float shininess;
} GLMaterial;

typedef struct {
	bool used;
	uint32_t* pixels;	/* A8R8G8B8, level 0 */
	int width, height;
	int pitch;			/* pixels per row */
	bool external;		/* pixels are the application's (XEGLTexImageExternal) */
	GLenum min_filter, mag_filter, wrap_s, wrap_t;
	uint32_t version;	/* changes with every upload, unique across textures */
} GLTexture;

typedef struct {
	bool used;
	uint8_t* data;
	size_t size;
} GLBuffer;

/* a vertex as the arrays (or the current values) give it */
typedef struct {
	float pos[4];
	float normal[3];
	float color[4];
	float tex[4];
} GLVertexIn;

typedef struct _gl_backend_ GLBackend;

struct _xegl_context_ {
	const GLBackend* backend;
	void* priv;	/* the backend's */
	const GLBackend* priv_backend;	/* the backend priv belongs to */
	uint32_t flags;

	/* target */
	uint32_t* color;
	int width, height, pitch;
	bool own_color;
	float* depth;	/* width * height, NULL without XEGL_DEPTH */

	GLenum error;

	/* matrices */
	GLMat modelview[GL_MODELVIEW_DEPTH];
	GLMat projection[GL_PROJECTION_DEPTH];
	GLMat texture[GL_TEXTURE_DEPTH];
	int mv_top, proj_top, tex_top;
	GLenum matrix_mode;

	/* viewport, scissor, clears */
	int vp_x, vp_y, vp_w, vp_h;
	float depth_near, depth_far;
	int sc_x, sc_y, sc_w, sc_h;
	float clear_color[4];
	float clear_depth;

	/* capabilities */
	bool depth_test, cull_face, lighting, texture_2d, blend, fog, color_material;
	bool normalize, rescale_normal, scissor_test, alpha_test, polygon_offset;
	bool light_on[GL_MAX_LIGHTS_N];

	/* per fragment and rasterization */
	GLenum depth_func;
	bool depth_mask;
	bool color_mask[4];
	GLenum cull_mode, front_face, shade_model;
	GLenum blend_src, blend_dst;
	GLenum alpha_func;
	float alpha_ref;
	float offset_factor, offset_units;
	float point_size, line_width;

	/* current attributes */
	float cur_color[4], cur_normal[3], cur_tex[4];

	/* lighting, fog */
	GLLight lights[GL_MAX_LIGHTS_N];
	float model_ambient[4];
	bool two_side;
	GLMaterial material[2];	/* front, back */
	GLenum fog_mode;
	float fog_density, fog_start, fog_end, fog_color[4];

	/* arrays and buffer objects */
	GLArray vertex_array, normal_array, color_array, texcoord_array;
	GLuint array_buffer, element_buffer;
	GLBuffer* buffers;
	int buffer_count;

	/* textures */
	GLTexture* textures;
	int texture_count;
	GLuint bound_texture;
	GLenum tex_env_mode;
	float tex_env_color[4];

	/* bumped by every state change (a GPU backend caches its state) */
	uint32_t generation;
};

/*
 * A renderer. clear and draw read everything else from the context;
 * finish returns when all drawing is in the color buffer.
 */
struct _gl_backend_ {
	const char* name;
	bool (*init)(XEGLContext* c);	/* per context; false: not this one */
	void (*fini)(XEGLContext* c);
	void (*retarget)(XEGLContext* c);	/* color / depth buffer changed */
	void (*clear)(XEGLContext* c, GLbitfield mask);
	/* indices NULL: vertices first .. first + count - 1 */
	void (*draw)(XEGLContext* c, GLenum mode, GLint first, GLsizei count, GLenum index_type,
				 const void* indices);
	void (*finish)(XEGLContext* c);
	/* texture 'name' is deleted or gets new pixels: anything the backend
	 * made of the old ones (a GPU mapping) goes now; NULL: nothing kept */
	void (*texture_gone)(XEGLContext* c, GLuint name);
};

/* one entry of the GL table */
typedef struct {
	const char* path;	/* driver node, NULL: no device (the CPU) */
	const char* name;
	const GLBackend* (*probe)(int fd);
} GLNode;

const GLBackend* GlVivanteProbe(int fd);

/* gl_cpu.cpp, for GPU backends that rasterize but leave vertices to the
 * CPU: the draw's triangles, transformed, lit and fogged, as a triangle
 * list of 12 floats per vertex -- clip x, y, z (0..w), w, color r, g, b, a,
 * texture u, v, fog factor, 0. Returns the vertices written, -1 when more
 * than 'room' would be needed (nothing written then). */
int gl_cpu_triangles(XEGLContext* c, GLenum mode, GLint first, GLsizei count, GLenum index_type,
					 const void* indices, float* out, int room);
/* vertices a draw of 'count' produces at most */
int gl_cpu_triangle_vertices(GLenum mode, GLsizei count);
const GLBackend* GlCpuProbe(int fd);

/* gl_state.cpp */
XEGLContext* gl_current();
void gl_error(XEGLContext* c, GLenum e);
void gl_state_init(XEGLContext* c);
void gl_state_free(XEGLContext* c);
/* vertex 'index' of the enabled arrays (current values for the others) */
void gl_fetch(XEGLContext* c, GLint index, GLVertexIn* out);
/* where an array reads (its buffer object's memory or the pointer) */
const uint8_t* gl_array_base(XEGLContext* c, const GLArray* a);
const uint8_t* gl_index_base(XEGLContext* c, const void* indices);
GLTexture* gl_bound_texture(XEGLContext* c);

/* matrices */
void gl_mat_identity(GLMat* m);
void gl_mat_mul(GLMat* r, const GLMat* a, const GLMat* b);	/* r = a * b */
void gl_mat_xform(const GLMat* m, const float in[4], float out[4]);
bool gl_mat_is_identity(const GLMat* m);

#endif
