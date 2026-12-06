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
 * H.264 stream state for a stateless decoder (see h264stream.h). Clause
 * numbers are ITU-T H.264's.
 */

#include "h264stream.h"
#include <string.h>

/* ---- RBSP bit reader (7.2: emulation prevention bytes removed) ---- */

#define RBSP_MAX 16384

class Bits {
public:
	uint8_t d[RBSP_MAX];
	size_t bytes;
	size_t pos; /* bits read */
	bool err;

	/* the NAL unit's payload after its header byte */
	void load(const uint8_t* nal, size_t len, size_t limit) {
		bytes = 0;
		pos = 0;
		err = false;
		int zeros = 0;
		for (size_t i = 1; i < len && bytes < limit && bytes < RBSP_MAX; i++) {
			uint8_t b = nal[i];
			if (zeros >= 2 && b == 3) {
				zeros = 0;
				continue;
			}
			zeros = b == 0 ? zeros + 1 : 0;
			d[bytes++] = b;
		}
	}
	uint32_t u(int n) {
		uint32_t v = 0;
		for (int i = 0; i < n; i++) {
			if (pos >= bytes * 8) {
				err = true;
				return v;
			}
			v = (v << 1) | ((d[pos >> 3] >> (7 - (pos & 7))) & 1);
			pos++;
		}
		return v;
	}
	uint32_t ue() {
		int lz = 0;
		while (!u(1)) {
			if (err || ++lz > 31) {
				err = true;
				return 0;
			}
		}
		if (!lz)
			return 0;
		return ((1u << lz) - 1) + u(lz);
	}
	int32_t se() {
		uint32_t k = ue();
		return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
	}
	/* 7.2 more_rbsp_data(): anything before the trailing stop bit */
	bool more_rbsp_data() {
		if (pos >= bytes * 8)
			return false;
		size_t last = bytes;
		while (last > 0 && d[last - 1] == 0)
			last--;
		if (!last)
			return false;
		uint8_t b = d[last - 1];
		int tz = 0;
		while (!(b & (1 << tz)))
			tz++;
		size_t stop = (last - 1) * 8 + (7 - tz);
		return pos < stop;
	}
};

static Bits bits;

/* ---- scaling lists (7.3.2.1.1.1, Table 7-2, 8.5.6) ---- */

static const uint8_t zigzag4[16] = {0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15};
static const uint8_t zigzag8[64] = {0,	1,	8,	16, 9,	2,	3,	10, 17, 24, 32, 25, 18, 11, 4,	5,
									12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13, 6,	7,	14, 21, 28,
									35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
									58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63};
/* Table 7-3 / 7-4, in zigzag order */
static const uint8_t default4_intra[16] = {6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42};
static const uint8_t default4_inter[16] = {10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34};
static const uint8_t default8_intra[64] = {
	6,	10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23, 25,
	25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31,
	31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42};
static const uint8_t default8_inter[64] = {
	9,	13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21, 22,
	22, 22, 22, 22, 22, 22, 24, 24, 24, 24, 24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27,
	27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35};

/* one scaling_list(); the result in zigzag order. *use_default: the
 * list says "the default one" */
static void scaling_list(uint8_t* list, int size, bool* use_default) {
	int last = 8, next = 8;
	*use_default = false;
	for (int j = 0; j < size; j++) {
		if (next != 0) {
			int delta = bits.se();
			next = (last + delta + 256) % 256;
			*use_default = (j == 0 && next == 0);
		}
		list[j] = (uint8_t)(next == 0 ? last : next);
		last = list[j];
	}
}

/* the lists of an SPS (fall_back NULL: rule A) or a PPS (rule B: the
 * SPS's lists), zigzag order */
static void scaling_matrix(uint8_t l4[6][16], uint8_t l8[6][64], int n8, const H264Sps* fall_back) {
	for (int i = 0; i < 6 + n8; i++) {
		bool present = bits.u(1);
		bool use_default = false;
		if (i < 6) {
			if (present)
				scaling_list(l4[i], 16, &use_default);
			if (!present) {
				if (i == 0 || i == 3) {
					if (fall_back)
						memcpy(l4[i], (void*)fall_back->scaling_4x4[i], 16);
					else
						memcpy(l4[i], (void*)(i == 0 ? default4_intra : default4_inter), 16);
				} else {
					memcpy(l4[i], l4[i - 1], 16);
				}
			} else if (use_default) {
				memcpy(l4[i], (void*)(i < 3 ? default4_intra : default4_inter), 16);
			}
		} else {
			int k = i - 6;
			if (present)
				scaling_list(l8[k], 64, &use_default);
			if (!present) {
				if (k < 2) {
					if (fall_back)
						memcpy(l8[k], (void*)fall_back->scaling_8x8[k], 64);
					else
						memcpy(l8[k], (void*)(k == 0 ? default8_intra : default8_inter), 64);
				} else {
					memcpy(l8[k], l8[k - 2], 64);
				}
			} else if (use_default) {
				memcpy(l8[k], (void*)((k & 1) ? default8_inter : default8_intra), 64);
			}
		}
	}
}

static void flat_matrix(uint8_t l4[6][16], uint8_t l8[6][64]) {
	memset(l4, 16, 6 * 16);
	memset(l8, 16, 6 * 64);
}

/* ---- parameter sets ---- */

