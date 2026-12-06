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

#ifndef __H264_STREAM_H__
#define __H264_STREAM_H__

/*
 * The part of H.264 decoding a stateless decoder leaves to software
 * (ITU-T H.264 clauses 7.3, 8.2.1, 8.2.4, 8.2.5 and C.4): parameter sets,
 * the first slice header of each picture, picture order counts, the
 * decoded picture buffer (reference marking, output order) and the
 * initial reference picture lists. The pixels are the hardware's (the
 * Hantro G1 behind /dev/vpu): this fills a vpu_h264_frame_t per picture.
 *
 * Frame pictures only (frame_mbs_only_flag 1), 8 bit 4:2:0 / 4:0:0.
 *
 * Frame buffers are the caller's, numbered 0 .. n-1: begin_picture tells
 * which one the picture decodes into (any the stream no longer holds), the
 * caller fills the handles in from the numbers.
 *
 * Usage per access unit:
 *   parameter_set(nal)              for SPS / PPS NAL units
 *   begin_picture(first slice, ...) -> vpu_h264_frame_t, its buffer
 *   ... the hardware decodes ...
 *   end_picture(ok)                 reference marking, output order
 *   while (next_output(&buf, &tag)) display buf
 * and at the end: flush(), then next_output until empty.
 */

#include <stdint.h>
#include <stddef.h>
#include <Drivers/vpu_ioctl.h>

#define H264_MAX_SPS 32
#define H264_MAX_PPS 256
#define H264_MAX_BUFFERS 20

struct H264Sps {
	bool valid;
	uint8_t profile_idc, level_idc, constraint_set3;
	uint8_t chroma_format_idc;
	uint8_t bit_depth_luma, bit_depth_chroma;
	bool separate_colour_plane;
	bool scaling_matrix_present;
	uint8_t scaling_4x4[6][16]; /* raster order, after the fall-back rules */
	uint8_t scaling_8x8[6][64];
	uint8_t log2_max_frame_num;
	uint8_t poc_type;
	uint8_t log2_max_poc_lsb;
	bool delta_pic_order_always_zero;
	int32_t offset_for_non_ref_pic;
	int32_t offset_for_top_to_bottom_field;
	uint8_t num_ref_frames_in_poc_cycle;
	int32_t offset_for_ref_frame[256];
	uint8_t max_num_ref_frames;
	bool gaps_in_frame_num_allowed;
	uint16_t mb_width, mb_height; /* frame macroblocks */
	bool frame_mbs_only, mbaff, direct_8x8_inference;
	uint32_t crop_left, crop_right, crop_top, crop_bottom; /* luma pixels */
	/* VUI bitstream restriction, -1 when absent */
	int max_num_reorder_frames;
	int max_dec_frame_buffering;
};

struct H264Pps {
	bool valid;
	uint8_t sps_id;
	bool entropy_coding_mode;
	bool bottom_field_pic_order_in_frame_present;
	uint8_t num_ref_idx_l0_default, num_ref_idx_l1_default;
	bool weighted_pred;
	uint8_t weighted_bipred_idc;
	int8_t pic_init_qp;
	int8_t chroma_qp_index_offset, second_chroma_qp_index_offset;
	bool deblocking_filter_control_present, constrained_intra_pred, redundant_pic_cnt_present;
	bool transform_8x8_mode;
	bool scaling_matrix_present;
	uint8_t scaling_4x4[6][16];
	uint8_t scaling_8x8[6][64];
};

/* a picture the decoded picture buffer holds */
struct H264Pic {
	bool used;
	int buffer;
	int32_t top_poc, bottom_poc, poc;
	int32_t poc_msb; /* PicOrderCntMsb (POC type 0) */
	uint32_t frame_num;
	int32_t frame_num_wrap;
	uint32_t long_term_frame_idx;
	bool short_ref, long_ref, needed_for_output;
	uint64_t tag;
};

struct H264Mmco {
	uint32_t op, diff_pic_nums_minus1, long_term_pic_num, long_term_frame_idx,
		max_long_term_frame_idx_plus1;
};

class H264Stream {
public:
	H264Stream();

	/* an SPS (7) or PPS (8) NAL unit, header byte included; false: not
	 * understood */
	bool parameter_set(const uint8_t* nal, size_t len);

	/* the first slice NAL unit of a picture (header byte included): fill
	 * f (everything but stream / output handles and the dpb[].buffer
	 * handles, given as buffer numbers in *dpb_buffers) and pick the
	 * buffer to decode into. Returns false when the picture cannot be
	 * decoded (unsupported, no parameter sets, no free buffer); 'why'
	 * says what. */
	bool begin_picture(const uint8_t* nal, size_t len, uint64_t tag, vpu_h264_frame_t* f,
					   int dpb_buffers[VPU_H264_DPB], int* out_buffer, const char** why);

	/* the picture of the last begin_picture is decoded (ok) or not */
	void end_picture(bool ok);

	/* the next picture to show, in output order */
	bool next_output(int* buffer, uint64_t* tag);

	/* end of stream: every picture becomes ready for output */
	void flush();

	/* buffers the stream may keep at most (decoded picture buffer + the
	 * picture being decoded + one being shown) for the active SPS */
	int buffers_needed() const;
	void set_buffers(int n); /* how many the caller has */
	/* buffer b is being shown by the caller: not to be reused yet */
	void set_showing(int b);

	const H264Sps* active_sps() const;

private:
	H264Sps sps[H264_MAX_SPS];
	H264Pps pps[H264_MAX_PPS];
	H264Pic dpb[VPU_H264_DPB];
	int dpb_size;
	int num_reorder;
	int nbuffers;
	int showing;
	int active_sps_id;
	int outq[H264_MAX_BUFFERS * 2];
	uint64_t outq_tag[H264_MAX_BUFFERS * 2];
	int outq_n;

	/* the picture being decoded */
	bool cur_valid;
	H264Pic cur;
	int cur_sps;
	bool cur_idr, cur_ref, cur_long_term_ref, cur_no_output_of_prior;
	bool cur_adaptive;
	H264Mmco cur_mmco[66];
	int cur_mmco_n;
	bool cur_has_mmco5;

	/* POC state (8.2.1) */
	int32_t prev_poc_msb, prev_poc_lsb;
	uint32_t prev_frame_num_offset, prev_frame_num, prev_ref_frame_num;
	bool prev_had_mmco5, prev_ref_had_mmco5;
	int32_t prev_ref_top_poc;
	int32_t max_long_term_frame_idx; /* -1: none */

	void bump(bool all);
	void output_one();
	int dpb_fullness() const;
	bool buffer_free(int b) const;
	void mark_sliding_window(const H264Sps* s);
	void mark_mmco(const H264Sps* s);
	void remove_unused();
};

#endif
