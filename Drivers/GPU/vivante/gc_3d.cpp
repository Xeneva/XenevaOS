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
 * The GC7000UL's 3D pipeline, first light: one triangle.
 *
 * This core (r6204) is HALTI5: shaders run from memory through the
 * instruction cache, vertices come through the "new front end" (NFE)
 * streams and attribute configs, and the pixel engine can write a linear
 * render target (LinearPE), so no tiling and no resolve are needed yet. It
 * has no BLT engine (the RS engine does clears and copies; not used here).
 *
 * Three self tests, each building on the one before (gc_3d_bringup):
 *
 *   1. a triangle with shaders that are a single NOP, MMU off: the vertex
 *      inputs land in t0 (position) and t1 (color) and are the outputs as
 *      they are, the pixel shader's color output is t1. Only the fixed
 *      pipeline has to be right.
 *   2. the same triangle with the MMU on -- the 2D core's page tables,
 *      shared -- and the render target seen at a GPU address other than
 *      its physical one, so a translation that does not happen shows.
 *   3. real shaders: a vertex shader transforming by a 4x4 matrix from
 *      uniforms (four DP4), a pixel shader multiplying by a uniform tint
 *      (MUL), and a depth buffer: a near triangle drawn first must hide
 *      the far one drawn over it.
 *
 * The state written is what a GL driver sets for this draw on a HALTI5
 * core, worked out from Mesa's etnaviv driver (state emission order and
 * values) and the rnndb register database, not copied from them. The
 * 3D core's MMU stays off: every address is physical, below 2 GiB.
 */

#include <aurora.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <Drivers/vivante_ioctl.h>
#include "vivante.h"

#include "gc_3d.h"

/* the test: a 64 x 64 linear A8R8G8B8 target */
#define RT_W	  64
#define RT_H	  64
#define RT_PAGES  ((RT_W * RT_H * 4 + PAGE_SIZE - 1) / PAGE_SIZE)
#define RT_CLEAR  0x00000000u
#define TRI_COLOR 0xFF00FF00u /* green, from the vertex colors (0, 1, 0, 1) */

AURORA_PUBLIC bool buf_alloc(gc_buf_t* b, uint32_t pages) {
	b->phys = AuPmmngrAllocPages(pages, 1, GC_DMA_LIMIT, AURORA_PAGE_KERNEL);
	if (b->phys == PMM_INVALID_PHYS)
		return false;
	b->va = (volatile uint32_t*)AuMapMMIO(b->phys, pages);
	return b->va != 0;
}

/* a state whose value is 16.16 fixed point, converted by the front end */
AURORA_PUBLIC void state_fixp(gc_cmdbuf_t* cb, uint32_t reg, uint32_t value) {
	gc_cmd_align(cb);
	gc_cmd_emit(cb, GC_CMD_LOAD_STATE | LOAD_STATE_FIXP | (1u << 16) | ((reg >> 2) & 0xFFFF));
	gc_cmd_emit(cb, value);
}

/* 'to' waits for 'from' to have finished everything before (semaphore
 * and stall token, as for units other than the front end) */
AURORA_PUBLIC void stall(gc_cmdbuf_t* cb, uint32_t from, uint32_t to) {
	uint32_t token = from | (to << 8);
	gc_cmd_state(cb, GL_SEMAPHORE_TOKEN, token);
	gc_cmd_state(cb, GL_STALL_TOKEN, token);
}