static void skip_hrd() {
	uint32_t cpb_cnt = bits.ue() + 1;
	bits.u(4);
	bits.u(4);
	for (uint32_t i = 0; i < cpb_cnt && i < 32; i++) {
		bits.ue();
		bits.ue();
		bits.u(1);
	}
	bits.u(5);
	bits.u(5);
	bits.u(5);
	bits.u(5);
}

static void parse_vui(H264Sps* s) {
	if (bits.u(1)) { /* aspect_ratio_info_present_flag */
		if (bits.u(8) == 255) {
			bits.u(16);
			bits.u(16);
		}
	}
	if (bits.u(1)) /* overscan_info_present_flag */
		bits.u(1);
	if (bits.u(1)) { /* video_signal_type_present_flag */
		bits.u(3);
		bits.u(1);
		if (bits.u(1)) {
			bits.u(8);
			bits.u(8);
			bits.u(8);
		}
	}
	if (bits.u(1)) { /* chroma_loc_info_present_flag */
		bits.ue();
		bits.ue();
	}
	if (bits.u(1)) { /* timing_info_present_flag */
		bits.u(32);
		bits.u(32);
		bits.u(1);
	}
	bool nal_hrd = bits.u(1);
	if (nal_hrd)
		skip_hrd();
	bool vcl_hrd = bits.u(1);
	if (vcl_hrd)
		skip_hrd();
	if (nal_hrd || vcl_hrd)
		bits.u(1); /* low_delay_hrd_flag */
	bits.u(1);	   /* pic_struct_present_flag */
	if (bits.u(1)) { /* bitstream_restriction_flag */
		bits.u(1);
		bits.ue();
		bits.ue();
		bits.ue();
		bits.ue();
		uint32_t reorder = bits.ue();
		uint32_t dec_buf = bits.ue();
		if (!bits.err && reorder <= 16 && dec_buf <= 16) {
			s->max_num_reorder_frames = (int)reorder;
			s->max_dec_frame_buffering = (int)dec_buf;
		}
	}
}

static bool parse_sps(H264Sps* table, const uint8_t* nal, size_t len) {
	bits.load(nal, len, RBSP_MAX);
	H264Sps s;
	memset(&s, 0, sizeof(s));
	s.profile_idc = (uint8_t)bits.u(8);
	uint32_t constraints = bits.u(8);
	s.constraint_set3 = (constraints >> 4) & 1;
	s.level_idc = (uint8_t)bits.u(8);
	uint32_t id = bits.ue();
	if (id >= H264_MAX_SPS)
		return false;
	s.chroma_format_idc = 1;
	s.bit_depth_luma = s.bit_depth_chroma = 8;
	s.max_num_reorder_frames = s.max_dec_frame_buffering = -1;
	switch (s.profile_idc) {
	case 100: case 110: case 122: case 244: case 44: case 83: case 86:
	case 118: case 128: case 138: case 139: case 134: case 135:
		s.chroma_format_idc = (uint8_t)bits.ue();
		if (s.chroma_format_idc == 3)
			s.separate_colour_plane = bits.u(1);
		s.bit_depth_luma = (uint8_t)(bits.ue() + 8);
		s.bit_depth_chroma = (uint8_t)(bits.ue() + 8);
		bits.u(1); /* qpprime_y_zero_transform_bypass_flag */
		s.scaling_matrix_present = bits.u(1);
		if (s.scaling_matrix_present)
			scaling_matrix(s.scaling_4x4, s.scaling_8x8, s.chroma_format_idc == 3 ? 6 : 2, NULL);
		break;
	default:
		break;
	}
	if (!s.scaling_matrix_present)
		flat_matrix(s.scaling_4x4, s.scaling_8x8);
	s.log2_max_frame_num = (uint8_t)(bits.ue() + 4);
	s.poc_type = (uint8_t)bits.ue();
	if (s.poc_type == 0) {
		s.log2_max_poc_lsb = (uint8_t)(bits.ue() + 4);
	} else if (s.poc_type == 1) {
		s.delta_pic_order_always_zero = bits.u(1);
		s.offset_for_non_ref_pic = bits.se();
		s.offset_for_top_to_bottom_field = bits.se();
		uint32_t n = bits.ue();
		if (n > 255)
			return false;
		s.num_ref_frames_in_poc_cycle = (uint8_t)n;
		for (uint32_t i = 0; i < n; i++)
			s.offset_for_ref_frame[i] = bits.se();
	} else if (s.poc_type != 2) {
		return false;
	}
	uint32_t refs = bits.ue();
	s.max_num_ref_frames = (uint8_t)(refs > 16 ? 16 : refs);
	s.gaps_in_frame_num_allowed = bits.u(1);
	s.mb_width = (uint16_t)(bits.ue() + 1);
	uint32_t map_units = bits.ue() + 1;
	s.frame_mbs_only = bits.u(1);
	if (!s.frame_mbs_only)
		s.mbaff = bits.u(1);
	s.mb_height = (uint16_t)(map_units * (s.frame_mbs_only ? 1 : 2));
	s.direct_8x8_inference = bits.u(1);
	if (bits.u(1)) { /* frame_cropping_flag */
		uint32_t cl = bits.ue(), cr = bits.ue(), ct = bits.ue(), cb = bits.ue();
		uint32_t cx = s.chroma_format_idc == 0 ? 1 : (s.chroma_format_idc == 3 ? 1 : 2);
		uint32_t cy = (s.chroma_format_idc == 1 ? 2 : 1) * (s.frame_mbs_only ? 1 : 2);
		s.crop_left = cl * cx;
		s.crop_right = cr * cx;
		s.crop_top = ct * cy;
		s.crop_bottom = cb * cy;
	}
	if (bits.u(1)) /* vui_parameters_present_flag */
		parse_vui(&s);
	if (bits.err && !s.mb_width)
		return false;
	s.valid = true;
	table[id] = s;
	return true;
}

