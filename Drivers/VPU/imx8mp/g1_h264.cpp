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
 * H.264 on the Hantro G1, stateless: the caller parsed the parameter sets
 * and the first slice header, keeps the decoded picture buffer and built
 * the initial reference lists (vpu_h264_frame_t); this writes them into
 * the decoder's registers and its auxiliary table, and the G1 parses and
 * decodes the slices themselves (the stream keeps its start codes).
 *
 * The auxiliary table ("qtable", physically contiguous):
 *   CABAC init     460 contexts x {I, cabac_init_idc 0..2}, 16 bit each:
 *                  m << 8 | n (low byte, two's complement), two contexts
 *                  per 32 bit word, the first in the high half
 *   POCs           34 words: top / bottom POC of the 16 DPB slots, then
 *                  the current picture's (frame: POC, 0)
 *   scaling lists  6 x 16 (4x4) then 2 x 64 (8x8) bytes, raster order, each
 *                  4 bytes in reverse order
 *
 * Reference slots: valid / long-term bit maps with slot 0 in bit 31, the
 * frame_num (or LongTermFrameIdx) of two slots per register, the initial
 * P, B0 and B1 lists as 5 bit slot numbers, the slots' frame buffers (an
 * empty slot names the output buffer). The decoded picture is NV12 with
 * the motion vectors later pictures use stored after it (direct MV).
 */

#include <aurora.h>
#include <string.h>
#include <Drivers/uart.h>
#include <Hal/sched.h>
#include <bordoisila_io.h>
#include "vpu.h"
#include "cabac_init.h"

#define QT_CABAC_WORDS (CABAC_CONTEXTS * 2) /* 4 sets x 460 x 16 bit */
#define QT_POC_OFFSET  (QT_CABAC_WORDS * 4)
#define QT_POC_WORDS   34
#define QT_SCALING_OFF (QT_POC_OFFSET + QT_POC_WORDS * 4)
#define QT_BYTES	   (QT_SCALING_OFF + 6 * 16 + 2 * 64)

#define REF_BIT(i) (1u << (31 - (i)))

#define G1_SPIN_US	   50
#define G1_TIMEOUT_MS 500

bool g1_h264_init() {
	if (!vpu.qtable)
		return false;
	uint32_t* w = (uint32_t*)vpu.qtable;
	for (int i = 0; i < QT_CABAC_WORDS; i++) {
		uint32_t e[2];
		for (int k = 0; k < 2; k++) {
			int idx = 2 * i + k; /* set-major: set * 460 + context */
			int set = idx / CABAC_CONTEXTS, ctx = idx % CABAC_CONTEXTS;
			uint8_t m = (uint8_t)cabac_init_mn[ctx][set][0];
			uint8_t n = (uint8_t)cabac_init_mn[ctx][set][1];
			e[k] = ((uint32_t)m << 8) | n;
		}
		w[i] = (e[0] << 16) | e[1];
	}
	return true;
}

static int32_t iabs(int32_t v) {
	return v < 0 ? -v : v;
}

bool g1_h264_valid(const vpu_h264_frame_t* f) {
	if (!f->mb_width || f->mb_width > 120 || !f->mb_height || f->mb_height > 68)
		return false;
	if (f->log2_max_frame_num < 4 || f->log2_max_frame_num > 16 || f->chroma_format_idc > 1)
		return false;
	if (!(f->sps_flags & VPU_SPS_FRAME_MBS_ONLY) || f->max_num_ref_frames > 16)
		return false;
	if (f->weighted_bipred_idc > 2 || !f->num_ref_idx_l0_default || f->num_ref_idx_l0_default > 32 ||
		!f->num_ref_idx_l1_default || f->num_ref_idx_l1_default > 32)
		return false;
	if (f->pic_init_qp < 0 || f->pic_init_qp > 51 || f->ref_pic_marking_bits > 0x7FF)
		return false;
	for (int i = 0; i < 16; i++)
		if (f->list_p[i] > 15 || f->list_b0[i] > 15 || f->list_b1[i] > 15)
			return false;
	return true;
}

void g1_reset() {
	__write(G1_INTERRUPT, G1_INT_IRQ_DIS);
	__write(G1_CONFIG, G1_CFG_CLK_GATE);
	__write(G1_SOFT_RESET, 1);
}

static uint64_t now_ms() {
	return vpu_now_us() / 1000ULL;
}

