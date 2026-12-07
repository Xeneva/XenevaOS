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

/** 
 * Triangles for applications on the GC7000UL (VIVANTE_IOC_3D_SUBMIT).
 *
 * Applications hand over draws that name mapped surfaces; gc_user.cpp
 * resolves those to GPU addresses (checking the pages, keeping the caches
 * out of the way) and this file builds the command stream. The shaders are
 * the kernel's own, a fixed set made once here:
 *
 *   vertex shader  a NOP: the inputs are the outputs. Vertices arrive
 *                  already transformed and lit (clip position t0, color
 *                  t1, texture coordinate and fog factor t2).
 *   pixel shaders  one per combination of texture (none, modulate,
 *                  replace) and fog: TEXLD, MUL, and for fog
 *                  c = fog + (c - fog) * f with the fog color a constant.
 *
 * Textures go through HALTI5 descriptors: 256 bytes in memory naming the
 * format, size, stride and level address, loaded by a descriptor slot
 * whose cached copy is invalidated before each draw. Each draw of a
 * submit gets its own descriptor.
 *
 * The self test draws through this same path: a textured quad (stride a
 * multiple of 64 bytes, then an odd one) and a culled triangle, which also
 * tells which way round the core counts "clockwise" (cull_swap).
 */

#include <aurora.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <Drivers/vivante_ioctl.h>
#include "gc_3d.h"

#define PS_VARIANTS 6 /* texture (none, modulate, replace) x fog */
#define CODE_PS(v)	(256 + (v) * 128)

static gc_buf_t code, descs;
static uint32_t ps_instrs[PS_VARIANTS];
static bool cull_swap;
static bool ready;

#define OP_TEXLD 0x18
#define SWZ_XYYY 0x54
#define SWZ_ZZZZ 0xAA

/* texld dst, tex0, src.xyyy (the encoding Mesa's test vectors show) */
AURORA_PRIVATE void texld(volatile uint32_t* c, uint32_t dst, uint32_t src) {
	c[0] = (WM_XYZW << 23) | (dst << 16) | 0x1000 | OP_TEXLD;
	c[1] = (SWZ_XYZW << 3) | 0x800 | (src << 12) | ((uint32_t)SWZ_XYYY << 22);
	c[2] = 0;
	c[3] = 0;
}

AURORA_PRIVATE void build_programs() {
	for (int i = 0; i < 1024; i++)
		code.va[i] = 0; /* the vertex shader at 0: one NOP */
	for (int v = 0; v < PS_VARIANTS; v++) {
		volatile uint32_t* c = code.va + CODE_PS(v) / 4;
		int tex = v / 2, fog = v % 2, n = 0;
		if (tex == 1) {
			texld(c + 4 * n++, 3, 2);
			inst(c + 4 * n++, OP_MUL, 1, WM_XYZW, T(1), T(3), NONE);
		} else if (tex == 2) {
			texld(c + 4 * n++, 1, 2);
		}
		if (fog) {
			isrc_t negfog = U(0);
			negfog.neg = true;
			isrc_t f = T(2);
			f.swiz = SWZ_ZZZZ;
			/* add uses source slots 0 and 2 */
			inst(c + 4 * n++, OP_ADD, 3, WM_X | WM_Y | WM_Z, T(1), NONE, negfog);
			inst(c + 4 * n++, OP_MAD, 1, WM_X | WM_Y | WM_Z, T(3), f, U(0));
		}
		ps_instrs[v] = n ? n : 1; /* none: the zeroed NOP */
	}
}

/* log2 in 8.8 fixed point, without floating point */
AURORA_PRIVATE uint32_t log2_88(uint32_t v) {
	if (!v)
		return 0;
	int i = 31;
	while (!(v & (1u << i)))
		i--;
	uint64_t y = ((uint64_t)v << 16) >> i; /* [1, 2) in 16.16 */
	uint32_t frac = 0;
	for (int b = 7; b >= 0; b--) {
		y = (y * y) >> 16;
		if (y >= (2u << 16)) {
			y >>= 1;
			frac |= 1u << b;
		}
	}
	return ((uint32_t)i << 8) | frac;
}

