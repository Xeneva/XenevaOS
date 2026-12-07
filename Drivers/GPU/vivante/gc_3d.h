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

#ifndef __GC_3D_H__
#define __GC_3D_H__

/*
 * Inside the 3D core's code (gc_3d.cpp: self tests and shared stream
 * helpers, gc_3dapi.cpp: draws submitted by applications): state
 * addresses, field values, the shader instruction encoder.
 */

#include <stdint.h>
#include "vivante.h"
#include <aurora.h>

/* ---- 3D states (byte addresses) ---- */
#define FE_HALTI5_ID_CONFIG		 0x07C4
#define FE_HALTI5_UNK007D8		 0x07D8
#define VS_OUTPUT_COUNT			 0x0804
#define VS_INPUT_COUNT			 0x0808
#define VS_TEMP_REGISTER_CTRL	 0x080C
#define VS_LOAD_BALANCING		 0x0830
#define VS_UNIFORM_BASE			 0x0864
#define SH_ICACHE_CONTROL		 0x0868
#define VS_INST_ADDR			 0x086C
#define VS_HALTI5_OUTPUT_COUNT	 0x0870
#define VS_NEWRANGE_LOW			 0x0874
#define PS_NEWRANGE_LOW			 0x087C
#define VS_HALTI1_UNK00884		 0x0884
#define VS_ICACHE_PREFETCH		 0x088C
#define VS_VERTEX_CACHE_CONFIG	 0x08A0
#define VS_ICACHE_INVALIDATE	 0x08B0
#define VS_HALTI5_RANGE_HIGH	 0x08BC
#define VS_HALTI5_INPUT(i)		 (0x08C0 + 4 * (i))
#define VS_HALTI5_OUTPUT(i)		 (0x08E0 + 4 * (i))
#define PA_VIEWPORT_SCALE_X		 0x0A00
#define PA_VIEWPORT_SCALE_Y		 0x0A04
#define PA_VIEWPORT_SCALE_Z		 0x0A08
#define PA_VIEWPORT_OFFSET_X	 0x0A0C
#define PA_VIEWPORT_OFFSET_Y	 0x0A10
#define PA_VIEWPORT_OFFSET_Z	 0x0A14
#define PA_LINE_WIDTH			 0x0A18
#define PA_POINT_SIZE			 0x0A1C
#define PA_SYSTEM_MODE			 0x0A28
#define PA_W_CLIP_LIMIT			 0x0A2C
#define PA_ATTRIBUTE_ELEMENTS	 0x0A30
#define PA_CONFIG				 0x0A34
#define PA_WIDE_LINE_WIDTH0		 0x0A38
#define PA_WIDE_LINE_WIDTH1		 0x0A3C
#define PA_VIEWPORT_UNK00A80	 0x0A80
#define PA_VIEWPORT_UNK00A84	 0x0A84
#define PA_FLAGS				 0x0A88
#define PA_ZFARCLIPPING			 0x0A8C
#define PA_VARYING_NUM_COMP(i)	 (0x0A90 + 4 * (i))
#define PA_VS_OUTPUT_COUNT		 0x0AA8
#define SE_SCISSOR_LEFT			 0x0C00
#define SE_SCISSOR_TOP			 0x0C04
#define SE_SCISSOR_RIGHT		 0x0C08
#define SE_SCISSOR_BOTTOM		 0x0C0C
#define SE_DEPTH_SCALE			 0x0C10
#define SE_DEPTH_BIAS			 0x0C14
#define SE_CONFIG				 0x0C18
#define SE_CLIP_RIGHT			 0x0C20
#define SE_CLIP_BOTTOM			 0x0C24
#define RA_CONTROL				 0x0E00
#define RA_EARLY_DEPTH			 0x0E08
#define RA_UNK00E0C				 0x0E0C
#define RA_HDEPTH_CONTROL		 0x0E20
#define PS_OUTPUT_REG			 0x1004
#define PS_INPUT_COUNT			 0x1008
#define PS_TEMP_REGISTER_CTRL	 0x100C
#define PS_CONTROL				 0x1010
#define PS_UNIFORM_BASE			 0x1024
#define PS_INST_ADDR			 0x1028
#define PS_CONTROL_EXT			 0x1030
#define PS_HALTI3_UNK0103C		 0x103C
#define PS_ICACHE_PREFETCH		 0x1048
#define PS_MSAA_CONFIG			 0x1054
#define PS_SAMPLER_BASE			 0x1058
#define PS_VARYING_NUM_COMP(i)	 (0x1080 + 4 * (i))
#define PS_HALTI5_RANGE_HIGH	 0x1090
#define PS_ICACHE_COUNT			 0x1094
#define PE_DEPTH_CONFIG			 0x1400
#define PE_DEPTH_NEAR			 0x1404
#define PE_DEPTH_FAR			 0x1408
#define PE_DEPTH_NORMALIZE		 0x140C
#define PE_DEPTH_STRIDE			 0x1414
#define PE_STENCIL_OP			 0x1418
#define PE_STENCIL_CONFIG		 0x141C
#define PE_ALPHA_OP				 0x1420
#define PE_ALPHA_BLEND_COLOR	 0x1424
#define PE_ALPHA_CONFIG			 0x1428
#define PE_COLOR_FORMAT			 0x142C
#define PE_COLOR_STRIDE			 0x1434
#define PE_HDEPTH_CONTROL		 0x1454
#define PE_PIPE_COLOR_ADDR(i)	 (0x1460 + 4 * (i))
#define PE_PIPE_DEPTH_ADDR(i)	 (0x1480 + 4 * (i))
#define PE_STENCIL_CONFIG_EXT	 0x14A0
#define PE_LOGIC_OP				 0x14A4
#define PE_DITHER(i)			 (0x14A8 + 4 * (i))
#define PE_STENCIL_CONFIG_EXT2	 0x14B8
#define PE_MEM_CONFIG			 0x14BC
#define TS_MEM_CONFIG			 0x1654
#define TS_COLOR_STATUS_BASE	 0x1658
#define TS_DEPTH_STATUS_BASE	 0x1664
#define GL_SEMAPHORE_TOKEN		 0x3808
#define GL_FLUSH_CACHE			 0x380C
#define GL_MULTI_SAMPLE_CONFIG	 0x3818
#define GL_VARYING_TOTAL_COMP	 0x381C
#define GL_API_MODE				 0x384C
#define GL_BUG_FIXES			 0x3860
#define GL_HALTI5_SH_SPECIALS	 0x3888
#define GL_HALTI5_SHADER_ATTR(i) (0x38C0 + 4 * (i))
#define GL_STALL_TOKEN			 0x3C00
#define NFE_STREAM_BASE(i)		 (0x14600 + 4 * (i))
#define NFE_STREAM_CONTROL(i)	 (0x14640 + 4 * (i))
#define NFE_STREAM_DIVISOR(i)	 (0x14680 + 4 * (i))
#define NTE_DESCRIPTOR_CONTROL	 0x14C40
#define NTE_DESCRIPTOR_FLUSH	 0x14C44
#define SH_CONFIG				 0x15600
#define VS_ICACHE_COUNT			 0x15604
#define NFE_ATTRIB_CONFIG0(i)	 (0x17800 + 4 * (i))
#define NFE_ATTRIB_SCALE(i)		 (0x17A00 + 4 * (i))
#define NFE_ATTRIB_CONFIG1(i)	 (0x17A80 + 4 * (i))