/* states every 3D context starts from (what a GL driver resets to) */
AURORA_PUBLIC void reset_state(gc_cmdbuf_t* cb) {
	gc_cmd_state(cb, GL_API_MODE, 0); /* OpenGL */
	gc_cmd_state(cb, PA_W_CLIP_LIMIT, 0x34000001);
	gc_cmd_state(cb, PA_FLAGS, 0);
	gc_cmd_state(cb, PA_VIEWPORT_UNK00A80, 0x38A01404);
	gc_cmd_state(cb, PA_VIEWPORT_UNK00A84, F_8192);
	gc_cmd_state(cb, PA_ZFARCLIPPING, 0);
	gc_cmd_state(cb, RA_HDEPTH_CONTROL, 0x00007000);
	gc_cmd_state(cb, PS_CONTROL_EXT, 0);
	gc_cmd_state(cb, VS_HALTI1_UNK00884, 0x00000808);
	gc_cmd_state(cb, RA_UNK00E0C, 0);
	gc_cmd_state(cb, PS_HALTI3_UNK0103C, 0x76543210);
	gc_cmd_state(cb, NTE_DESCRIPTOR_CONTROL, 1);
	gc_cmd_state(cb, FE_HALTI5_UNK007D8, 2);
	gc_cmd_state(cb, PS_SAMPLER_BASE, 0);
	gc_cmd_state(cb, SH_CONFIG, 2); /* round to nearest even */
	gc_cmd_state(cb, GL_BUG_FIXES, 0x6);
	gc_cmd_state(cb, NTE_DESCRIPTOR_FLUSH, 0);
	gc_cmd_state(cb, GL_FLUSH_CACHE, FLUSH_DESCRIPTOR);
	gc_cmd_state(cb, VS_ICACHE_INVALIDATE, 0x1F);
	/* every attribute slot written once: none stays enabled from reset */
	for (int i = 0; i < 32; i++)
		gc_cmd_state(cb, NFE_ATTRIB_CONFIG0(i), 0);
}

/** 
 *========================================================================
 * ---- shader instructions ----
 *
 * 128 bit Vivante instructions, field positions from Mesa's ISA
 * description (src/etnaviv/isa/etnaviv.xml), checked against its
 * disassembler test vectors (mul, dp4, mov from a uniform):
 *
 *   opcode 0-5 (bit 6 at 80), DST_USE 12, dst amode 13-15, reg 16-22,
 *   write mask 23-26, PMODE 34 (set), then three sources at 43 / 70 / 99:
 *   USE, REG (9 bits), SWIZ (8 bits, after one gap bit), NEG, ABS,
 *   AMODE (3), RGROUP (3) -- see src_at() for the exact offsets.
 */

const isrc_t NONE = {false, 0, 0, 0, false};

isrc_t T(uint32_t reg) {
	isrc_t s = {true, reg, SWZ_XYZW, RG_TEMP, false};
	return s;
}

isrc_t U(uint32_t reg) {
	isrc_t s = {true, reg, SWZ_XYZW, RG_UNIFORM, false};
	return s;
}

void bits(uint32_t* w, uint32_t pos, uint32_t len, uint32_t value) {
	for (uint32_t i = 0; i < len; i++, pos++)
		if (value & (1u << i))
			w[pos / 32] |= 1u << (pos % 32);
}

/* source slot n: USE, REG, SWIZ, NEG, ABS, AMODE, RGROUP */
AURORA_PRIVATE void src_at(uint32_t* w, int n, const isrc_t* s) {
	static const uint32_t use[3] = {43, 70, 99};
	static const uint32_t reg[3] = {44, 71, 100};
	static const uint32_t swz[3] = {54, 81, 110};
	static const uint32_t grp[3] = {67, 96, 124};
	static const uint32_t neg[3] = {62, 89, 118};
	if (!s->use)
		return;
	bits(w, neg[n], 1, s->neg ? 1 : 0);
	bits(w, use[n], 1, 1);
	bits(w, reg[n], 9, s->reg);
	bits(w, swz[n], 8, s->swiz);
	bits(w, grp[n], 3, s->rgroup);
}

/* one ALU instruction into code (4 words) */
void inst(volatile uint32_t* code,
		  uint32_t op,
		  uint32_t dst,
		  uint32_t mask,
		  isrc_t s0,
		  isrc_t s1,
		  isrc_t s2) {
	uint32_t w[4] = {0, 0, 0, 0};
	bits(w, 0, 6, op & 0x3F);
	bits(w, 80, 1, op >> 6);
	bits(w, 12, 1, 1);
	bits(w, 16, 7, dst);
	bits(w, 23, 4, mask);
	bits(w, 34, 1, 1);
	src_at(w, 0, &s0);
	src_at(w, 1, &s1);
	src_at(w, 2, &s2);
	for (int i = 0; i < 4; i++)
		code[i] = w[i];
}

/* the encoder against Mesa's test vectors: a wrong field shows here,
 * not as a hung shader */