/* an A8R8G8B8 linear 2D texture descriptor */
AURORA_PRIVATE void
fill_desc(volatile uint32_t* d, uint32_t addr, uint32_t w, uint32_t h, uint32_t stride) {
	for (int i = 0; i < 64; i++)
		d[i] = 0;
	d[0x00 / 4] = addr;												/* LOD 0 */
	d[0x40 / 4] = (7u << 13) | 2u | (3u << 20);						/* A8R8G8B8, 2D, linear */
	d[0x44 / 4] = w | (h << 16);									/* SIZE */
	d[0x48 / 4] = stride;											/* LINEAR_STRIDE */
	d[0x4C / 4] = (0u << 8) | (1u << 12) | (2u << 16) | (3u << 20); /* swizzle RGBA, halign 4 */
	d[0x58 / 4] = 0x0C0C0C00;										/* ASTC0 (as Mesa leaves it) */
	d[0x68 / 4] = 0;												/* BASELOD 0, MAXLOD 0 */
	d[0x6C / 4] = 0x00030000;										/* CONFIG2 */
	d[0x74 / 4] = log2_88(w) | (log2_88(h) << 16);					/* LOG_SIZE_EXT */
	d[0x7C / 4] = stride * h;										/* SLICE */
	d[0x84 / 4] = 1;												/* 3D_CONFIG: depth 1 */
}

AURORA_PUBLIC bool gc_3dapi_init(gc_core_t* gc, gc_cmdbuf_t* cb) {
	(void)gc;
	(void)cb;
	if (!buf_alloc(&code, 1) || !buf_alloc(&descs, 2))
		return false;
	if (!gc_mmu_identity(code.phys, 1) || !gc_mmu_identity(descs.phys, 2))
		return false;
	build_programs();
	return true;
}

