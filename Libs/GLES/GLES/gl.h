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

#ifndef __XENEVA_GLES_GL_H__
#define __XENEVA_GLES_GL_H__

/*
 * OpenGL ES 1.1 (common profile) for XenevaOS: the fixed-function API --
 * matrices, lighting, fog, textures, vertex arrays and buffer objects.
 * Contexts come from xegl.h. What is implemented is listed per group
 * below; a call outside it sets GL_INVALID_ENUM.
 */

#include <stdint.h>
#include <_xeneva.h>

typedef void GLvoid;
typedef unsigned int GLenum;
typedef unsigned char GLboolean;
typedef unsigned int GLbitfield;
typedef signed char GLbyte;
typedef short GLshort;
typedef int GLint;
typedef int GLsizei;
typedef unsigned char GLubyte;
typedef unsigned short GLushort;
typedef unsigned int GLuint;
typedef float GLfloat;
typedef float GLclampf;
typedef int GLfixed;
typedef int GLclampx;
typedef intptr_t GLintptr;
typedef intptr_t GLsizeiptr;

#define GL_FALSE 0
#define GL_TRUE  1

/* primitives */
#define GL_POINTS		  0x0000
#define GL_LINES		  0x0001
#define GL_LINE_LOOP	  0x0002
#define GL_LINE_STRIP	  0x0003
#define GL_TRIANGLES	  0x0004
#define GL_TRIANGLE_STRIP 0x0005
#define GL_TRIANGLE_FAN	  0x0006

/* clear */
#define GL_DEPTH_BUFFER_BIT	  0x00000100
#define GL_STENCIL_BUFFER_BIT 0x00000400
#define GL_COLOR_BUFFER_BIT	  0x00004000

/* comparisons */
#define GL_NEVER	0x0200
#define GL_LESS		0x0201
#define GL_EQUAL	0x0202
#define GL_LEQUAL	0x0203
#define GL_GREATER	0x0204
#define GL_NOTEQUAL 0x0205
#define GL_GEQUAL	0x0206
#define GL_ALWAYS	0x0207

/* blending */
#define GL_ZERO				   0
#define GL_ONE				   1
#define GL_SRC_COLOR		   0x0300
#define GL_ONE_MINUS_SRC_COLOR 0x0301
#define GL_SRC_ALPHA		   0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_DST_ALPHA		   0x0304
#define GL_ONE_MINUS_DST_ALPHA 0x0305
#define GL_DST_COLOR		   0x0306
#define GL_ONE_MINUS_DST_COLOR 0x0307
#define GL_SRC_ALPHA_SATURATE  0x0308

/* faces */
#define GL_FRONT		  0x0404
#define GL_BACK			  0x0405
#define GL_FRONT_AND_BACK 0x0408
#define GL_CW			  0x0900
#define GL_CCW			  0x0901

/* errors */
#define GL_NO_ERROR			 0
#define GL_INVALID_ENUM		 0x0500
#define GL_INVALID_VALUE	 0x0501
#define GL_INVALID_OPERATION 0x0502
#define GL_STACK_OVERFLOW	 0x0503
#define GL_STACK_UNDERFLOW	 0x0504
#define GL_OUT_OF_MEMORY	 0x0505

/* capabilities (glEnable / glDisable) */
#define GL_POINT_SMOOTH		 0x0B10
#define GL_LINE_SMOOTH		 0x0B20
#define GL_CULL_FACE		 0x0B44
#define GL_LIGHTING			 0x0B50
#define GL_COLOR_MATERIAL	 0x0B57
#define GL_FOG				 0x0B60
#define GL_DEPTH_TEST		 0x0B71
#define GL_STENCIL_TEST		 0x0B90
#define GL_NORMALIZE		 0x0BA1
#define GL_ALPHA_TEST		 0x0BC0
#define GL_DITHER			 0x0BD0
#define GL_BLEND			 0x0BE2
#define GL_SCISSOR_TEST		 0x0C11
#define GL_TEXTURE_2D		 0x0DE1
#define GL_POLYGON_OFFSET_FILL 0x8037
#define GL_RESCALE_NORMAL	 0x803A
#define GL_MULTISAMPLE		 0x809D
#define GL_LIGHT0			 0x4000
#define GL_LIGHT1			 0x4001
#define GL_LIGHT2			 0x4002
#define GL_LIGHT3			 0x4003
#define GL_LIGHT4			 0x4004
#define GL_LIGHT5			 0x4005
#define GL_LIGHT6			 0x4006
#define GL_LIGHT7			 0x4007