static bool parse_pps(H264Pps* table, const H264Sps* spss, const uint8_t* nal, size_t len) {
	bits.load(nal, len, RBSP_MAX);
	H264Pps p;
	memset(&p, 0, sizeof(p));
	uint32_t id = bits.ue();
	uint32_t sps_id = bits.ue();
	if (id >= H264_MAX_PPS || sps_id >= H264_MAX_SPS || !spss[sps_id].valid)
		return false;
	const H264Sps* s = &spss[sps_id];
	p.sps_id = (uint8_t)sps_id;
	p.entropy_coding_mode = bits.u(1);
	p.bottom_field_pic_order_in_frame_present = bits.u(1);
	if (bits.ue() != 0) /* num_slice_groups_minus1: FMO is Baseline-only and rare */
		return false;
	p.num_ref_idx_l0_default = (uint8_t)(bits.ue() + 1);
	p.num_ref_idx_l1_default = (uint8_t)(bits.ue() + 1);
	p.weighted_pred = bits.u(1);
	p.weighted_bipred_idc = (uint8_t)bits.u(2);
	p.pic_init_qp = (int8_t)(26 + bits.se());
	bits.se(); /* pic_init_qs_minus26 */
	p.chroma_qp_index_offset = (int8_t)bits.se();
	p.deblocking_filter_control_present = bits.u(1);
	p.constrained_intra_pred = bits.u(1);
	p.redundant_pic_cnt_present = bits.u(1);
	p.second_chroma_qp_index_offset = p.chroma_qp_index_offset;
	/* the sequence's lists unless the picture has its own */
	memcpy(p.scaling_4x4, (void*)s->scaling_4x4, sizeof(p.scaling_4x4));
	memcpy(p.scaling_8x8, (void*)s->scaling_8x8, sizeof(p.scaling_8x8));
	if (bits.more_rbsp_data()) {
		p.transform_8x8_mode = bits.u(1);
		p.scaling_matrix_present = bits.u(1);
		if (p.scaling_matrix_present) {
			int n8 = p.transform_8x8_mode ? (s->chroma_format_idc == 3 ? 6 : 2) : 0;
			/* rule A when the sequence has no lists, else rule B */
			scaling_matrix(p.scaling_4x4, p.scaling_8x8, n8, s->scaling_matrix_present ? s : NULL);
		}
		p.second_chroma_qp_index_offset = (int8_t)bits.se();
	}
	if (bits.err)
		return false;
	p.valid = true;
	table[id] = p;
	return true;
}

/* ---- the decoded picture buffer ---- */

H264Stream::H264Stream() {
	memset(sps, 0, sizeof(sps));
	memset(pps, 0, sizeof(pps));
	memset(dpb, 0, sizeof(dpb));
	dpb_size = 1;
	num_reorder = 0;
	nbuffers = 0;
	showing = -1;
	active_sps_id = -1;
	outq_n = 0;
	cur_valid = false;
	prev_poc_msb = prev_poc_lsb = 0;
	prev_frame_num_offset = prev_frame_num = prev_ref_frame_num = 0;
	prev_had_mmco5 = prev_ref_had_mmco5 = false;
	prev_ref_top_poc = 0;
	max_long_term_frame_idx = -1;
}

bool H264Stream::parameter_set(const uint8_t* nal, size_t len) {
	if (len < 2)
		return false;
	int type = nal[0] & 0x1F;
	if (type == 7)
		return parse_sps(sps, nal, len);
	if (type == 8)
		return parse_pps(pps, sps, nal, len);
	return false;
}

const H264Sps* H264Stream::active_sps() const {
	return active_sps_id >= 0 ? &sps[active_sps_id] : NULL;
}

/* A.3.1 item h, Table A-1: MaxDpbMbs by level */
static int max_dpb_frames(const H264Sps* s) {
	int level = s->level_idc;
	uint32_t mbs;
	if (level == 9 || (level == 11 && s->constraint_set3 && s->profile_idc <= 77))
		mbs = 396; /* level 1b */
	else if (level <= 10)
		mbs = 396;
	else if (level <= 11)
		mbs = 900;
	else if (level <= 20)
		mbs = 2376;
	else if (level <= 21)
		mbs = 4752;
	else if (level <= 30)
		mbs = 8100;
	else if (level <= 31)
		mbs = 18000;
	else if (level <= 32)
		mbs = 20480;
	else if (level <= 41)
		mbs = 32768;
	else if (level <= 42)
		mbs = 34816;
	else if (level <= 50)
		mbs = 110400;
	else
		mbs = 184320;
	int n = (int)(mbs / ((uint32_t)s->mb_width * s->mb_height));
	if (s->max_dec_frame_buffering >= 0)
		n = s->max_dec_frame_buffering;
	if (n < s->max_num_ref_frames)
		n = s->max_num_ref_frames;
	if (n < 1)
		n = 1;
	if (n > 16)
		n = 16;
	return n;
}

int H264Stream::buffers_needed() const {
	int n = dpb_size + 3;
	return n > H264_MAX_BUFFERS ? H264_MAX_BUFFERS : n;
}