AURORA_PRIVATE bool encoder_ok() {
	static const uint32_t mul[4] = {0x00801003, 0x00001804, 0x00000040, 0x00000000};
	static const uint32_t dp4[4] = {0x00801006, 0x39001804, 0x01c800c0, 0x00000000};
	static const uint32_t movu[4] = {0x07011009, 0x00000004, 0x00000000, 0x20390018};
	uint32_t a[4], b[4], c[4];
	isrc_t x = T(1);
	x.swiz = 0x00; /* .xxxx */
	isrc_t x0 = T(0);
	x0.swiz = 0x00;
	inst(a, OP_MUL, 0, WM_X, x, x0, NONE);
	inst(b, OP_DP4, 0, WM_X, T(1), T(1), NONE);
	inst(c, OP_MOV, 1, WM_Y | WM_Z | WM_W, NONE, NONE, U(1));
	for (int i = 0; i < 4; i++)
		if (a[i] != mul[i] || b[i] != dp4[i] || c[i] != movu[i])
			return false;
	return true;
}

/* ---- one draw, described ---- */

typedef struct {
	uint32_t rt, vb, depth; /* GPU addresses (depth 0: none) */
	uint32_t vs, ps;		/* shader code */
	uint32_t vs_instrs, ps_instrs;
	uint32_t vs_temps, ps_temps;
	uint32_t vs_pos_reg;		 /* temp the vertex shader leaves the position in */
	const uint32_t* vs_uniforms; /* vec4s, as float bits */
	uint32_t vs_vec4s;
	const uint32_t* ps_uniforms;
	uint32_t ps_vec4s;
	uint32_t vertices;
	bool mmu; /* flush the TLB first */
} draw_t;

/* several consecutive states in one LOAD_STATE */
AURORA_PUBLIC void states(gc_cmdbuf_t* cb, uint32_t reg, const uint32_t* v, uint32_t count) {
	gc_cmd_align(cb);
	gc_cmd_emit(cb, GC_CMD_LOAD_STATE | ((count & 0x3FF) << 16) | ((reg >> 2) & 0xFFFF));
	for (uint32_t i = 0; i < count; i++)
		gc_cmd_emit(cb, v[i]);
}