/* one draw's state and the draw */
AURORA_PUBLIC void gc_3d_emit_job(gc_cmdbuf_t* cb, const gc3d_job_t* j, uint32_t slot) {
	const vivante_3d_draw_t* d = &j->d;
	bool tex = j->tex != 0;
	int variant = (tex ? ((d->flags & VIVANTE_3D_TEX_REPLACE) ? 2 : 1) : 0) * 2 +
				  ((d->flags & VIVANTE_3D_FOG) ? 1 : 0);

	gc_cmd_state(cb, GL_FLUSH_CACHE, FLUSH_COLOR | FLUSH_DEPTH | FLUSH_TEXTURE);
	gc_cmd_state(cb, GL_FLUSH_CACHE, FLUSH_TEXTUREVS);
	stall(cb, SYNC_RA, SYNC_PE);
	gc_cmd_state(cb, GL_MULTI_SAMPLE_CONFIG, 0xF0);

	/* vertices: position @0, color @16, texture + fog @32, 48 bytes */
	for (int i = 0; i < 3; i++) {
		gc_cmd_state(cb, NFE_ATTRIB_CONFIG0(i), ATTRIB_TYPE_FLOAT | ATTRIB_START(16 * i));
		gc_cmd_state(cb, NFE_ATTRIB_SCALE(i), F_1);
		gc_cmd_state(cb,
					 NFE_ATTRIB_CONFIG1(i),
					 ATTRIB_END(16 * (i + 1)) | (i == 2 ? ATTRIB_NONCONSECUTIVE : 0));
	}
	gc_cmd_state(cb, NFE_STREAM_BASE(0), j->vb);
	gc_cmd_state(cb, NFE_STREAM_CONTROL(0), VIVANTE_3D_VERTEX_WORDS * 4);
	gc_cmd_state(cb, NFE_STREAM_DIVISOR(0), 0);

	gc_cmd_state(cb, VS_OUTPUT_COUNT, 3);
	gc_cmd_state(cb, VS_INPUT_COUNT, 3 | (1u << 8));
	gc_cmd_state(cb, VS_TEMP_REGISTER_CTRL, 3);
	gc_cmd_state(cb, VS_LOAD_BALANCING, 0x0F3F0321);

	/* viewport (y down: the scale is negative), depth 0..1 as it is */
	uint32_t vx = d->vp_x, vy = d->vp_y, vw = d->vp_w, vh = d->vp_h;
	state_fixp(cb, PA_VIEWPORT_SCALE_X, vw << 15);
	state_fixp(cb, PA_VIEWPORT_SCALE_Y, (uint32_t)(-(int32_t)(vh << 15)));
	gc_cmd_state(cb, PA_VIEWPORT_SCALE_Z, F_1);
	state_fixp(cb, PA_VIEWPORT_OFFSET_X, (2 * vx + vw) << 15);
	state_fixp(cb, PA_VIEWPORT_OFFSET_Y, (2 * vy + vh) << 15);
	gc_cmd_state(cb, PA_VIEWPORT_OFFSET_Z, F_0);
	gc_cmd_state(cb, PA_LINE_WIDTH, F_HALF);
	gc_cmd_state(cb, PA_POINT_SIZE, F_HALF);
	gc_cmd_state(cb, PA_SYSTEM_MODE, 0x11);
	gc_cmd_state(cb, PA_ATTRIBUTE_ELEMENTS, 2u << 8);
	uint32_t cull = 0;
	if (d->flags & VIVANTE_3D_CULL_CW)
		cull = cull_swap ? PA_CULL_CCW : PA_CULL_CW;
	else if (d->flags & VIVANTE_3D_CULL_CCW)
		cull = cull_swap ? PA_CULL_CW : PA_CULL_CCW;
	gc_cmd_state(
		cb, PA_CONFIG, ((d->flags & VIVANTE_3D_FLAT) ? 0 : PA_SHADE_SMOOTH) | PA_FILL_SOLID | cull);
	gc_cmd_state(cb, PA_WIDE_LINE_WIDTH0, F_HALF);
	gc_cmd_state(cb, PA_WIDE_LINE_WIDTH1, F_HALF);

	state_fixp(cb, SE_SCISSOR_LEFT, (uint32_t)d->sc_x << 16);
	state_fixp(cb, SE_SCISSOR_TOP, (uint32_t)d->sc_y << 16);
	state_fixp(cb, SE_SCISSOR_RIGHT, (((uint32_t)d->sc_x + d->sc_w) << 16) + 0x1119);
	state_fixp(cb, SE_SCISSOR_BOTTOM, (((uint32_t)d->sc_y + d->sc_h) << 16) + 0x1111);
	gc_cmd_state(cb, SE_DEPTH_SCALE, 0);
	gc_cmd_state(cb, SE_DEPTH_BIAS, 0);
	gc_cmd_state(cb, SE_CONFIG, 0);
	state_fixp(cb, SE_CLIP_RIGHT, (j->rt_w << 16) + 0xFFFF);
	state_fixp(cb, SE_CLIP_BOTTOM, (j->rt_h << 16) + 0xFFFF);

	gc_cmd_state(cb, RA_CONTROL, 1);
	gc_cmd_state(cb, RA_EARLY_DEPTH, 0x15000030);

	/* pixel shader: position + two varyings in (t1 color, t2 uv + fog) */
	gc_cmd_state(cb, PS_OUTPUT_REG, 1);
	gc_cmd_state(cb, PS_INPUT_COUNT, 3 | (31u << 8));
	gc_cmd_state(cb, PS_TEMP_REGISTER_CTRL, 4);
	gc_cmd_state(cb, PS_CONTROL, 0x2);
	gc_cmd_state(cb, PS_CONTROL_EXT, 0);
	gc_cmd_state(cb, PS_MSAA_CONFIG, 0x7706677F);

	/* depth */
	if (j->depth) {
		bool test = (d->flags & VIVANTE_3D_DEPTH_TEST) != 0;
		bool write = (d->flags & VIVANTE_3D_DEPTH_WRITE) != 0;
		gc_cmd_state(cb,
					 PE_DEPTH_CONFIG,
					 PE_DEPTH_FUNC(test ? d->depth_func : 7) | (write ? DEPTH_WRITE : 0) |
						 DEPTH_D24S8 | DEPTH_MODE_Z | DEPTH_UNK18 |
						 (!test && !write ? DEPTH_DISABLE_ZS : 0));
		gc_cmd_state(cb, PE_DEPTH_NORMALIZE, F_DEPTH24);
		gc_cmd_state(cb, PE_DEPTH_STRIDE, j->depth_stride);
	} else {
		gc_cmd_state(cb, PE_DEPTH_CONFIG, DEPTH_FUNC_ALWAYS | DEPTH_DISABLE_ZS);
		gc_cmd_state(cb, PE_DEPTH_NORMALIZE, 0);
		gc_cmd_state(cb, PE_DEPTH_STRIDE, 0);
	}
	gc_cmd_state(cb, PE_DEPTH_NEAR, F_0);
	gc_cmd_state(cb, PE_DEPTH_FAR, F_1);
	gc_cmd_state(cb, PE_STENCIL_OP, 0);
	gc_cmd_state(cb, PE_STENCIL_CONFIG, 0);
	gc_cmd_state(cb, PE_ALPHA_OP, 0);
	gc_cmd_state(cb, PE_ALPHA_BLEND_COLOR, 0);
	bool blend = (d->flags & VIVANTE_3D_BLEND) != 0;
	uint32_t bs = d->blend_src & 0xF, bd = d->blend_dst & 0xF;
	gc_cmd_state(cb,
				 PE_ALPHA_CONFIG,
				 blend ? (PE_ALPHA_BLEND_ENABLE | (bs << 4) | (bd << 8) | (bs << 20) | (bd << 24))
					   : 0);
	gc_cmd_state(
		cb, PE_COLOR_FORMAT, PE_FORMAT_A8R8G8B8 | PE_COMPONENTS_ALL | (blend ? 0 : PE_OVERWRITE));
	gc_cmd_state(cb, PE_COLOR_STRIDE, j->rt_stride);
	gc_cmd_state(cb, PE_HDEPTH_CONTROL, 0);
	gc_cmd_state(cb, PE_PIPE_COLOR_ADDR(0), j->rt);
	gc_cmd_state(cb, PE_PIPE_COLOR_ADDR(1), 0);
	gc_cmd_state(cb, PE_PIPE_DEPTH_ADDR(0), j->depth);
	gc_cmd_state(cb, PE_PIPE_DEPTH_ADDR(1), 0);
	gc_cmd_state(cb, PE_STENCIL_CONFIG_EXT, 0);
	gc_cmd_state(cb, PE_LOGIC_OP, LOGIC_OP_COPY | 0x000E4000 | (1u << 8));
	gc_cmd_state(cb, PE_DITHER(0), 0xFFFFFFFF);
	gc_cmd_state(cb, PE_DITHER(1), 0xFFFFFFFF);
	gc_cmd_state(cb, PE_STENCIL_CONFIG_EXT2, 0);
	gc_cmd_state(cb, PE_MEM_CONFIG, 0);
	gc_cmd_state(cb, TS_MEM_CONFIG, 0);
	gc_cmd_state(cb, TS_COLOR_STATUS_BASE, 0);
	gc_cmd_state(cb, TS_DEPTH_STATUS_BASE, 0);

	gc_cmd_state(cb, GL_VARYING_TOTAL_COMP, 8);

	gc_cmd_state(cb, FE_HALTI5_ID_CONFIG, 0);
	gc_cmd_state(cb, VS_HALTI5_OUTPUT_COUNT, 3 | (24u << 8));
	gc_cmd_state(cb, VS_VERTEX_CACHE_CONFIG, 0x00F08005);
	for (int i = 0; i < 8; i++)
		gc_cmd_state(cb, VS_HALTI5_OUTPUT(i), i == 0 ? 0x00020100 : 0); /* t0, t1, t2 */
	for (int i = 0; i < 8; i++)
		gc_cmd_state(cb, VS_HALTI5_INPUT(i), i == 0 ? 0x00020100 : 0);
	gc_cmd_state(cb, PA_VARYING_NUM_COMP(0), 0x44); /* two varyings of four */
	gc_cmd_state(cb, PA_VARYING_NUM_COMP(1), 0);
	gc_cmd_state(cb, PA_VS_OUTPUT_COUNT, 3);
	gc_cmd_state(cb, PS_VARYING_NUM_COMP(0), 0x44);
	gc_cmd_state(cb, PS_VARYING_NUM_COMP(1), 0);
	gc_cmd_state(cb, GL_HALTI5_SH_SPECIALS, 0x7F7F7F00);
	gc_cmd_state(cb, GL_HALTI5_SHADER_ATTR(0), 0);

	/* texture: descriptor for this draw's slot, sampler 0 */
	if (tex) {
		volatile uint32_t* desc = descs.va + slot * 64;
		fill_desc(desc, j->tex, j->tex_w, j->tex_h, j->tex_stride);
		uint32_t wrap = (d->flags & VIVANTE_3D_TEX_CLAMP) ? 2 : 0;
		uint32_t filt = (d->flags & VIVANTE_3D_TEX_LINEAR) ? 2 : 1;
		gc_cmd_state(cb, TEX_CTRL(0), 0x40);
		gc_cmd_state(cb,
					 NTE_SAMP_CTRL0(0),
					 wrap | (wrap << 3) | (wrap << 6) | (filt << 9) | (filt << 13) | 0x00200000);
		gc_cmd_state(cb, NTE_SAMP_CTRL1(0), 0x2);
		gc_cmd_state(cb, NTE_SAMP_LOD_MINMAX(0), 0);
		gc_cmd_state(cb, NTE_SAMP_LOD_BIAS(0), 0);
		gc_cmd_state(cb, NTE_SAMP_ANISOTROPY(0), 0);
		gc_cmd_state(cb, NTE_DESC_ADDR(0), (uint32_t)descs.phys + slot * 256);
		gc_cmd_state(cb, NTE_DESC_INVALIDATE, 0x20000000);
	}

	gc_cmd_wait_idle(cb);

	gc_cmd_state(cb, VS_NEWRANGE_LOW, 0);
	gc_cmd_state(cb, VS_HALTI5_RANGE_HIGH, 1);
	gc_cmd_state(cb, VS_INST_ADDR, (uint32_t)code.phys);
	gc_cmd_state(cb, SH_CONFIG, 2);
	gc_cmd_state(cb, SH_ICACHE_CONTROL, 1);
	gc_cmd_state(cb, VS_ICACHE_COUNT, 0);
	gc_cmd_state(cb, PS_NEWRANGE_LOW, 0);
	gc_cmd_state(cb, PS_HALTI5_RANGE_HIGH, ps_instrs[variant]);
	gc_cmd_state(cb, PS_INST_ADDR, (uint32_t)code.phys + CODE_PS(variant));
	gc_cmd_state(cb, SH_CONFIG, 2);
	gc_cmd_state(cb, SH_ICACHE_CONTROL, 1);
	gc_cmd_state(cb, PS_ICACHE_COUNT, ps_instrs[variant] - 1);
	gc_cmd_state(cb, VS_UNIFORM_BASE, 0);
	gc_cmd_state(cb, PS_UNIFORM_BASE, 0);
	uint32_t fc = d->fog_color;
	/* 0..255 to 0..1 without floating point: 255 entries would do, but
	 * only the fog color needs it: c / 255 as IEEE bits */
	uint32_t fog[4];
	for (int i = 0; i < 4; i++) {
		uint32_t ch = (fc >> (i == 0 ? 16 : i == 1 ? 8 : i == 2 ? 0 : 24)) & 0xFF;
		fog[i] = gc_unorm8_to_float(ch);
	}
	states(cb, SH_HALTI5_UNIFORMS, fog, 4);
	gc_cmd_state(cb, VS_ICACHE_PREFETCH, 0);
	gc_cmd_state(cb, PS_ICACHE_PREFETCH, 0);
	stall(cb, SYNC_RA, SYNC_PE);

	gc_cmd_align(cb);
	gc_cmd_emit(cb, CMD_DRAW_INSTANCED | (PRIMITIVE_TRIANGLES << 16) | 1);
	gc_cmd_emit(cb, d->count & 0xFFFFFF);
	gc_cmd_emit(cb, d->first);
	gc_cmd_emit(cb, 0);
}

