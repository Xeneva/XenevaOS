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

#ifndef __VPU_IMX8MP_H__
#define __VPU_IMX8MP_H__

/*
 * i.MX8M Plus video decoders (vpu.dll):
 *
 *   main.cpp     bring-up (power check, identification, interrupt, self
 *                test), /dev/vpu, decoder buffers (contiguous, mapped
 *                into their process)
 *   g1_h264.cpp  H.264 on the Hantro G1: registers from a decode request
 *
 * The kernel powers VPUMIX and the decoders at boot (board code). Both
 * decoders address memory physically, 32 bit.
 */

#include <stdint.h>
#include <stddef.h>
#include <Drivers/vpu_ioctl.h>

#define G1_PHYS		  0x38300000ULL
#define G2_PHYS		  0x38310000ULL
#define VPU_REG_PAGES 16
#define G1_INTID	  (32 + 7) /* GIC SPI 7 */

/* G1 registers (a 32 bit word each) */
#define G1_ID			 0x000
#define G1_INTERRUPT	 0x004
#define G1_CONFIG		 0x008
#define G1_DEC_CTRL(n)	 (0x00C + 4 * (n)) /* 0 .. 6 */
#define G1_FWD_PIC(n)	 (0x028 + 4 * (n)) /* 0, 1 */
#define G1_ADDR_STR		 0x030
#define G1_ADDR_DST		 0x034
#define G1_ADDR_REF(n)	 (0x038 + 4 * (n)) /* 0 .. 15 */
#define G1_REF_PIC(n)	 (0x078 + 4 * (n)) /* 0 .. 7 */
#define G1_LT_REF		 0x098
#define G1_VALID_REF	 0x09C
#define G1_ADDR_QTABLE	 0x0A0
#define G1_ADDR_DIR_MV	 0x0A4
#define G1_BD_REF_PIC(n) (0x0A8 + 4 * (n)) /* 0 .. 4 */
#define G1_BD_P_REF_PIC	 0x0BC
#define G1_ERR_CONC		 0x0C0
#define G1_PRED_FLT		 0x0C4
#define G1_REF_BUF_CTRL	 0x0CC
#define G1_REF_BUF_CTRL2 0x0DC
#define G1_SOFT_RESET	 0x194

/* G1_INTERRUPT */
#define G1_INT_DEC_E   (1u << 0)
#define G1_INT_IRQ_DIS (1u << 4)
#define G1_INT_IRQ	   (1u << 8)
#define G1_INT_STATUS  (VPU_G1_RDY | VPU_G1_BUS | VPU_G1_BUFFER | VPU_G1_ERROR | VPU_G1_TIMEOUT)

/* G1_CONFIG */
#define G1_CFG_CLK_GATE (1u << 10)

typedef struct {
	volatile uint8_t* g1;
	volatile uint8_t* g2;
	uint32_t g1_id, g2_id;
	bool irq_live;
	volatile uint32_t irq_status;
	volatile bool waiting;
	uint64_t waiter_id;
	uint32_t irq_count;
	/* the auxiliary table the G1 reads (CABAC init, POCs, scaling lists) */
	uint64_t qtable_phys;
	uint8_t* qtable;
} vpu_dev_t;

extern vpu_dev_t vpu;

static inline uint32_t __read(uint32_t off) {
	return *(volatile uint32_t*)(vpu.g1 + off);
}

static inline void __write(uint32_t off, uint32_t v) {
	*(volatile uint32_t*)(vpu.g1 + off) = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

/* main.cpp */
uint64_t vpu_now_us();
void vpu_cache_clean(uint64_t phys, size_t bytes);
void vpu_cache_flush(uint64_t phys, size_t bytes); /* clean + invalidate */

/* g1_h264.cpp */
bool g1_h264_init();
/* the request's fields checked (not its buffers): false = refused */
bool g1_h264_valid(const vpu_h264_frame_t* f);
/* decode one picture with the buffers resolved to physical addresses
 * (ref_phys[i] 0 for empty slots); returns the G1's status bits, 0 when
 * it never finished */
uint32_t g1_h264_decode(const vpu_h264_frame_t* f, uint64_t stream_phys, uint64_t out_phys,
						const uint64_t ref_phys[VPU_H264_DPB]);
void g1_reset();

#endif