void H264Stream::set_buffers(int n) {
	nbuffers = n > H264_MAX_BUFFERS ? H264_MAX_BUFFERS : n;
}

void H264Stream::set_showing(int b) {
	showing = b;
}

int H264Stream::dpb_fullness() const {
	int n = 0;
	for (int i = 0; i < VPU_H264_DPB; i++)
		if (dpb[i].used)
			n++;
	return n;
}

bool H264Stream::buffer_free(int b) const {
	if (b == showing)
		return false;
	for (int i = 0; i < VPU_H264_DPB; i++)
		if (dpb[i].used && dpb[i].buffer == b)
			return false;
	for (int i = 0; i < outq_n; i++)
		if (outq[i] == b)
			return false;
	return true;
}

/* C.4.5.3 "bumping": the picture with the smallest POC goes out */
void H264Stream::output_one() {
	int best = -1;
	for (int i = 0; i < VPU_H264_DPB; i++)
		if (dpb[i].used && dpb[i].needed_for_output && (best < 0 || dpb[i].poc < dpb[best].poc))
			best = i;
	if (best < 0)
		return;
	if (outq_n < (int)(sizeof(outq) / sizeof(outq[0]))) {
		outq[outq_n] = dpb[best].buffer;
		outq_tag[outq_n] = dpb[best].tag;
		outq_n++;
	}
	dpb[best].needed_for_output = false;
	if (!dpb[best].short_ref && !dpb[best].long_ref)
		dpb[best].used = false;
}

void H264Stream::remove_unused() {
	for (int i = 0; i < VPU_H264_DPB; i++)
		if (dpb[i].used && !dpb[i].short_ref && !dpb[i].long_ref && !dpb[i].needed_for_output)
			dpb[i].used = false;
}

void H264Stream::bump(bool all) {
	(void)all;
	while (1) {
		bool any = false;
		for (int i = 0; i < VPU_H264_DPB; i++)
			if (dpb[i].used && dpb[i].needed_for_output)
				any = true;
		if (!any)
			break;
		output_one();
	}
}

bool H264Stream::next_output(int* buffer, uint64_t* tag) {
	if (!outq_n)
		return false;
	*buffer = outq[0];
	*tag = outq_tag[0];
	for (int i = 1; i < outq_n; i++) {
		outq[i - 1] = outq[i];
		outq_tag[i - 1] = outq_tag[i];
	}
	outq_n--;
	return true;
}

void H264Stream::flush() {
	bump(true);
	for (int i = 0; i < VPU_H264_DPB; i++)
		dpb[i].used = false;
}

/* 8.2.5.3: the oldest short-term reference goes when the buffer is full */
void H264Stream::mark_sliding_window(const H264Sps* s) {
	int nshort = 0, nlong = 0;
	for (int i = 0; i < VPU_H264_DPB; i++) {
		if (!dpb[i].used)
			continue;
		nshort += dpb[i].short_ref;
		nlong += dpb[i].long_ref;
	}
	int max = s->max_num_ref_frames > 1 ? s->max_num_ref_frames : 1;
	while (nshort > 0 && nshort + nlong >= max) {
		int oldest = -1;
		for (int i = 0; i < VPU_H264_DPB; i++)
			if (dpb[i].used && dpb[i].short_ref &&
				(oldest < 0 || dpb[i].frame_num_wrap < dpb[oldest].frame_num_wrap))
				oldest = i;
		dpb[oldest].short_ref = false;
		nshort--;
	}
}

/* 8.2.5.4: memory_management_control_operation for frames */
void H264Stream::mark_mmco(const H264Sps* s) {
	(void)s;
	int32_t curr_pic_num = (int32_t)cur.frame_num;
	for (int k = 0; k < cur_mmco_n; k++) {
		const H264Mmco* m = &cur_mmco[k];
		switch (m->op) {
		case 1: {
			int32_t pic_num = curr_pic_num - (int32_t)(m->diff_pic_nums_minus1 + 1);
			for (int i = 0; i < VPU_H264_DPB; i++)
				if (dpb[i].used && dpb[i].short_ref && dpb[i].frame_num_wrap == pic_num)
					dpb[i].short_ref = false;
			break;
		}
		case 2:
			for (int i = 0; i < VPU_H264_DPB; i++)
				if (dpb[i].used && dpb[i].long_ref &&
					dpb[i].long_term_frame_idx == m->long_term_pic_num)
					dpb[i].long_ref = false;
			break;
		case 3: {
			int32_t pic_num = curr_pic_num - (int32_t)(m->diff_pic_nums_minus1 + 1);
			for (int i = 0; i < VPU_H264_DPB; i++)
				if (dpb[i].used && dpb[i].long_ref &&
					dpb[i].long_term_frame_idx == m->long_term_frame_idx)
					dpb[i].long_ref = false;
			for (int i = 0; i < VPU_H264_DPB; i++)
				if (dpb[i].used && dpb[i].short_ref && dpb[i].frame_num_wrap == pic_num) {
					dpb[i].short_ref = false;
					dpb[i].long_ref = true;
					dpb[i].long_term_frame_idx = m->long_term_frame_idx;
				}
			break;
		}
		case 4:
			max_long_term_frame_idx = (int32_t)m->max_long_term_frame_idx_plus1 - 1;
			for (int i = 0; i < VPU_H264_DPB; i++)
				if (dpb[i].used && dpb[i].long_ref &&
					(int32_t)dpb[i].long_term_frame_idx > max_long_term_frame_idx)
					dpb[i].long_ref = false;
			break;
		case 5:
			for (int i = 0; i < VPU_H264_DPB; i++)
				dpb[i].short_ref = dpb[i].long_ref = false;
			max_long_term_frame_idx = -1;
			break;
		case 6:
			for (int i = 0; i < VPU_H264_DPB; i++)
				if (dpb[i].used && dpb[i].long_ref &&
					dpb[i].long_term_frame_idx == m->long_term_frame_idx)
					dpb[i].long_ref = false;
			cur.long_ref = true;
			cur.long_term_frame_idx = m->long_term_frame_idx;
			break;
		}
	}
}

