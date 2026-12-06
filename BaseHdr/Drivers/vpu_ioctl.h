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

#ifndef __VPU_IOCTL_H__
#define __VPU_IOCTL_H__

/*
 * /dev/vpu -- the i.MX8M Plus video decoders (Drivers/VPU/imx8mp): the
 * Hantro G1 (H.264) and G2 (HEVC, VP9; identified, not used yet).
 *
 * The decoders read and write physical memory directly (no IOMMU), so
 * every buffer they touch is one the driver allocated: physically
 * contiguous, mapped into the caller (cached; the driver keeps the caches
 * out of the way around each decode) and named by a handle. A decode names
 * buffers only by handle; the driver turns them into addresses.
 *
 * H.264 decoding is "stateless": the caller parses the stream (sequence and
 * picture parameter sets, the slice header up to the reference marking),
 * keeps the decoded picture buffer and builds the initial reference lists;
 * the driver turns that into register values and the G1 parses the slices
 * themselves. Frame pictures only (no field / MBAFF coding), 8 bit 4:2:0.
 *
 * Every call returns 0 when it did its work, -1 when it did not.
 *
 * VPU_IOC_INFO
 *   out uint_1   VPU_CAP_* bits
 *   out ulong_1  G1 ID register | G2 ID register << 32
 *
 * VPU_IOC_ALLOC -- a decoder buffer
 *   in  ulong_1  bytes (rounded up to pages)
 *   out ulong_2  its address in the caller
 *   out uint_2   handle
 *
 * VPU_IOC_FREE
 *   in  uint_1   handle (unmapped from the caller and freed)
 *
 * VPU_IOC_H264 -- decode one picture; returns when it is done
 *   in  ulong_1  pointer to a vpu_h264_frame_t
 *   out uint_2   the G1's interrupt status (VPU_G1_* bits)
 *
 * A frame buffer holds the decoded picture as NV12 with rows of
 * mb_width * 16 bytes: luma (256 bytes per macroblock), then interleaved
 * chroma (128 bytes per macroblock), then the motion vectors the decoder
 * keeps for later pictures (64 bytes per macroblock): VPU_H264_FRAME_BYTES.
 */

#include <stdint.h>

#define VPU_IOC_INFO  0x5B01
#define VPU_IOC_ALLOC 0x5B02
#define VPU_IOC_FREE  0x5B03
#define VPU_IOC_H264  0x5B04

#define VPU_CAP_G1	 (1u << 0) /* G1 powered and identified */
#define VPU_CAP_G2	 (1u << 1) /* G2 powered and identified */
#define VPU_CAP_IRQ	 (1u << 2) /* the G1's interrupt arrives */
#define VPU_CAP_H264 (1u << 3) /* the G1 decoded the built-in test stream exactly */

/* G1 interrupt status bits a decode reports */
#define VPU_G1_RDY	   (1u << 12) /* picture decoded */
#define VPU_G1_BUS	   (1u << 13) /* bus error */
#define VPU_G1_BUFFER  (1u << 14) /* stream ended early */
#define VPU_G1_ERROR   (1u << 16) /* stream error */
#define VPU_G1_TIMEOUT (1u << 18) /* the decoder timed out */

#define VPU_H264_DPB	 16
#define VPU_H264_FRAME_BYTES(mb_w, mb_h) ((uint32_t)(mb_w) * (uint32_t)(mb_h) * 448u)

/* vpu_h264_dpb_entry_t.flags */
#define VPU_DPB_REF		  0x01 /* a reference picture (only these are given) */
#define VPU_DPB_LONG_TERM 0x02 /* ... a long-term one */

typedef struct _vpu_h264_dpb_entry_ {
	uint32_t buffer;	/* frame buffer handle, 0: the slot is empty */
	int32_t top_poc;
	int32_t bottom_poc;
	uint16_t frame_num; /* FrameNum, or LongTermFrameIdx for long-term */
	uint8_t flags;		/* VPU_DPB_* */
	uint8_t reserved;
} vpu_h264_dpb_entry_t;

/* vpu_h264_frame_t.sps_flags */
#define VPU_SPS_FRAME_MBS_ONLY 0x01
#define VPU_SPS_DIRECT_8X8	   0x02

/* vpu_h264_frame_t.pps_flags */
#define VPU_PPS_CABAC			  0x0001
#define VPU_PPS_WEIGHTED_PRED	  0x0002
#define VPU_PPS_CONST_INTRA		  0x0004
#define VPU_PPS_DEBLOCK_CONTROL	  0x0008
#define VPU_PPS_REDUNDANT_PIC_CNT 0x0010
#define VPU_PPS_TRANSFORM_8X8	  0x0020
#define VPU_PPS_SCALING_MATRIX	  0x0040 /* the scaling lists below apply */

/* vpu_h264_frame_t.pic_flags */
#define VPU_PIC_IDR 0x01

typedef struct _vpu_h264_frame_ {
	/* the picture's slice NAL units, each after a 00 00 00 01 start code */
	uint32_t stream;		/* buffer handle */
	uint32_t stream_offset; /* multiple of 8 */
	uint32_t stream_bytes;
	uint32_t output;		/* frame buffer handle for the decoded picture */

	/* sequence parameter set */
	uint8_t profile_idc;
	uint8_t chroma_format_idc;	/* 0 (monochrome) or 1 */
	uint8_t max_num_ref_frames;
	uint8_t log2_max_frame_num; /* 4 .. 16 */
	uint16_t mb_width;			/* 1 .. 120 */
	uint16_t mb_height;			/* 1 .. 68 (frame macroblocks) */
	uint16_t sps_flags;			/* VPU_SPS_* */

	/* picture parameter set */
	uint16_t pps_flags; /* VPU_PPS_* */
	uint8_t pps_id;
	uint8_t weighted_bipred_idc;
	uint8_t num_ref_idx_l0_default; /* num_ref_idx_l0_default_active_minus1 + 1 */
	uint8_t num_ref_idx_l1_default;
	int8_t pic_init_qp; /* 26 + pic_init_qp_minus26 */
	int8_t chroma_qp_index_offset;
	int8_t second_chroma_qp_index_offset;
	uint8_t reserved0;

	/* this picture (its first slice header) */
	uint8_t nal_ref_idc;
	uint8_t pic_flags; /* VPU_PIC_* */
	uint16_t frame_num;
	uint16_t idr_pic_id;
	uint16_t ref_pic_marking_bits; /* size of dec_ref_pic_marking() */
	uint16_t poc_bits;			   /* size of the picture order count syntax */
	uint16_t reserved1;
	int32_t top_poc;
	int32_t bottom_poc;

	/* the reference pictures and the initial lists (indices into dpb;
	 * entries past the references are ignored) */
	vpu_h264_dpb_entry_t dpb[VPU_H264_DPB];
	uint8_t list_p[16];
	uint8_t list_b0[16];
	uint8_t list_b1[16];

	/* raster order; 4x4: intra Y Cb Cr, inter Y Cb Cr; 8x8: intra Y, inter Y */
	uint8_t scaling_4x4[6][16];
	uint8_t scaling_8x8[2][64];
} vpu_h264_frame_t;

#endif