/* n / 255 as an IEEE single, exact enough for colors, integer only */
AURORA_PUBLIC uint32_t gc_unorm8_to_float(uint32_t n) {
	if (!n)
		return 0;
	if (n >= 255)
		return F_1;
	/* mantissa of n / 255 in [2^-8, 1): normalise n << 24 / 255 */
	uint64_t q = ((uint64_t)n << 32) / 255; /* n/255 in 0.32 fixed */
	int e = 0;
	while (!(q & (1ull << 31))) {
		q <<= 1;
		e++;
	}
	/* q in [2^31, 2^32): value = q / 2^32 * 2^-e, exponent -1 - e */
	uint32_t mant = (uint32_t)((q >> 8) & 0x7FFFFF);
	uint32_t exp = (uint32_t)(127 - 1 - e);
	return (exp << 23) | mant;
}

AURORA_PUBLIC void gc_3d_stream_begin(gc_cmdbuf_t* cb) {
	gc_cmd_reset(cb);
	gc_cmd_pipe(cb, GC_PIPE_3D);
	gc_mmu_flush(cb);
	reset_state(cb);
}

AURORA_PUBLIC void gc_3d_stream_end(gc_cmdbuf_t* cb) {
	gc_cmd_state(cb, GL_FLUSH_CACHE, FLUSH_COLOR | FLUSH_DEPTH);
	gc_cmd_wait_idle(cb);
	gc_cmd_end(cb);
}