/* ---- one picture ---- */

static int cmp_desc_wrap(const H264Pic* a, const H264Pic* b) {
	return b->frame_num_wrap - a->frame_num_wrap;
}

/* insertion sort of slot indices by a comparison */
static void sort_slots(uint8_t* idx, int n, const H264Pic* d, int (*cmp)(const H264Pic*, const H264Pic*)) {
	for (int i = 1; i < n; i++) {
		uint8_t v = idx[i];
		int j = i - 1;
		while (j >= 0 && cmp(&d[idx[j]], &d[v]) > 0) {
			idx[j + 1] = idx[j];
			j--;
		}
		idx[j + 1] = v;
	}
}

static int cmp_lt(const H264Pic* a, const H264Pic* b) {
	return (int)a->long_term_frame_idx - (int)b->long_term_frame_idx;
}
static int cmp_poc_desc(const H264Pic* a, const H264Pic* b) {
	return b->poc - a->poc;
}
static int cmp_poc_asc(const H264Pic* a, const H264Pic* b) {
	return a->poc - b->poc;
}

bool H264Stream::begin_picture(const uint8_t* nal, size_t len, uint64_t tag, vpu_h264_frame_t* f,
							   int dpb_buffers[VPU_H264_DPB], int* out_buffer, const char** why) {
	*why = "";
	cur_valid = false;
	if (len < 2) {
		*why = "empty slice";
		return false;
	}
	uint8_t nal_ref_idc = (nal[0] >> 5) & 3;
	uint8_t nal_type = nal[0] & 0x1F;
	bool idr = nal_type == 5;
	bits.load(nal, len, 4096);

	/* 7.3.3 slice_header() */
	bits.ue(); /* first_mb_in_slice */
	uint32_t slice_type = bits.ue() % 5;
	uint32_t pps_id = bits.ue();
	if (pps_id >= H264_MAX_PPS || !pps[pps_id].valid) {
		*why = "slice names an unknown PPS";
		return false;
	}
	const H264Pps* p = &pps[pps_id];
	const H264Sps* s = &sps[p->sps_id];
	if (!s->valid) {
		*why = "slice names an unknown SPS";
		return false;
	}
	if (!s->frame_mbs_only) {
		*why = "interlaced (field / MBAFF) coding";
		return false;
	}
	if (s->chroma_format_idc > 1 || s->separate_colour_plane) {
		*why = "4:2:2 / 4:4:4 chroma";
		return false;
	}
	if (s->bit_depth_luma != 8 || s->bit_depth_chroma != 8) {
		*why = "more than 8 bits per sample";
		return false;
	}
	if (s->mb_width > 120 || s->mb_height > 68) {
		*why = "larger than 1920x1088";
		return false;
	}
	uint32_t frame_num = bits.u(s->log2_max_frame_num);
	uint32_t idr_pic_id = 0;
	if (idr)
		idr_pic_id = bits.ue();
	size_t poc_start = bits.pos;
	uint32_t poc_lsb = 0;
	int32_t delta_bottom = 0, delta0 = 0, delta1 = 0;
	if (s->poc_type == 0) {
		poc_lsb = bits.u(s->log2_max_poc_lsb);
		if (p->bottom_field_pic_order_in_frame_present)
			delta_bottom = bits.se();
	} else if (s->poc_type == 1 && !s->delta_pic_order_always_zero) {
		delta0 = bits.se();
		if (p->bottom_field_pic_order_in_frame_present)
			delta1 = bits.se();
	}
	uint32_t poc_bits = (uint32_t)(bits.pos - poc_start);
	if (p->redundant_pic_cnt_present)
		bits.ue();
	if (slice_type == 1) /* B */
		bits.u(1);		 /* direct_spatial_mv_pred_flag */
	uint32_t n_l0 = p->num_ref_idx_l0_default, n_l1 = p->num_ref_idx_l1_default;
	if (slice_type == 0 || slice_type == 3 || slice_type == 1) {
		if (bits.u(1)) { /* num_ref_idx_active_override_flag */
			n_l0 = bits.ue() + 1;
			if (slice_type == 1)
				n_l1 = bits.ue() + 1;
		}
	}
	/* 7.3.3.1 ref_pic_list_modification() */
	for (int l = 0; l < (slice_type == 1 ? 2 : 1); l++) {
		if (slice_type == 2 || slice_type == 4)
			break;
		if (bits.u(1)) {
			for (int k = 0; k < 64 && !bits.err; k++) {
				uint32_t idc = bits.ue();
				if (idc == 3)
					break;
				bits.ue();
			}
		}
	}
	/* 7.3.3.2 pred_weight_table() */
	if ((p->weighted_pred && (slice_type == 0 || slice_type == 3)) ||
		(p->weighted_bipred_idc == 1 && slice_type == 1)) {
		bits.ue();
		bool chroma = s->chroma_format_idc != 0;
		if (chroma)
			bits.ue();
		for (int l = 0; l < (slice_type == 1 ? 2 : 1); l++) {
			uint32_t n = l ? n_l1 : n_l0;
			for (uint32_t i = 0; i < n && i < 32; i++) {
				if (bits.u(1)) {
					bits.se();
					bits.se();
				}
				if (chroma && bits.u(1)) {
					bits.se();
					bits.se();
					bits.se();
					bits.se();
				}
			}
		}
	}
	/* 7.3.3.3 dec_ref_pic_marking() */
	size_t mark_start = bits.pos;
	cur_no_output_of_prior = false;
	cur_long_term_ref = false;
	cur_adaptive = false;
	cur_mmco_n = 0;
	cur_has_mmco5 = false;
	if (nal_ref_idc) {
		if (idr) {
			cur_no_output_of_prior = bits.u(1);
			cur_long_term_ref = bits.u(1);
		} else {
			cur_adaptive = bits.u(1);
			if (cur_adaptive) {
				while (cur_mmco_n < 66 && !bits.err) {
					H264Mmco m;
					memset(&m, 0, sizeof(m));
					m.op = bits.ue();
					if (m.op == 0)
						break;
					if (m.op == 1 || m.op == 3)
						m.diff_pic_nums_minus1 = bits.ue();
					if (m.op == 2)
						m.long_term_pic_num = bits.ue();
					if (m.op == 3 || m.op == 6)
						m.long_term_frame_idx = bits.ue();
					if (m.op == 4)
						m.max_long_term_frame_idx_plus1 = bits.ue();
					if (m.op == 5)
						cur_has_mmco5 = true;
					cur_mmco[cur_mmco_n++] = m;
				}
			}
		}
	}
	uint32_t mark_bits = (uint32_t)(bits.pos - mark_start);
	if (bits.err) {
		*why = "slice header cut short";
		return false;
	}

	/* a new sequence (size or buffering) after an IDR: what the old one
	 * holds goes out first */
	int sps_id = p->sps_id;
	if (idr || active_sps_id < 0) {
		if (active_sps_id >= 0 && (sps[active_sps_id].mb_width != s->mb_width ||
								   sps[active_sps_id].mb_height != s->mb_height))
			flush();
		active_sps_id = sps_id;
		dpb_size = max_dpb_frames(s);
		if (s->max_num_reorder_frames >= 0)
			num_reorder = s->max_num_reorder_frames;
		else
			num_reorder = (s->profile_idc == 66 || s->constraint_set3) ? 0 : dpb_size;
	} else if (sps_id != active_sps_id) {
		*why = "SPS changed without an IDR";
		return false;
	}

	if (idr) {
		/* C.4.4: prior pictures out (or dropped), every reference gone */
		if (cur_no_output_of_prior) {
			for (int i = 0; i < VPU_H264_DPB; i++)
				dpb[i].used = false;
		} else {
			flush();
		}
		prev_poc_msb = prev_poc_lsb = 0;
		prev_frame_num_offset = prev_frame_num = prev_ref_frame_num = 0;
		prev_had_mmco5 = prev_ref_had_mmco5 = false;
		max_long_term_frame_idx = -1;
	}

	/* 8.2.1 picture order count */
	uint32_t max_frame_num = 1u << s->log2_max_frame_num;
	memset(&cur, 0, sizeof(cur));
	cur.frame_num = frame_num;
	uint32_t frame_num_offset = 0;
	if (s->poc_type == 0) {
		int32_t prev_msb = prev_poc_msb, prev_lsb = prev_poc_lsb;
		if (!idr && prev_ref_had_mmco5) {
			prev_msb = 0;
			prev_lsb = prev_ref_top_poc;
		}
		int32_t max_lsb = 1 << s->log2_max_poc_lsb;
		int32_t lsb = (int32_t)poc_lsb, msb;
		if (lsb < prev_lsb && prev_lsb - lsb >= max_lsb / 2)
			msb = prev_msb + max_lsb;
		else if (lsb > prev_lsb && lsb - prev_lsb > max_lsb / 2)
			msb = prev_msb - max_lsb;
		else
			msb = prev_msb;
		cur.poc_msb = msb;
		cur.top_poc = msb + lsb;
		cur.bottom_poc = cur.top_poc + delta_bottom;
	} else {
		uint32_t prev_offset = prev_had_mmco5 ? 0 : prev_frame_num_offset;
		if (idr)
			frame_num_offset = 0;
		else if (prev_frame_num > frame_num)
			frame_num_offset = prev_offset + max_frame_num;
		else
			frame_num_offset = prev_offset;
		if (s->poc_type == 1) {
			int32_t abs_frame_num =
				s->num_ref_frames_in_poc_cycle ? (int32_t)(frame_num_offset + frame_num) : 0;
			if (!nal_ref_idc && abs_frame_num > 0)
				abs_frame_num--;
			int32_t expected = 0;
			if (abs_frame_num > 0) {
				int32_t delta_cycle = 0;
				for (int i = 0; i < s->num_ref_frames_in_poc_cycle; i++)
					delta_cycle += s->offset_for_ref_frame[i];
				int32_t cycle_cnt = (abs_frame_num - 1) / s->num_ref_frames_in_poc_cycle;
				int32_t in_cycle = (abs_frame_num - 1) % s->num_ref_frames_in_poc_cycle;
				expected = cycle_cnt * delta_cycle;
				for (int i = 0; i <= in_cycle; i++)
					expected += s->offset_for_ref_frame[i];
			}
			if (!nal_ref_idc)
				expected += s->offset_for_non_ref_pic;
			cur.top_poc = expected + delta0;
			cur.bottom_poc = cur.top_poc + s->offset_for_top_to_bottom_field + delta1;
		} else {
			int32_t t = idr ? 0 : (int32_t)(2 * (frame_num_offset + frame_num)) - (nal_ref_idc ? 0 : 1);
			cur.top_poc = cur.bottom_poc = t;
		}
	}
	cur.poc = cur.top_poc < cur.bottom_poc ? cur.top_poc : cur.bottom_poc;
	cur.tag = tag;
	cur_idr = idr;
	cur_ref = nal_ref_idc != 0;
	cur_sps = sps_id;

	/* a frame buffer nothing holds (the caller takes every picture
	 * next_output offers before the next one begins) */
	int buf = -1;
	remove_unused();
	for (int b = 0; b < nbuffers && buf < 0; b++)
		if (buffer_free(b))
			buf = b;
	if (buf < 0) {
		*why = "no free frame buffer";
		return false;
	}
	cur.buffer = buf;
	*out_buffer = buf;

	/* FrameNumWrap of the short-term references (8.2.4.1) */
	for (int i = 0; i < VPU_H264_DPB; i++)
		if (dpb[i].used && dpb[i].short_ref)
			dpb[i].frame_num_wrap = dpb[i].frame_num > frame_num
										? (int32_t)dpb[i].frame_num - (int32_t)max_frame_num
										: (int32_t)dpb[i].frame_num;

	/* the hardware's view: reference pictures by slot */
	memset(f, 0, sizeof(*f));
	uint8_t sref[VPU_H264_DPB], lref[VPU_H264_DPB];
	int ns = 0, nl = 0;
	for (int i = 0; i < VPU_H264_DPB; i++) {
		dpb_buffers[i] = -1;
		if (!dpb[i].used || (!dpb[i].short_ref && !dpb[i].long_ref))
			continue;
		dpb_buffers[i] = dpb[i].buffer;
		f->dpb[i].top_poc = dpb[i].top_poc;
		f->dpb[i].bottom_poc = dpb[i].bottom_poc;
		f->dpb[i].flags = VPU_DPB_REF | (dpb[i].long_ref ? VPU_DPB_LONG_TERM : 0);
		f->dpb[i].frame_num =
			(uint16_t)(dpb[i].long_ref ? dpb[i].long_term_frame_idx : dpb[i].frame_num);
		if (dpb[i].long_ref)
			lref[nl++] = (uint8_t)i;
		else
			sref[ns++] = (uint8_t)i;
	}
	sort_slots(lref, nl, dpb, cmp_lt);

	/* 8.2.4.2.1 P: short-term by PicNum descending, then long-term */
	uint8_t list[VPU_H264_DPB];
	int n = 0;
	memcpy(list, sref, (size_t)ns);
	sort_slots(list, ns, dpb, cmp_desc_wrap);
	n = ns;
	for (int i = 0; i < nl; i++)
		list[n++] = lref[i];
	memcpy(f->list_p, list, (size_t)n);

	/* 8.2.4.2.3 B: before the current picture (descending POC), after it
	 * (ascending), then long-term; list 1 the other way round */
	uint8_t before[VPU_H264_DPB], after[VPU_H264_DPB];
	int nb = 0, na = 0;
	for (int i = 0; i < ns; i++) {
		if (dpb[sref[i]].poc < cur.poc)
			before[nb++] = sref[i];
		else
			after[na++] = sref[i];
	}
	sort_slots(before, nb, dpb, cmp_poc_desc);
	sort_slots(after, na, dpb, cmp_poc_asc);
	n = 0;
	for (int i = 0; i < nb; i++)
		f->list_b0[n++] = before[i];
	for (int i = 0; i < na; i++)
		f->list_b0[n++] = after[i];
	for (int i = 0; i < nl; i++)
		f->list_b0[n++] = lref[i];
	n = 0;
	for (int i = 0; i < na; i++)
		f->list_b1[n++] = after[i];
	for (int i = 0; i < nb; i++)
		f->list_b1[n++] = before[i];
	for (int i = 0; i < nl; i++)
		f->list_b1[n++] = lref[i];
	if (n > 1 && !memcmp(f->list_b0, f->list_b1, (size_t)n)) {
		uint8_t t = f->list_b1[0];
		f->list_b1[0] = f->list_b1[1];
		f->list_b1[1] = t;
	}

	/* the parameter sets and this picture */
	f->profile_idc = s->profile_idc;
	f->chroma_format_idc = s->chroma_format_idc;
	f->max_num_ref_frames = s->max_num_ref_frames;
	f->log2_max_frame_num = s->log2_max_frame_num;
	f->mb_width = s->mb_width;
	f->mb_height = s->mb_height;
	f->sps_flags = (s->frame_mbs_only ? VPU_SPS_FRAME_MBS_ONLY : 0) |
				   (s->direct_8x8_inference ? VPU_SPS_DIRECT_8X8 : 0);
	f->pps_flags = (p->entropy_coding_mode ? VPU_PPS_CABAC : 0) |
				   (p->weighted_pred ? VPU_PPS_WEIGHTED_PRED : 0) |
				   (p->constrained_intra_pred ? VPU_PPS_CONST_INTRA : 0) |
				   (p->deblocking_filter_control_present ? VPU_PPS_DEBLOCK_CONTROL : 0) |
				   (p->redundant_pic_cnt_present ? VPU_PPS_REDUNDANT_PIC_CNT : 0) |
				   (p->transform_8x8_mode ? VPU_PPS_TRANSFORM_8X8 : 0) |
				   ((s->scaling_matrix_present || p->scaling_matrix_present)
						? VPU_PPS_SCALING_MATRIX
						: 0);
	f->pps_id = (uint8_t)pps_id;
	f->weighted_bipred_idc = p->weighted_bipred_idc;
	f->num_ref_idx_l0_default = p->num_ref_idx_l0_default;
	f->num_ref_idx_l1_default = p->num_ref_idx_l1_default;
	f->pic_init_qp = p->pic_init_qp;
	f->chroma_qp_index_offset = p->chroma_qp_index_offset;
	f->second_chroma_qp_index_offset = p->second_chroma_qp_index_offset;
	f->nal_ref_idc = nal_ref_idc;
	f->pic_flags = idr ? VPU_PIC_IDR : 0;
	f->frame_num = (uint16_t)frame_num;
	f->idr_pic_id = (uint16_t)idr_pic_id;
	f->ref_pic_marking_bits = (uint16_t)mark_bits;
	f->poc_bits = (uint16_t)poc_bits;
	f->top_poc = cur.top_poc;
	f->bottom_poc = cur.bottom_poc;
	/* raster order for the hardware */
	for (int i = 0; i < 6; i++)
		for (int j = 0; j < 16; j++)
			f->scaling_4x4[i][zigzag4[j]] = p->scaling_4x4[i][j];
	for (int i = 0; i < 2; i++)
		for (int j = 0; j < 64; j++)
			f->scaling_8x8[i][zigzag8[j]] = p->scaling_8x8[i][j];

	/* the POC state the next picture derives from */
	prev_frame_num_offset = frame_num_offset;
	cur_valid = true;
	return true;
}