/* fields used */
#define FLUSH_DEPTH			  0x01
#define FLUSH_COLOR			  0x02
#define FLUSH_DESCRIPTOR	  0x3000
#define SYNC_FE				  1
#define SYNC_RA				  5
#define SYNC_PE				  7
#define ATTRIB_TYPE_FLOAT	  8
#define ATTRIB_START(x)		  (((uint32_t)(x) & 0xFF) << 16)
#define ATTRIB_END(x)		  ((uint32_t)(x) & 0xFF)
#define ATTRIB_NONCONSECUTIVE 0x800
#define PE_FORMAT_A8R8G8B8	  6
#define PE_COMPONENTS_ALL	  0x00000F00
#define PE_OVERWRITE		  0x00010000
#define LOGIC_OP_COPY		  0xC
#define DEPTH_FUNC_ALWAYS	  (7u << 8)
#define DEPTH_DISABLE_ZS	  0x01000000
#define PA_SHADE_SMOOTH		  0x00010000
#define PA_FILL_SOLID		  0x00002000
#define PRIMITIVE_TRIANGLES	  4
#define CMD_DRAW_INSTANCED	  0x60000000u
#define LOAD_STATE_FIXP		  0x04000000u
#define DEPTH_FUNC_LESS		  (1u << 8)
#define DEPTH_WRITE			  0x00001000
#define DEPTH_D24S8			  0x00000010
#define DEPTH_MODE_Z		  0x00000001
#define DEPTH_UNK18			  0x00040000
#define SH_HALTI5_UNIFORMS_VS 0x34000 /* vertex shader constants (the mirror) */
#define SH_HALTI5_UNIFORMS	  0x36000 /* unified constants, pixel shader's after them */

