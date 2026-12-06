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

#ifndef __VIVANTE_IOCTL_H__
#define __VIVANTE_IOCTL_H__

/*
 * /dev/vivante -- the Vivante GPU driver's interface to user space
 * (Drivers/GPU/vivante). Arguments travel in the usual file io-control
 * block (AuFileIOControl / XEFileIOControl); every call returns 0 when it
 * did its work and -1 when it did not.
 *
 * VIVANTE_IOC_INFO
 *   out uint_1   VIVANTE_CAP_* bits: what is usable right now
 *       uint_2   2D core model (0x520 on the i.MX8M Plus), 0 when absent
 *       ulong_1  3D core model | revision << 32 (0x7000 / 0x6204)
 *       ulong_2  2D core revision
 *       ushort_1 stride / address alignment 2D operations need, in bytes
 *                (4: any 32 bit pixel surface)
 *
 * VIVANTE_IOC_MAP -- make a surface in the caller's memory GPU visible
 *   in  ulong_1  address of its first pixel
 *       uint_1   width, uint_2 height (pixels), ushort_1 pitch (pixels)
 *   out ulong_2  handle for VIVANTE_IOC_DRAW
 *   The pages stay the caller's: the driver checks they are still mapped
 *   the same way before every operation that uses them (and follows them
 *   when they changed), so a handle can never reach memory the caller no
 *   longer owns. Handles are only valid in the address space that made
 *   them.
 *
 * VIVANTE_IOC_UNMAP
 *   in  ulong_1  handle
 *
 * VIVANTE_IOC_DRAW -- one 2D operation, finished when the call returns
 *   in  uchar_1  VIVANTE_OP_*
 *       uchar_2  constant opacity 0..255 (VIVANTE_OP_ALPHA)
 *       uint_1   destination handle, uint_2 source handle (0 for FILL)
 *       ulong_1  VIVANTE_XY4(dst x, dst y, src x, src y)
 *       ulong_2  VIVANTE_WHC(width, height, ARGB color for FILL)
 *   VIVANTE_OP_STRETCH: the whole source scaled to a rectangle
 *       uchar_2  VIVANTE_STRETCH_* flags
 *       ulong_1  VIVANTE_XY4(dst x, dst y, scaled width, scaled height)
 *       ulong_2  VIVANTE_XY4(clip x, y, width, height): only this part of
 *                the destination is written
 *   -1 means nothing was drawn (rectangle outside a surface, pages gone,
 *   alignment, GPU busy or failed): the caller draws it with the CPU.
 *
 * VIVANTE_IOC_BATCH -- several operations in one submit: one wait for
 *   all of them, finished when the call returns
 *   in  ulong_1  address of an array of vivante_op_t
 *       uint_1   how many (1 .. VIVANTE_BATCH_MAX)
 *   out uint_2   how many of them, from the first, were drawn. They run
 *                in order, each after the one before has been written
 *                (one may read what an earlier one drew); the first one
 *                refused ends the batch, and the caller draws it and the
 *                rest with the CPU, in order.
 *
 * VIVANTE_IOC_3D_SUBMIT -- triangles on the 3D core (VIVANTE_CAP_3D_API)
 *   in  ulong_1  address of an array of vivante_3d_draw_t
 *       uint_1   how many (1 .. VIVANTE_3D_DRAWS_MAX)
 *   out uint_2   how many of them, from the first, were drawn (they run in
 *                order; one that is refused ends the submit there)
 *   Every buffer is a surface the caller mapped (VIVANTE_IOC_MAP): the
 *   color target, its depth buffer, the vertices (a "surface" of
 *   VIVANTE_3D_VERTEX_WORDS words per row, one row per vertex) and a
 *   texture. The kernel builds the command stream itself, with shaders
 *   of its own: applications give neither GPU addresses nor shader code.
 *   Finished when the call returns.
 *
 * Pixels are 32 bit A8R8G8B8, colors not premultiplied.
 */

#define VIVANTE_DEVICE_PATH "/dev/vivante"

#define VIVANTE_IOC_INFO  0x5A01
#define VIVANTE_IOC_MAP   0x5A02
#define VIVANTE_IOC_UNMAP 0x5A03
#define VIVANTE_IOC_DRAW  0x5A04
#define VIVANTE_IOC_BATCH 0x5A05
#define VIVANTE_IOC_3D_SUBMIT 0x5A06

#define VIVANTE_CAP_2D_CORE    (1u << 0) /* 2D core reset and identified */
#define VIVANTE_CAP_3D_CORE    (1u << 1) /* 3D core reset and identified */
#define VIVANTE_CAP_2D_FILL    (1u << 2) /* solid fills */
#define VIVANTE_CAP_2D_BLIT    (1u << 3) /* copies between surfaces */
#define VIVANTE_CAP_2D_BLEND   (1u << 4) /* source over destination, per pixel alpha */
#define VIVANTE_CAP_2D_STRETCH (1u << 5) /* scaled copies */
#define VIVANTE_CAP_USER_MEM   (1u << 6) /* process memory reachable (GPU MMU) */
#define VIVANTE_CAP_3D_GL      (1u << 7) /* OpenGL ES through the 3D core */
#define VIVANTE_CAP_2D_ALPHA   (1u << 8) /* blend at a constant opacity */
#define VIVANTE_CAP_3D_DRAW    (1u << 9) /* 3D pipeline drew its test triangle */
#define VIVANTE_CAP_3D_MMU     (1u << 10) /* ... through its MMU (2D core's tables) */
#define VIVANTE_CAP_3D_SHADER  (1u << 11) /* ... with real shaders, constants, depth */
#define VIVANTE_CAP_3D_API     (1u << 12) /* textures too: VIVANTE_IOC_3D_SUBMIT works */