void H264Stream::end_picture(bool ok) {
	(void)ok;
	if (!cur_valid)
		return;
	cur_valid = false;
	const H264Sps* s = &sps[cur_sps];

	/* 8.2.5 reference marking */
	if (cur_ref) {
		if (cur_idr) {
			if (cur_long_term_ref) {
				cur.long_ref = true;
				cur.long_term_frame_idx = 0;
				max_long_term_frame_idx = 0;
			} else {
				max_long_term_frame_idx = -1;
			}
		} else if (cur_adaptive) {
			mark_mmco(s);
		} else {
			mark_sliding_window(s);
		}
		if (!cur.long_ref)
			cur.short_ref = true;
	}

	/* 8.2.1: after memory_management_control_operation 5 the picture
	 * counts from zero (and C.4.4: what was before it goes out) */
	if (cur_has_mmco5) {
		int32_t t = cur.poc;
		cur.top_poc -= t;
		cur.bottom_poc -= t;
		cur.poc = 0;
		remove_unused();
		bump(true);
	}

	/* the POC state for the next picture */
	if (cur_ref) {
		prev_ref_had_mmco5 = cur_has_mmco5;
		prev_poc_msb = cur_has_mmco5 ? 0 : cur.poc_msb;
		prev_poc_lsb = cur_has_mmco5 ? cur.top_poc : cur.top_poc - cur.poc_msb;
		prev_ref_top_poc = cur.top_poc;
		prev_ref_frame_num = cur_has_mmco5 ? 0 : cur.frame_num;
	}
	prev_had_mmco5 = cur_has_mmco5;
	prev_frame_num = cur_has_mmco5 ? 0 : cur.frame_num;
	if (cur_has_mmco5)
		prev_frame_num_offset = 0;

	/* C.4.5: room for the picture, then store it. A non-reference picture
	 * that comes before everything waiting goes straight out (C.4.5.2). */
	remove_unused();
	while (dpb_fullness() >= dpb_size) {
		if (!cur.short_ref && !cur.long_ref) {
			bool earlier = false;
			for (int i = 0; i < VPU_H264_DPB; i++)
				if (dpb[i].used && dpb[i].needed_for_output && dpb[i].poc < cur.poc)
					earlier = true;
			if (!earlier) {
				if (outq_n < (int)(sizeof(outq) / sizeof(outq[0]))) {
					outq[outq_n] = cur.buffer;
					outq_tag[outq_n] = cur.tag;
					outq_n++;
				}
				return;
			}
		}
		int before = dpb_fullness();
		output_one();
		remove_unused();
		if (dpb_fullness() == before)
			break; /* only references left: the stream exceeds its own limits */
	}
	int slot = -1;
	for (int i = 0; i < VPU_H264_DPB && slot < 0; i++)
		if (!dpb[i].used)
			slot = i;
	if (slot < 0) {
		/* no slot: drop the oldest picture rather than the stream */
		output_one();
		remove_unused();
		for (int i = 0; i < VPU_H264_DPB && slot < 0; i++)
			if (!dpb[i].used)
				slot = i;
		if (slot < 0)
			return;
	}
	cur.used = true;
	cur.needed_for_output = true;
	dpb[slot] = cur;

	/* output as soon as reordering allows */
	while (1) {
		int waiting = 0;
		for (int i = 0; i < VPU_H264_DPB; i++)
			if (dpb[i].used && dpb[i].needed_for_output)
				waiting++;
		if (waiting <= num_reorder)
			break;
		output_one();
	}
	remove_unused();
}