AURORA_PUBLIC bool gc_3d_ready() {
	return ready;
}

/* ---- self test: textures and culling through this path ---- */

#define TEX_GVA 0xC0800000u

AURORA_PRIVATE uint32_t quadrant(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
	static const uint32_t c[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu};
	return c[(x >= (w + 1) / 2 ? 1 : 0) + (y >= (h + 1) / 2 ? 2 : 0)];
}

AURORA_PRIVATE void
put_vertex(volatile uint32_t* v, uint32_t x, uint32_t y, uint32_t u, uint32_t t) {
	uint32_t vtx[12] = {x, y, F_0, F_1, F_1, F_1, F_1, F_1, u, t, F_1, F_0};
	for (int i = 0; i < 12; i++)
		v[i] = vtx[i];
}

#define F_N1 0xBF800000u

AURORA_PRIVATE bool run_jobs(gc_core_t* gc, gc_cmdbuf_t* cb, const gc3d_job_t* jobs, uint32_t n) {
	gc_3d_stream_begin(cb);
	for (uint32_t i = 0; i < n; i++)
		gc_3d_emit_job(cb, &jobs[i], i);
	gc_3d_stream_end(cb);
	bool ok = gc_run(gc, cb, 200);
	if (!ok)
		UARTDebugOut("[vivante]: 3D core: texture test: the stream did not finish (stream at "
					 "%x, %d bytes) \r\n",
					 (uint64_t)cb->phys,
					 (int)cb->pos);
	return gc_mmu_check_secure(gc) && ok;
}