#define TEX_CTRL(i)			   (0x15E00 + 4 * (i))
#define NTE_DESC_ADDR(i)	   (0x15C00 + 4 * (i))
#define NTE_SAMP_CTRL0(i)	   (0x16C00 + 4 * (i))
#define NTE_SAMP_CTRL1(i)	   (0x16E00 + 4 * (i))
#define NTE_SAMP_LOD_MINMAX(i) (0x17000 + 4 * (i))
#define NTE_SAMP_LOD_BIAS(i)   (0x17200 + 4 * (i))
#define NTE_SAMP_ANISOTROPY(i) (0x17400 + 4 * (i))
#define NTE_DESC_INVALIDATE	   0x14C48
#define FLUSH_TEXTURE		   0x04
#define FLUSH_TEXTUREVS		   0x10
#define PA_CULL_CW			   0x100
#define PA_CULL_CCW			   0x200
#define PE_ALPHA_BLEND_ENABLE  0x01
#define PE_DEPTH_FUNC(f)	   (((uint32_t)(f) & 7) << 8)

/* IEEE 754 single precision constants (the driver is built without
 * floating point) */
#define F_0		  0x00000000u
#define F_HALF	  0x3F000000u
#define F_1		  0x3F800000u
#define F_8192	  0x46000000u
#define F_N0_6	  0xBF19999Au /* -0.6 */
#define F_0_6	  0x3F19999Au /* 0.6 */
#define F_0_7	  0x3F333333u /* 0.7 */
#define F_0_25	  0x3E800000u
#define F_0_75	  0x3F400000u
#define F_N0_9	  0xBF666666u /* -0.9 */
#define F_0_9	  0x3F666666u /* 0.9 */
#define F_0_95	  0x3F733333u /* 0.95 */
#define F_DEPTH24 0x4B7FFFFFu /* 2^24 - 1 */

#define OP_ADD 0x01
#define OP_MAD 0x02
#define OP_MUL 0x03
#define OP_DP4 0x06
#define OP_MOV 0x09

#define RG_TEMP	   0
#define RG_UNIFORM 2

#define SWZ_XYZW 0xE4
#define WM_X	 1
#define WM_Y	 2
#define WM_Z	 4
#define WM_W	 8
#define WM_XYZW	 15

typedef struct {
	bool use;
	uint32_t reg, swiz, rgroup;
	bool neg;
} isrc_t;

typedef struct {
	uint64_t phys;
	volatile uint32_t* va;
} gc_buf_t;

extern const isrc_t NONE;
isrc_t T(uint32_t reg);
isrc_t U(uint32_t reg);
AURORA_PUBLIC void bits(uint32_t* w, uint32_t pos, uint32_t len, uint32_t value);
AURORA_PUBLIC void inst(volatile uint32_t* code,
						uint32_t op,
						uint32_t dst,
						uint32_t mask,
						isrc_t s0,
						isrc_t s1,
						isrc_t s2);
AURORA_PUBLIC bool buf_alloc(gc_buf_t* b, uint32_t pages);
AURORA_PUBLIC void state_fixp(gc_cmdbuf_t* cb, uint32_t reg, uint32_t value);
AURORA_PUBLIC void stall(gc_cmdbuf_t* cb, uint32_t from, uint32_t to);
AURORA_PUBLIC void reset_state(gc_cmdbuf_t* cb);
AURORA_PUBLIC void states(gc_cmdbuf_t* cb, uint32_t reg, const uint32_t* v, uint32_t count);

/* gc_3dapi.cpp: one application draw, resolved to GPU addresses */
#include <Drivers/vivante_ioctl.h>

typedef struct {
	vivante_3d_draw_t d;
	uint32_t rt, rt_stride, rt_w, rt_h;		/* color target */
	uint32_t depth, depth_stride;			/* 0: none */
	uint32_t vb;							/* vertex 0 of the vertex buffer */
	uint32_t tex, tex_w, tex_h, tex_stride; /* 0: none */
} gc3d_job_t;

AURORA_PUBLIC bool gc_3dapi_init(gc_core_t* gc, gc_cmdbuf_t* cb);
AURORA_PUBLIC bool gc_3dapi_selftest(gc_core_t* gc, gc_cmdbuf_t* cb, gc_buf_t* rt, uint32_t rt_gva);
AURORA_PUBLIC bool gc_3d_ready();
AURORA_PUBLIC void gc_3d_stream_begin(gc_cmdbuf_t* cb);
AURORA_PUBLIC void gc_3d_emit_job(gc_cmdbuf_t* cb, const gc3d_job_t* j, uint32_t slot);
AURORA_PUBLIC void gc_3d_stream_end(gc_cmdbuf_t* cb);
AURORA_PUBLIC uint32_t gc_unorm8_to_float(uint32_t n);
#define GC3D_JOB_STREAM_MAX 2048 /* bytes one job adds, at most */

#endif