/* the draw's state: target, vertices, fixed function, shaders */
AURORA_PRIVATE void draw_state(gc_cmdbuf_t* cb, const draw_t* d) {
	gc_cmd_state(cb, GL_FLUSH_CACHE, FLUSH_COLOR | FLUSH_DEPTH);
	stall(cb, SYNC_RA, SYNC_PE);

	/* no multisampling, every sample enabled */
	gc_cmd_state(cb, GL_MULTI_SAMPLE_CONFIG, 0xF0);

	/* vertex elements: position (float4 at 0), color (float4 at 16) */
	gc_cmd_state(cb, NFE_ATTRIB_CONFIG0(0), ATTRIB_TYPE_FLOAT | ATTRIB_START(0));
	gc_cmd_state(cb, NFE_ATTRIB_CONFIG0(1), ATTRIB_TYPE_FLOAT | ATTRIB_START(16));
	gc_cmd_state(cb, NFE_ATTRIB_SCALE(0), F_1);
	gc_cmd_state(cb, NFE_ATTRIB_SCALE(1), F_1);
	gc_cmd_state(cb, NFE_ATTRIB_CONFIG1(0), ATTRIB_END(16));
	gc_cmd_state(cb, NFE_ATTRIB_CONFIG1(1), ATTRIB_NONCONSECUTIVE | ATTRIB_END(32));
	gc_cmd_state(cb, NFE_STREAM_BASE(0), d->vb);
	gc_cmd_state(cb, NFE_STREAM_CONTROL(0), 32);
	gc_cmd_state(cb, NFE_STREAM_DIVISOR(0), 0);

	/* vertex shader: two inputs (t0, t1), outputs position and one varying */
	gc_cmd_state(cb, VS_OUTPUT_COUNT, 2);
	gc_cmd_state(cb, VS_INPUT_COUNT, 2 | (1u << 8));
	gc_cmd_state(cb, VS_TEMP_REGISTER_CTRL, d->vs_temps);
	gc_cmd_state(cb, VS_LOAD_BALANCING, 0x0F3F0241);

	/* viewport: NDC to the 64 x 64 target, depth 0..1 as it is */
	state_fixp(cb, PA_VIEWPORT_SCALE_X, (RT_W / 2) << 16);
	state_fixp(cb, PA_VIEWPORT_SCALE_Y, (RT_H / 2) << 16);
	gc_cmd_state(cb, PA_VIEWPORT_SCALE_Z, F_1);
	state_fixp(cb, PA_VIEWPORT_OFFSET_X, (RT_W / 2) << 16);
	state_fixp(cb, PA_VIEWPORT_OFFSET_Y, (RT_H / 2) << 16);
	gc_cmd_state(cb, PA_VIEWPORT_OFFSET_Z, F_0);
	gc_cmd_state(cb, PA_LINE_WIDTH, F_HALF);
	gc_cmd_state(cb, PA_POINT_SIZE, F_HALF);
	gc_cmd_state(cb, PA_SYSTEM_MODE, 0x11); /* last vertex provokes, half pixel centers */
	gc_cmd_state(cb, PA_ATTRIBUTE_ELEMENTS, 1u << 8);
	gc_cmd_state(cb, PA_CONFIG, PA_SHADE_SMOOTH | PA_FILL_SOLID);
	gc_cmd_state(cb, PA_WIDE_LINE_WIDTH0, F_HALF);
	gc_cmd_state(cb, PA_WIDE_LINE_WIDTH1, F_HALF);

	/* scissor and clip: the whole target */
	state_fixp(cb, SE_SCISSOR_LEFT, 0);
	state_fixp(cb, SE_SCISSOR_TOP, 0);
	state_fixp(cb, SE_SCISSOR_RIGHT, (RT_W << 16) + 0x1119);
	state_fixp(cb, SE_SCISSOR_BOTTOM, (RT_H << 16) + 0x1111);
	gc_cmd_state(cb, SE_DEPTH_SCALE, 0);
	gc_cmd_state(cb, SE_DEPTH_BIAS, 0);
	gc_cmd_state(cb, SE_CONFIG, 0);
	state_fixp(cb, SE_CLIP_RIGHT, (RT_W << 16) + 0xFFFF);
	state_fixp(cb, SE_CLIP_BOTTOM, (RT_H << 16) + 0xFFFF);

	gc_cmd_state(cb, RA_CONTROL, 1);
	/* the target is linear: depth (when on) is tested late, not early */
	gc_cmd_state(cb, RA_EARLY_DEPTH, 0x15000030);

	/* pixel shader: position + one varying in, color out of t1 */
	gc_cmd_state(cb, PS_OUTPUT_REG, 1);
	gc_cmd_state(cb, PS_INPUT_COUNT, 2 | (31u << 8));
	gc_cmd_state(cb, PS_TEMP_REGISTER_CTRL, d->ps_temps);
	gc_cmd_state(cb, PS_CONTROL, 0x2); /* saturate RT0 (unorm), one target */
	gc_cmd_state(cb, PS_CONTROL_EXT, 0);
	gc_cmd_state(cb, PS_MSAA_CONFIG, 0x7706677F);

	/* pixel engine: no stencil, alpha test or blending; A8R8G8B8 linear
	 * target written whole; depth D24S8 (tiled) when there is one */
	if (d->depth) {
		gc_cmd_state(cb,
					 PE_DEPTH_CONFIG,
					 DEPTH_FUNC_LESS | DEPTH_WRITE | DEPTH_D24S8 | DEPTH_MODE_Z | DEPTH_UNK18);
		gc_cmd_state(cb, PE_DEPTH_NORMALIZE, F_DEPTH24);
		gc_cmd_state(cb, PE_DEPTH_STRIDE, RT_W * 4);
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
	gc_cmd_state(cb, PE_ALPHA_CONFIG, 0);
	gc_cmd_state(cb, PE_COLOR_FORMAT, PE_FORMAT_A8R8G8B8 | PE_COMPONENTS_ALL | PE_OVERWRITE);
	gc_cmd_state(cb, PE_COLOR_STRIDE, RT_W * 4);
	gc_cmd_state(cb, PE_HDEPTH_CONTROL, 0);
	gc_cmd_state(cb, PE_PIPE_COLOR_ADDR(0), d->rt);
	gc_cmd_state(cb, PE_PIPE_COLOR_ADDR(1), 0);
	gc_cmd_state(cb, PE_PIPE_DEPTH_ADDR(0), d->depth);
	gc_cmd_state(cb, PE_PIPE_DEPTH_ADDR(1), 0);
	gc_cmd_state(cb, PE_STENCIL_CONFIG_EXT, 0);
	/* copy, single buffer (linear target) */
	gc_cmd_state(cb, PE_LOGIC_OP, LOGIC_OP_COPY | 0x000E4000 | (1u << 8));
	gc_cmd_state(cb, PE_DITHER(0), 0xFFFFFFFF);
	gc_cmd_state(cb, PE_DITHER(1), 0xFFFFFFFF);
	gc_cmd_state(cb, PE_STENCIL_CONFIG_EXT2, 0);
	gc_cmd_state(cb, PE_MEM_CONFIG, 0);
	/* no tile status */
	gc_cmd_state(cb, TS_MEM_CONFIG, 0);
	gc_cmd_state(cb, TS_COLOR_STATUS_BASE, 0);
	gc_cmd_state(cb, TS_DEPTH_STATUS_BASE, 0);

	/* varyings: one, four smooth components */
	gc_cmd_state(cb, GL_VARYING_TOTAL_COMP, 4);

	/* HALTI5: vertex cache and output buffer, input/output mappings */
	gc_cmd_state(cb, FE_HALTI5_ID_CONFIG, 0);
	gc_cmd_state(cb, VS_HALTI5_OUTPUT_COUNT, 2 | (16u << 8));
	gc_cmd_state(cb, VS_VERTEX_CACHE_CONFIG, 0x01008005);
	for (int i = 0; i < 8; i++)
		gc_cmd_state(cb, VS_HALTI5_OUTPUT(i), i == 0 ? (d->vs_pos_reg | (1u << 8)) : 0);
	for (int i = 0; i < 8; i++)
		gc_cmd_state(cb, VS_HALTI5_INPUT(i), i == 0 ? 0x00000100 : 0); /* inputs to t0, t1 */
	gc_cmd_state(cb, PA_VARYING_NUM_COMP(0), 4);
	gc_cmd_state(cb, PA_VARYING_NUM_COMP(1), 0);
	gc_cmd_state(cb, PA_VS_OUTPUT_COUNT, 2);
	gc_cmd_state(cb, PS_VARYING_NUM_COMP(0), 4);
	gc_cmd_state(cb, PS_VARYING_NUM_COMP(1), 0);
	gc_cmd_state(cb, GL_HALTI5_SH_SPECIALS, 0x7F7F7F00); /* no point size, no point coord */
	gc_cmd_state(cb, GL_HALTI5_SHADER_ATTR(0), 0);		 /* smooth */

	/* new shader state is not self-synchronising: the front end waits */
	gc_cmd_wait_idle(cb);

	/* shaders through the instruction cache */
	gc_cmd_state(cb, VS_NEWRANGE_LOW, 0);
	gc_cmd_state(cb, VS_HALTI5_RANGE_HIGH, d->vs_instrs);
	gc_cmd_state(cb, VS_INST_ADDR, d->vs);
	gc_cmd_state(cb, SH_CONFIG, 2);
	gc_cmd_state(cb, SH_ICACHE_CONTROL, 1);
	gc_cmd_state(cb, VS_ICACHE_COUNT, d->vs_instrs - 1);
	gc_cmd_state(cb, PS_NEWRANGE_LOW, 0);
	gc_cmd_state(cb, PS_HALTI5_RANGE_HIGH, d->ps_instrs);
	gc_cmd_state(cb, PS_INST_ADDR, d->ps);
	gc_cmd_state(cb, SH_CONFIG, 2);
	gc_cmd_state(cb, SH_ICACHE_CONTROL, 1);
	gc_cmd_state(cb, PS_ICACHE_COUNT, d->ps_instrs - 1);
	/* constants: the vertex shader's first, the pixel shader's after them */
	gc_cmd_state(cb, VS_UNIFORM_BASE, 0);
	gc_cmd_state(cb, PS_UNIFORM_BASE, d->vs_vec4s);
	if (d->vs_vec4s)
		states(cb, SH_HALTI5_UNIFORMS_VS, d->vs_uniforms, d->vs_vec4s * 4);
	if (d->ps_vec4s)
		states(cb, SH_HALTI5_UNIFORMS + d->vs_vec4s * 16, d->ps_uniforms, d->ps_vec4s * 4);
	gc_cmd_state(cb, VS_ICACHE_PREFETCH, 0);
	gc_cmd_state(cb, PS_ICACHE_PREFETCH, 0);
	stall(cb, SYNC_RA, SYNC_PE);
}

AURORA_PRIVATE void draw_triangles(gc_cmdbuf_t* cb, uint32_t vertices) {
	gc_cmd_align(cb);
	gc_cmd_emit(cb, CMD_DRAW_INSTANCED | (PRIMITIVE_TRIANGLES << 16) | 1); /* one instance */
	gc_cmd_emit(cb, vertices & 0xFFFFFF);
	gc_cmd_emit(cb, 0); /* first vertex */
	gc_cmd_emit(cb, 0);
}

/* build, run and wait for one draw; false when the stream did not finish */
AURORA_PRIVATE bool run_draw(gc_core_t* gc, gc_cmdbuf_t* cb, const draw_t* d, const char* what) {
	gc_cmd_reset(cb);
	gc_cmd_pipe(cb, GC_PIPE_3D);
	if (d->mmu)
		gc_mmu_flush(cb);
	reset_state(cb);
	draw_state(cb, d);
	draw_triangles(cb, d->vertices);
	gc_cmd_state(cb, GL_FLUSH_CACHE, FLUSH_COLOR | FLUSH_DEPTH);
	gc_cmd_wait_idle(cb);
	gc_cmd_end(cb);
	if (cb->pos + 16 > cb->size) {
		UARTDebugOut("[vivante]: 3D core: %s does not fit its command buffer \r\n", what);
		return false;
	}
	bool ok = gc_run(gc, cb, 200);
	if (!ok)
		/* the FE dma address in the dump, less this, is where it stopped */
		UARTDebugOut("[vivante]: 3D core: %s: the stream did not finish (stream at %x, %d "
					 "bytes) \r\n",
					 what,
					 (uint64_t)cb->phys,
					 (int)cb->pos);
	if (d->mmu && !gc_mmu_check_secure(gc))
		ok = false;
	return ok;
}

/* ---- the tests ---- */

/* 64 x 64 target, vertex buffer, shader code, depth buffer */
AURORA_PRIVATE gc_buf_t rt, vb, code, zb;

#define TEST_GVA 0xC0400000u /* test 2 sees the target here */

AURORA_PRIVATE void clear(volatile uint32_t* p, uint32_t value) {
	for (int i = 0; i < RT_W * RT_H; i++)
		p[i] = value;
}

/* the NOP triangle (tests 1 and 2) */
AURORA_PRIVATE bool test_triangle(gc_core_t* gc, gc_cmdbuf_t* cb, bool mmu) {
	const char* name = mmu ? "draw test through the MMU" : "draw test";
	clear(rt.va, RT_CLEAR);
	static const uint32_t tri[3][8] = {
		{F_N0_6, F_N0_6, F_0, F_1, F_0, F_1, F_0, F_1},
		{F_0_6, F_N0_6, F_0, F_1, F_0, F_1, F_0, F_1},
		{F_0, F_0_7, F_0, F_1, F_0, F_1, F_0, F_1},
	};
	for (int v = 0; v < 3; v++)
		for (int k = 0; k < 8; k++)
			vb.va[v * 8 + k] = tri[v][k];
	/* one NOP each (an all zero instruction); the pixel shader 256 bytes in */
	for (int i = 0; i < 128; i++)
		code.va[i] = 0;

	draw_t d = {};
	d.rt = mmu ? TEST_GVA : (uint32_t)rt.phys;
	d.vb = (uint32_t)vb.phys;
	d.vs = (uint32_t)code.phys;
	d.ps = (uint32_t)code.phys + 256;
	d.vs_instrs = d.ps_instrs = 1;
	d.vs_temps = d.ps_temps = 2;
	d.vs_pos_reg = 0;
	d.vertices = 3;
	d.mmu = mmu;
	if (!run_draw(gc, cb, &d, name))
		return false;

	int colored = 0, other = 0;
	uint32_t first_other = 0;
	for (int i = 0; i < RT_W * RT_H; i++) {
		uint32_t p = rt.va[i];
		if (p == TRI_COLOR)
			colored++;
		else if (p != RT_CLEAR) {
			if (!other)
				first_other = p;
			other++;
		}
	}
	uint32_t center = rt.va[(RT_H / 2) * RT_W + RT_W / 2];
	uint32_t corner = rt.va[0];
	/* 1.2 x 1.3 of the 2 x 2 NDC square, halved: about 0.195 of the target */
	int expect = RT_W * RT_H * 39 / 200;
	bool ok = center == TRI_COLOR && corner == RT_CLEAR && colored > expect * 8 / 10 &&
			  colored < expect * 12 / 10 && other == 0;
	UARTDebugOut("[vivante]: 3D core: %s %s: %d of %d pixels green (expected about %d), "
				 "%d other \r\n",
				 name,
				 ok ? "passed" : "FAILED",
				 colored,
				 RT_W * RT_H,
				 expect,
				 other);
	if (!ok)
		UARTDebugOut("[vivante]: 3D core: center %x, corner %x, first other %x \r\n",
					 (uint64_t)center,
					 (uint64_t)corner,
					 (uint64_t)first_other);
	return ok;
}

AURORA_PRIVATE bool green_half(uint32_t p) {
	uint32_t g = (p >> 8) & 0xFF;
	return (p & 0xFFFF00FFu) == 0xFF000000u && g >= 0x7E && g <= 0x81;
}

/* test 3: shaders with constants, and depth */
AURORA_PRIVATE bool test_shaders(gc_core_t* gc, gc_cmdbuf_t* cb) {
	clear(rt.va, RT_CLEAR);
	/* depth 1.0 everywhere (layout does not matter for a constant) */
	clear(zb.va, 0xFFFFFFFFu);
	/* near green triangle first, then a larger far red one over it */
	static const uint32_t tris[6][8] = {
		{F_N0_6, F_N0_6, F_0_25, F_1, F_0, F_1, F_0, F_1},
		{F_0_6, F_N0_6, F_0_25, F_1, F_0, F_1, F_0, F_1},
		{F_0, F_0_7, F_0_25, F_1, F_0, F_1, F_0, F_1},
		{F_N0_9, F_N0_9, F_0_75, F_1, F_1, F_0, F_0, F_1},
		{F_0_9, F_N0_9, F_0_75, F_1, F_1, F_0, F_0, F_1},
		{F_0, F_0_95, F_0_75, F_1, F_1, F_0, F_0, F_1},
	};
	for (int v = 0; v < 6; v++)
		for (int k = 0; k < 8; k++)
			vb.va[v * 8 + k] = tris[v][k];

	/* vertex shader: t2 = M * t0, rows of M in u0..u3; color t1 as is */
	for (int i = 0; i < 128; i++)
		code.va[i] = 0;
	inst(code.va + 0, OP_DP4, 2, WM_X, T(0), U(0), NONE);
	inst(code.va + 4, OP_DP4, 2, WM_Y, T(0), U(1), NONE);
	inst(code.va + 8, OP_DP4, 2, WM_Z, T(0), U(2), NONE);
	inst(code.va + 12, OP_DP4, 2, WM_W, T(0), U(3), NONE);
	/* pixel shader (256 bytes in): t1 = t1 * u0 */
	inst(code.va + 64, OP_MUL, 1, WM_XYZW, T(1), U(0), NONE);

	/* M halves x; the tint halves green */
	static const uint32_t m[16] = {
		F_HALF, F_0, F_0, F_0, F_0, F_1, F_0, F_0, F_0, F_0, F_1, F_0, F_0, F_0, F_0, F_1};
	static const uint32_t tint[4] = {F_1, F_HALF, F_1, F_1};

	draw_t d = {};
	d.rt = TEST_GVA;
	d.vb = (uint32_t)vb.phys;
	d.depth = (uint32_t)zb.phys;
	d.vs = (uint32_t)code.phys;
	d.ps = (uint32_t)code.phys + 256;
	d.vs_instrs = 4;
	d.ps_instrs = 1;
	d.vs_temps = 3;
	d.ps_temps = 2;
	d.vs_pos_reg = 2;
	d.vs_uniforms = m;
	d.vs_vec4s = 4;
	d.ps_uniforms = tint;
	d.ps_vec4s = 1;
	d.vertices = 6;
	d.mmu = true;
	if (!run_draw(gc, cb, &d, "shader test"))
		return false;

	int green = 0, red = 0, other = 0;
	uint32_t first_other = 0;
	for (int i = 0; i < RT_W * RT_H; i++) {
		uint32_t p = rt.va[i];
		if (green_half(p))
			green++;
		else if (p == 0xFFFF0000u)
			red++;
		else if (p != RT_CLEAR) {
			if (!other)
				first_other = p;
			other++;
		}
	}
	uint32_t center = rt.va[(RT_H / 2) * RT_W + RT_W / 2];
	uint32_t red_only = rt.va[5 * RT_W + 19]; /* inside the far triangle only */
	uint32_t corner = rt.va[0];
	/* the near triangle at half width: about 0.0975 of the target */
	int expect = RT_W * RT_H * 39 / 400;
	bool ok = green_half(center) && red_only == 0xFFFF0000u && corner == RT_CLEAR &&
			  green > expect * 8 / 10 && green < expect * 12 / 10 && other == 0;
	UARTDebugOut("[vivante]: 3D core: shader test %s: %d pixels half green (expected about %d), "
				 "%d red, %d other \r\n",
				 ok ? "passed" : "FAILED",
				 green,
				 expect,
				 red,
				 other);
	if (!ok)
		UARTDebugOut("[vivante]: 3D core: center %x (half green: transform, tint, depth), "
					 "far-only %x (red), corner %x, first other %x \r\n",
					 (uint64_t)center,
					 (uint64_t)red_only,
					 (uint64_t)corner,
					 (uint64_t)first_other);
	return ok;
}

AURORA_PUBLIC void gc_3d_bringup(gc_core_t* gc, gc_cmdbuf_t* cb, uint32_t* caps) {
	if (!buf_alloc(&rt, RT_PAGES) || !buf_alloc(&vb, 1) || !buf_alloc(&code, 1) ||
		!buf_alloc(&zb, RT_PAGES)) {
		UARTDebugOut("[vivante]: 3D core: no memory for the self tests \r\n");
		return;
	}
	if (!test_triangle(gc, cb, false))
		return;
	*caps |= VIVANTE_CAP_3D_DRAW;

	/** the MMU: the 2D core's tables, with the 3D core's own buffers at
	 * their physical address and the target once more at TEST_GVA **/
	if (!gc_mmu_ready()) {
		UARTDebugOut("[vivante]: 3D core: no MMU tables (the 2D core did not set them up) \r\n");
		return;
	}
	bool mapped = gc_mmu_identity(cb->phys, cb->size / PAGE_SIZE) &&
				  gc_mmu_identity(rt.phys, RT_PAGES) && gc_mmu_identity(vb.phys, 1) &&
				  gc_mmu_identity(code.phys, 1) && gc_mmu_identity(zb.phys, RT_PAGES);
	for (uint32_t i = 0; mapped && i < RT_PAGES; i++)
		mapped = gc_mmu_set(TEST_GVA + i * PAGE_SIZE, rt.phys + (uint64_t)i * PAGE_SIZE, true);
	if (!mapped || !gc_mmu_enable_secure(gc, cb)) {
		UARTDebugOut("[vivante]: 3D core: MMU not enabled \r\n");
		return;
	}
	if (!test_triangle(gc, cb, true))
		return;
	*caps |= VIVANTE_CAP_3D_MMU;

	if (!encoder_ok()) {
		UARTDebugOut("[vivante]: 3D core: the shader encoder disagrees with its test vectors \r\n");
		return;
	}
	if (!test_shaders(gc, cb))
		return;
	*caps |= VIVANTE_CAP_3D_SHADER;
	/* textures and culling, through the path applications use */
	if (gc_3dapi_selftest(gc, cb, &rt, TEST_GVA))
		*caps |= VIVANTE_CAP_3D_API;
}