/* a quad with a w x h quadrant texture of the given stride */
AURORA_PRIVATE bool tex_test(gc_core_t* gc,
							 gc_cmdbuf_t* cb,
							 gc_buf_t* rt,
							 uint32_t rt_gva,
							 gc_buf_t* tx,
							 gc_buf_t* vb,
							 uint32_t w,
							 uint32_t h,
							 uint32_t stride) {
	for (int i = 0; i < 64 * 64; i++)
		rt->va[i] = 0;
	for (uint32_t y = 0; y < h; y++)
		for (uint32_t x = 0; x < stride / 4; x++)
			tx->va[y * (stride / 4) + x] = x < w ? quadrant(x, y, w, h) : 0xFF123456u;
	/* top-left (NDC -1, +1) has uv (0, 0) */
	put_vertex(vb->va + 0, F_N1, F_1, F_0, F_0);
	put_vertex(vb->va + 12, F_1, F_1, F_1, F_0);
	put_vertex(vb->va + 24, F_N1, F_N1, F_0, F_1);
	put_vertex(vb->va + 36, F_1, F_1, F_1, F_0);
	put_vertex(vb->va + 48, F_1, F_N1, F_1, F_1);
	put_vertex(vb->va + 60, F_N1, F_N1, F_0, F_1);

	gc3d_job_t j = {};
	j.rt = rt_gva;
	j.rt_stride = 256;
	j.rt_w = j.rt_h = 64;
	j.vb = (uint32_t)vb->phys;
	j.tex = TEX_GVA;
	j.tex_w = w;
	j.tex_h = h;
	j.tex_stride = stride;
	j.d.first = 0;
	j.d.count = 6;
	j.d.vp_w = j.d.vp_h = j.d.sc_w = j.d.sc_h = 64;
	j.d.flags = VIVANTE_3D_TEX_REPLACE | VIVANTE_3D_TEX_CLAMP;
	if (!run_jobs(gc, cb, &j, 1))
		return false;
	/* the centers of the four quadrants */
	static const uint32_t at[4][2] = {{16, 16}, {48, 16}, {16, 48}, {48, 48}};
	static const uint32_t want[4] = {0xFFFF0000u, 0xFF00FF00u, 0xFF0000FFu, 0xFFFFFFFFu};
	bool ok = true;
	for (int k = 0; k < 4; k++) {
		uint32_t p = rt->va[at[k][1] * 64 + at[k][0]];
		if (p != want[k]) {
			UARTDebugOut("[vivante]: 3D core: texture %dx%d stride %d: at (%d,%d) %x, want %x \r\n",
						 (int)w,
						 (int)h,
						 (int)stride,
						 (int)at[k][0],
						 (int)at[k][1],
						 (uint64_t)p,
						 (uint64_t)want[k]);
			ok = false;
		}
	}
	return ok;
}