/* every 2D and 3D capability is the result of a self test at driver start */

#define VIVANTE_OP_FILL  1 /* destination rectangle = color */
#define VIVANTE_OP_COPY  2 /* destination = source */
#define VIVANTE_OP_OVER  3 /* source over destination, source pixel alpha */
#define VIVANTE_OP_ALPHA 4 /* source * a + destination * (1 - a), a constant */
#define VIVANTE_OP_STRETCH 5 /* whole source, scaled (nearest pixel), clipped */

#define VIVANTE_STRETCH_BLEND 1 /* source over destination, else a copy */

/* one operation of a VIVANTE_IOC_BATCH, the fields VIVANTE_IOC_DRAW takes */
typedef struct _vivante_op_ {
	uint8_t op;			/* VIVANTE_OP_* */
	uint8_t alpha;		/* opacity (OP_ALPHA) or VIVANTE_STRETCH_* flags */
	uint16_t reserved;
	uint32_t dst;		/* destination handle */
	uint32_t src;		/* source handle, 0 for FILL */
	uint32_t reserved2;
	uint64_t xy4;		/* as VIVANTE_IOC_DRAW's ulong_1 */
	uint64_t whc;		/* as its ulong_2 */
} vivante_op_t;

#define VIVANTE_BATCH_MAX 64

/*
 * A 3D draw: a triangle list from a vertex buffer.
 *
 * A vertex is VIVANTE_3D_VERTEX_WORDS floats: clip position x, y, z, w
 * (z already in the core's range: 0 at the near plane, w at the far one),
 * color r, g, b, a (0..1), texture u, v, fog factor (1: no fog), unused.
 * The core clips, divides by w, maps to the viewport, rasterizes and runs
 * per pixel: texture (modulate or replace), fog, depth test, blending.
 */
#define VIVANTE_3D_VERTEX_WORDS 12
#define VIVANTE_3D_DRAWS_MAX	16

#define VIVANTE_3D_DEPTH_TEST  0x0001 /* compare with depth_func */
#define VIVANTE_3D_DEPTH_WRITE 0x0002
#define VIVANTE_3D_CULL_CW	   0x0004 /* drop triangles clockwise on screen (y down) */
#define VIVANTE_3D_CULL_CCW	   0x0008 /* drop counterclockwise ones */
#define VIVANTE_3D_FLAT		   0x0010 /* the last vertex's color for the triangle */
#define VIVANTE_3D_TEX_LINEAR  0x0020 /* bilinear, else nearest */
#define VIVANTE_3D_TEX_CLAMP   0x0040 /* clamp to edge, else repeat */
#define VIVANTE_3D_TEX_REPLACE 0x0080 /* texture color as is, else times the color */
#define VIVANTE_3D_FOG		   0x0100 /* mix toward fog_color by the vertex fog factor */
#define VIVANTE_3D_BLEND	   0x0200 /* blend_src / blend_dst */

/* depth_func: never, less, equal, lequal, greater, notequal, gequal, always */
/* blend factors: zero, one, src color, 1 - src color, src alpha,
 * 1 - src alpha, dst alpha, 1 - dst alpha, dst color, 1 - dst color,
 * src alpha saturate (0 .. 10) */

typedef struct _vivante_3d_draw_ {
	uint32_t target;	/* handle: A8R8G8B8 color buffer */
	uint32_t depth;		/* handle: depth buffer, the target's size, 32 bit (0: none) */
	uint32_t vertices;	/* handle: the vertex buffer */
	uint32_t texture;	/* handle: A8R8G8B8 texture (0: none) */
	uint32_t first;		/* first vertex */
	uint32_t count;		/* vertices, a multiple of 3 */
	uint16_t vp_x, vp_y, vp_w, vp_h;	/* viewport, target pixels, y down */
	uint16_t sc_x, sc_y, sc_w, sc_h;	/* scissor, the same */
	uint32_t flags;		/* VIVANTE_3D_* */
	uint8_t depth_func;
	uint8_t blend_src, blend_dst;
	uint8_t reserved0;
	uint32_t fog_color;	/* ARGB */
	uint32_t reserved[3];
} vivante_3d_draw_t;

#define VIVANTE_XY4(dx, dy, sx, sy)                                                                \
	((uint64_t)((dx) & 0xFFFF) | ((uint64_t)((dy) & 0xFFFF) << 16) |                               \
	 ((uint64_t)((sx) & 0xFFFF) << 32) | ((uint64_t)((sy) & 0xFFFF) << 48))
#define VIVANTE_WHC(w, h, color)                                                                   \
	((uint64_t)((w) & 0xFFFF) | ((uint64_t)((h) & 0xFFFF) << 16) | ((uint64_t)(color) << 32))

#endif