/* state queries */
#define GL_CULL_FACE_MODE			  0x0B45
#define GL_FRONT_FACE				  0x0B46
#define GL_LIGHT_MODEL_TWO_SIDE		  0x0B52
#define GL_LIGHT_MODEL_AMBIENT		  0x0B53
#define GL_SHADE_MODEL				  0x0B54
#define GL_FOG_DENSITY				  0x0B62
#define GL_FOG_START				  0x0B63
#define GL_FOG_END					  0x0B64
#define GL_FOG_MODE					  0x0B65
#define GL_FOG_COLOR				  0x0B66
#define GL_DEPTH_RANGE				  0x0B70
#define GL_DEPTH_WRITEMASK			  0x0B72
#define GL_DEPTH_CLEAR_VALUE		  0x0B73
#define GL_DEPTH_FUNC				  0x0B74
#define GL_MATRIX_MODE				  0x0BA0
#define GL_VIEWPORT					  0x0BA2
#define GL_SCISSOR_BOX				  0x0C10
#define GL_PERSPECTIVE_CORRECTION_HINT 0x0C50
#define GL_MAX_LIGHTS				  0x0D31
#define GL_MAX_TEXTURE_SIZE			  0x0D33
#define GL_MAX_MODELVIEW_STACK_DEPTH  0x0D36

/* hints */
#define GL_DONT_CARE 0x1100
#define GL_FASTEST	 0x1101
#define GL_NICEST	 0x1102

/* lights and materials */
#define GL_AMBIENT				 0x1200
#define GL_DIFFUSE				 0x1201
#define GL_SPECULAR				 0x1202
#define GL_POSITION				 0x1203
#define GL_SPOT_DIRECTION		 0x1204
#define GL_SPOT_EXPONENT		 0x1205
#define GL_SPOT_CUTOFF			 0x1206
#define GL_CONSTANT_ATTENUATION	 0x1207
#define GL_LINEAR_ATTENUATION	 0x1208
#define GL_QUADRATIC_ATTENUATION 0x1209
#define GL_EMISSION				 0x1600
#define GL_SHININESS			 0x1601
#define GL_AMBIENT_AND_DIFFUSE	 0x1602

/* data types */
#define GL_BYTE			  0x1400
#define GL_UNSIGNED_BYTE  0x1401
#define GL_SHORT		  0x1402
#define GL_UNSIGNED_SHORT 0x1403
#define GL_UNSIGNED_INT	  0x1405
#define GL_FLOAT		  0x1406
#define GL_FIXED		  0x140C

/* matrices */
#define GL_MODELVIEW  0x1700
#define GL_PROJECTION 0x1701
#define GL_TEXTURE	  0x1702

/* pixel formats */
#define GL_ALPHA		   0x1906
#define GL_RGB			   0x1907
#define GL_RGBA			   0x1908
#define GL_LUMINANCE	   0x1909
#define GL_LUMINANCE_ALPHA 0x190A

/* shading, fog */
#define GL_FLAT	  0x1D00
#define GL_SMOOTH 0x1D01
#define GL_EXP	  0x0800
#define GL_EXP2	  0x0801
/* GL_LINEAR (below) is the third fog mode */

/* strings */
#define GL_VENDOR	  0x1F00
#define GL_RENDERER	  0x1F01
#define GL_VERSION	  0x1F02
#define GL_EXTENSIONS 0x1F03

/* textures */
#define GL_ADD					  0x0104
#define GL_REPLACE				  0x1E01
#define GL_MODULATE				  0x2100
#define GL_DECAL				  0x2101
#define GL_TEXTURE_ENV_MODE		  0x2200
#define GL_TEXTURE_ENV_COLOR	  0x2201
#define GL_TEXTURE_ENV			  0x2300
#define GL_NEAREST				  0x2600
#define GL_LINEAR				  0x2601
#define GL_NEAREST_MIPMAP_NEAREST 0x2700
#define GL_LINEAR_MIPMAP_NEAREST  0x2701
#define GL_NEAREST_MIPMAP_LINEAR  0x2702
#define GL_LINEAR_MIPMAP_LINEAR	  0x2703
#define GL_TEXTURE_MAG_FILTER	  0x2800
#define GL_TEXTURE_MIN_FILTER	  0x2801
#define GL_TEXTURE_WRAP_S		  0x2802
#define GL_TEXTURE_WRAP_T		  0x2803
#define GL_REPEAT				  0x2901
#define GL_CLAMP_TO_EDGE		  0x812F
#define GL_GENERATE_MIPMAP		  0x8191
#define GL_TEXTURE0				  0x84C0

/* vertex arrays, buffer objects */
#define GL_VERTEX_ARRAY		   0x8074
#define GL_NORMAL_ARRAY		   0x8075
#define GL_COLOR_ARRAY		   0x8076
#define GL_TEXTURE_COORD_ARRAY 0x8078
#define GL_ARRAY_BUFFER		   0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_STREAM_DRAW		   0x88E0
#define GL_STATIC_DRAW		   0x88E4
#define GL_DYNAMIC_DRAW		   0x88E8