/* a triangle clockwise on screen with VIVANTE_3D_CULL_CW: dropped? */
AURORA_PRIVATE bool cull_test(
	gc_core_t* gc, gc_cmdbuf_t* cb, gc_buf_t* rt, uint32_t rt_gva, gc_buf_t* vb, bool* dropped) {
	for (int i = 0; i < 64 * 64; i++)
		rt->va[i] = 0;
	/* screen (y down): top-left, top-right, bottom-left -> clockwise */
	put_vertex(vb->va + 0, F_N1, F_1, F_0, F_0);
	put_vertex(vb->va + 12, F_1, F_1, F_0, F_0);
	put_vertex(vb->va + 24, F_N1, F_N1, F_0, F_0);
	gc3d_job_t j = {};
	j.rt = rt_gva;
	j.rt_stride = 256;
	j.rt_w = j.rt_h = 64;
	j.vb = (uint32_t)vb->phys;
	j.d.count = 3;
	j.d.vp_w = j.d.vp_h = j.d.sc_w = j.d.sc_h = 64;
	j.d.flags = VIVANTE_3D_CULL_CW;
	if (!run_jobs(gc, cb, &j, 1))
		return false;
	*dropped = rt->va[8 * 64 + 8] == 0;
	return true;
}

AURORA_PUBLIC bool
gc_3dapi_selftest(gc_core_t* gc, gc_cmdbuf_t* cb, gc_buf_t* rt, uint32_t rt_gva) {
	gc_buf_t tx, vb;
	if (!gc_3dapi_init(gc, cb) || !buf_alloc(&tx, 1) || !buf_alloc(&vb, 1) ||
		!gc_mmu_identity(vb.phys, 1)) {
		UARTDebugOut("[vivante]: 3D core: no memory for the texture test \r\n");
		return false;
	}
	if (!gc_mmu_set(TEX_GVA, tx.phys, false))
		return false;

	bool aligned = tex_test(gc, cb, rt, rt_gva, &tx, &vb, 16, 16, 64);
	bool odd = aligned && tex_test(gc, cb, rt, rt_gva, &tx, &vb, 13, 13, 52);
	UARTDebugOut("[vivante]: 3D core: texture test %s (rows of 64 bytes %s, of 52 bytes %s) \r\n",
				 aligned ? "passed" : "FAILED",
				 aligned ? "sample" : "do not",
				 odd ? "sample too" : "do not");
	if (!aligned)
		return false;
	bool dropped = false;
	if (!cull_test(gc, cb, rt, rt_gva, &vb, &dropped))
		return false;
	/* if 'clockwise' did not drop a clockwise triangle the core counts the
	 * other way round (its y axis up) */
	cull_swap = !dropped;
	UARTDebugOut("[vivante]: 3D core: culling works, the core's clockwise is %s \r\n",
				 dropped ? "the screen's" : "the screen's counterclockwise");
	if (!odd)
		UARTDebugOut("[vivante]: 3D core: textures need rows of 64 bytes (applications pad) \r\n");
	ready = true;
	return true;
}