/* until the decoder reports (interrupt or register), up to the timeout */
static uint32_t wait_done() {
	uint32_t st = 0;
	uint64_t t0 = vpu_now_us();
	while (vpu_now_us() - t0 < G1_SPIN_US) {
		st = __read(G1_INTERRUPT);
		if (st & G1_INT_IRQ)
			return st;
	}
	AuThread* self = AuGetCurrentThread();
	uint64_t deadline = now_ms() + G1_TIMEOUT_MS;
	if (self && vpu.irq_live) {
		vpu.waiter_id = self->thread_id;
		self->blocked_on_poll = 1;
		vpu.waiting = true;
	}
	while (1) {
		uint32_t got = __atomic_load_n(&vpu.irq_status, __ATOMIC_ACQUIRE);
		if (got & G1_INT_IRQ) {
			st = got;
			break;
		}
		st = __read(G1_INTERRUPT);
		if (st & G1_INT_IRQ)
			break;
		uint64_t now = now_ms();
		if (now >= deadline) {
			st = 0;
			break;
		}
		if (self && vpu.irq_live)
			AuSchedYieldMs(deadline - now);
	}
	vpu.waiting = false;
	if (self)
		self->blocked_on_poll = 0;
	return st;
}

uint32_t g1_h264_decode(const vpu_h264_frame_t* f, uint64_t stream_phys, uint64_t out_phys,
						const uint64_t ref_phys[VPU_H264_DPB]) {
	uint32_t mbs = (uint32_t)f->mb_width * f->mb_height;
	int32_t cur_poc = f->top_poc < f->bottom_poc ? f->top_poc : f->bottom_poc;
	bool high = f->profile_idc > 66;

	/* the table: POCs and scaling lists (the CABAC part never changes) */
	uint32_t* poc = (uint32_t*)(vpu.qtable + QT_POC_OFFSET);
	for (int i = 0; i < VPU_H264_DPB; i++) {
		poc[2 * i] = (uint32_t)f->dpb[i].top_poc;
		poc[2 * i + 1] = (uint32_t)f->dpb[i].bottom_poc;
	}
	poc[32] = (uint32_t)cur_poc;
	poc[33] = 0;
	if (f->pps_flags & VPU_PPS_SCALING_MATRIX) {
		uint8_t* d = vpu.qtable + QT_SCALING_OFF;
		const uint8_t* s4 = &f->scaling_4x4[0][0];
		const uint8_t* s8 = &f->scaling_8x8[0][0];
		for (int i = 0; i < 6 * 16; i += 4)
			for (int k = 0; k < 4; k++)
				d[i + k] = s4[i + 3 - k];
		for (int i = 0; i < 2 * 64; i += 4)
			for (int k = 0; k < 4; k++)
				d[6 * 16 + i + k] = s8[i + 3 - k];
	}
	vpu_cache_clean(vpu.qtable_phys, QT_BYTES);

	/* control 0..6 */
	uint32_t r = 0xFF; /* AXI write ID: generated */
	if (high) {
		r |= 1u << 9; /* POC table in use */
		if (f->nal_ref_idc)
			r |= 1u << 12; /* write the motion vectors */
	}
	r |= 1u << 19; /* a frame is "top field first" */
	__write(G1_DEC_CTRL(0), r);
	__write(G1_DEC_CTRL(1), ((uint32_t)f->mb_width << 23) | ((uint32_t)(f->mb_height & 0xFF) << 11) |
								(f->max_num_ref_frames & 0x1F));
	r = (((uint32_t)f->chroma_qp_index_offset & 0x1F) << 19) |
		(((uint32_t)f->second_chroma_qp_index_offset & 0x1F) << 14);
	if (f->pps_flags & VPU_PPS_SCALING_MATRIX)
		r |= 1u << 24;
	__write(G1_DEC_CTRL(2), r);
	__write(G1_DEC_CTRL(3), (1u << 31) | ((uint32_t)(f->pic_init_qp & 0x3F) << 25) |
								(f->stream_bytes & 0xFFFFFF));
	r = ((uint32_t)(f->log2_max_frame_num & 0x1F) << 16) | f->frame_num |
		((uint32_t)(f->weighted_bipred_idc & 3) << 26);
	if (f->pps_flags & VPU_PPS_CABAC)
		r |= 1u << 31;
	if (f->profile_idc >= 100 && f->chroma_format_idc == 0)
		r |= 1u << 30; /* monochrome */
	if (f->sps_flags & VPU_SPS_DIRECT_8X8)
		r |= 1u << 29;
	if (f->pps_flags & VPU_PPS_WEIGHTED_PRED)
		r |= 1u << 28;
	__write(G1_DEC_CTRL(4), r);
	r = ((uint32_t)(f->ref_pic_marking_bits & 0x7FF) << 17) | f->idr_pic_id;
	if (f->pps_flags & VPU_PPS_CONST_INTRA)
		r |= 1u << 31;
	if (f->pps_flags & VPU_PPS_DEBLOCK_CONTROL)
		r |= 1u << 30;
	if (f->pps_flags & VPU_PPS_REDUNDANT_PIC_CNT)
		r |= 1u << 29;
	if (f->pps_flags & VPU_PPS_TRANSFORM_8X8)
		r |= 1u << 28;
	if (f->pic_flags & VPU_PIC_IDR)
		r |= 1u << 16;
	__write(G1_DEC_CTRL(5), r);
	__write(G1_DEC_CTRL(6), ((uint32_t)f->pps_id << 24) |
								((uint32_t)(f->num_ref_idx_l1_default & 0x1F) << 19) |
								((uint32_t)(f->num_ref_idx_l0_default & 0x1F) << 14) |
								(f->poc_bits & 0xFF));
	__write(G1_ERR_CONC, 0);
	/* the 6 tap luma interpolation filter: 1, -5, 20 */
	__write(G1_PRED_FLT, (1u << 22) | ((uint32_t)(-5 & 0x3FF) << 12) | (20u << 2));
	__write(G1_REF_BUF_CTRL, 0);
	__write(G1_REF_BUF_CTRL2, 8); /* prefetch threshold */

	/* references */
	uint32_t valid = 0, lt = 0;
	for (int i = 0; i < VPU_H264_DPB; i++) {
		if (!(f->dpb[i].flags & VPU_DPB_REF) || !ref_phys[i])
			continue;
		valid |= REF_BIT(i);
		if (f->dpb[i].flags & VPU_DPB_LONG_TERM)
			lt |= REF_BIT(i);
	}
	__write(G1_VALID_REF, valid);
	__write(G1_LT_REF, lt);
	for (int i = 0; i < VPU_H264_DPB; i += 2) {
		uint32_t n0 = (valid & REF_BIT(i)) ? f->dpb[i].frame_num : 0;
		uint32_t n1 = (valid & REF_BIT(i + 1)) ? f->dpb[i + 1].frame_num : 0;
		__write(G1_REF_PIC(i / 2), n0 | (n1 << 16));
	}
	const uint8_t *b0 = f->list_b0, *b1 = f->list_b1, *p = f->list_p;
	for (int i = 0, n = 0; i < 15; i += 3, n++)
		__write(G1_BD_REF_PIC(n), (uint32_t)b0[i] | ((uint32_t)b1[i] << 5) |
									  ((uint32_t)b0[i + 1] << 10) | ((uint32_t)b1[i + 1] << 15) |
									  ((uint32_t)b0[i + 2] << 20) | ((uint32_t)b1[i + 2] << 25));
	__write(G1_BD_P_REF_PIC, (uint32_t)b0[15] | ((uint32_t)b1[15] << 5) | ((uint32_t)p[0] << 10) |
								 ((uint32_t)p[1] << 15) | ((uint32_t)p[2] << 20) |
								 ((uint32_t)p[3] << 25));
	for (int i = 4, n = 0; i < 16; i += 6, n++)
		__write(G1_FWD_PIC(n), (uint32_t)p[i] | ((uint32_t)p[i + 1] << 5) |
								   ((uint32_t)p[i + 2] << 10) | ((uint32_t)p[i + 3] << 15) |
								   ((uint32_t)p[i + 4] << 20) | ((uint32_t)p[i + 5] << 25));
	for (int i = 0; i < VPU_H264_DPB; i++) {
		uint64_t a = (valid & REF_BIT(i)) ? ref_phys[i] : out_phys;
		uint32_t flags = iabs(f->dpb[i].top_poc - cur_poc) < iabs(f->dpb[i].bottom_poc - cur_poc)
							 ? 1u
							 : 0u;
		__write(G1_ADDR_REF(i), (uint32_t)a | flags);
	}

	/* buffers */
	__write(G1_ADDR_STR, (uint32_t)stream_phys);
	__write(G1_ADDR_DST, (uint32_t)out_phys);
	if (high && f->nal_ref_idc) {
		uint32_t per_mb = (f->profile_idc >= 100 && f->chroma_format_idc == 0) ? 256 : 384;
		__write(G1_ADDR_DIR_MV, (uint32_t)(out_phys + (uint64_t)per_mb * mbs));
	}
	__write(G1_ADDR_QTABLE, (uint32_t)vpu.qtable_phys);

	/* go: AXI read ID generated, timeout, little endian in and out with
	 * 32 bit swapping (the G1's view of memory), bursts of 16, clock gating */
	__atomic_store_n(&vpu.irq_status, 0, __ATOMIC_RELEASE);
	__write(G1_CONFIG, (0xFFu << 24) | (1u << 23) | (1u << 22) | (1u << 21) | (1u << 20) |
						   (1u << 19) | G1_CFG_CLK_GATE | (1u << 8) | 16u);
	__write(G1_INTERRUPT, G1_INT_DEC_E);

	uint32_t st = wait_done();
	__write(G1_INTERRUPT, 0);
	__write(G1_CONFIG, G1_CFG_CLK_GATE);
	if (!st) {
		UARTDebugOut("[vpu]: G1 did not finish a picture (interrupt register %x) \r\n",
					 (uint64_t)__read(G1_INTERRUPT));
		g1_reset();
		return 0;
	}
	if (!(st & VPU_G1_RDY))
		g1_reset();
	return st & G1_INT_STATUS;
}