#ifdef __cplusplus
XE_EXTERN {
#endif

/* errors, strings, synchronisation */
XE_LIB GLenum glGetError(void);
XE_LIB const GLubyte* glGetString(GLenum name);
XE_LIB void glGetIntegerv(GLenum pname, GLint* params);
XE_LIB void glGetFloatv(GLenum pname, GLfloat* params);
XE_LIB GLboolean glIsEnabled(GLenum cap);
XE_LIB void glFinish(void);
XE_LIB void glFlush(void);
XE_LIB void glHint(GLenum target, GLenum mode);

/* state */
XE_LIB void glEnable(GLenum cap);
XE_LIB void glDisable(GLenum cap);
XE_LIB void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
XE_LIB void glScissor(GLint x, GLint y, GLsizei width, GLsizei height);
XE_LIB void glDepthRangef(GLclampf zNear, GLclampf zFar);
XE_LIB void glClearColor(GLclampf red, GLclampf green, GLclampf blue, GLclampf alpha);
XE_LIB void glClearDepthf(GLclampf depth);
XE_LIB void glClear(GLbitfield mask);
XE_LIB void glDepthFunc(GLenum func);
XE_LIB void glDepthMask(GLboolean flag);
XE_LIB void glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha);
XE_LIB void glCullFace(GLenum mode);
XE_LIB void glFrontFace(GLenum mode);
XE_LIB void glShadeModel(GLenum mode);
XE_LIB void glBlendFunc(GLenum sfactor, GLenum dfactor);
XE_LIB void glAlphaFunc(GLenum func, GLclampf ref);
XE_LIB void glPolygonOffset(GLfloat factor, GLfloat units);
XE_LIB void glPointSize(GLfloat size);
XE_LIB void glLineWidth(GLfloat width);

/* matrices */
XE_LIB void glMatrixMode(GLenum mode);
XE_LIB void glLoadIdentity(void);
XE_LIB void glLoadMatrixf(const GLfloat* m);
XE_LIB void glMultMatrixf(const GLfloat* m);
XE_LIB void glPushMatrix(void);
XE_LIB void glPopMatrix(void);
XE_LIB void glTranslatef(GLfloat x, GLfloat y, GLfloat z);
XE_LIB void glRotatef(GLfloat angle, GLfloat x, GLfloat y, GLfloat z);
XE_LIB void glScalef(GLfloat x, GLfloat y, GLfloat z);
XE_LIB void glFrustumf(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top, GLfloat zNear,
					   GLfloat zFar);
XE_LIB void glOrthof(GLfloat left, GLfloat right, GLfloat bottom, GLfloat top, GLfloat zNear,
					 GLfloat zFar);

/* current vertex attributes */
XE_LIB void glColor4f(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
XE_LIB void glColor4ub(GLubyte red, GLubyte green, GLubyte blue, GLubyte alpha);
XE_LIB void glNormal3f(GLfloat nx, GLfloat ny, GLfloat nz);
XE_LIB void glMultiTexCoord4f(GLenum target, GLfloat s, GLfloat t, GLfloat r, GLfloat q);

/* lighting, materials, fog */
XE_LIB void glLightf(GLenum light, GLenum pname, GLfloat param);
XE_LIB void glLightfv(GLenum light, GLenum pname, const GLfloat* params);
XE_LIB void glLightModelf(GLenum pname, GLfloat param);
XE_LIB void glLightModelfv(GLenum pname, const GLfloat* params);
XE_LIB void glMaterialf(GLenum face, GLenum pname, GLfloat param);
XE_LIB void glMaterialfv(GLenum face, GLenum pname, const GLfloat* params);
XE_LIB void glFogf(GLenum pname, GLfloat param);
XE_LIB void glFogfv(GLenum pname, const GLfloat* params);

/* vertex arrays */
XE_LIB void glEnableClientState(GLenum array);
XE_LIB void glDisableClientState(GLenum array);
XE_LIB void glVertexPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* pointer);
XE_LIB void glNormalPointer(GLenum type, GLsizei stride, const GLvoid* pointer);
XE_LIB void glColorPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* pointer);
XE_LIB void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const GLvoid* pointer);
XE_LIB void glClientActiveTexture(GLenum texture);
XE_LIB void glActiveTexture(GLenum texture);
XE_LIB void glDrawArrays(GLenum mode, GLint first, GLsizei count);
XE_LIB void glDrawElements(GLenum mode, GLsizei count, GLenum type, const GLvoid* indices);

/* buffer objects */
XE_LIB void glGenBuffers(GLsizei n, GLuint* buffers);
XE_LIB void glDeleteBuffers(GLsizei n, const GLuint* buffers);
XE_LIB void glBindBuffer(GLenum target, GLuint buffer);
XE_LIB void glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage);
XE_LIB void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data);

/* textures */
XE_LIB void glGenTextures(GLsizei n, GLuint* textures);
XE_LIB void glDeleteTextures(GLsizei n, const GLuint* textures);
XE_LIB void glBindTexture(GLenum target, GLuint texture);
XE_LIB void glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width,
						 GLsizei height, GLint border, GLenum format, GLenum type,
						 const GLvoid* pixels);
XE_LIB void glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset,
							GLsizei width, GLsizei height, GLenum format, GLenum type,
							const GLvoid* pixels);
XE_LIB void glTexParameteri(GLenum target, GLenum pname, GLint param);
XE_LIB void glTexParameterf(GLenum target, GLenum pname, GLfloat param);
XE_LIB void glTexEnvi(GLenum target, GLenum pname, GLint param);
XE_LIB void glTexEnvf(GLenum target, GLenum pname, GLfloat param);
XE_LIB void glTexEnvfv(GLenum target, GLenum pname, const GLfloat* params);

#ifdef __cplusplus
}
#endif

#endif
