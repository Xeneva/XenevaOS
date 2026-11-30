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

#ifndef __IHDA_H__
#define __IHDA_H__

/*
 * Intel High Definition Audio controller (ihda.dll), written from the
 * Intel HDA specification 1.0a. Controller side: ihda.cpp; codec side
 * (widget graph, output paths): codec.cpp.
 */

#include <stdint.h>

/* ---- controller registers (spec 3.3) ---- */
#define HDA_GCAP	  0x00
#define HDA_VMIN	  0x02
#define HDA_VMAJ	  0x03
#define HDA_GCTL	  0x08
#define HDA_WAKEEN	  0x0C
#define HDA_STATESTS  0x0E
#define HDA_INTCTL	  0x20
#define HDA_INTSTS	  0x24
#define HDA_CORBLBASE 0x40
#define HDA_CORBUBASE 0x44
#define HDA_CORBWP	  0x48
#define HDA_CORBRP	  0x4A
#define HDA_CORBCTL	  0x4C
#define HDA_CORBSTS	  0x4D
#define HDA_CORBSIZE  0x4E
#define HDA_RIRBLBASE 0x50
#define HDA_RIRBUBASE 0x54
#define HDA_RIRBWP	  0x58
#define HDA_RINTCNT	  0x5A
#define HDA_RIRBCTL	  0x5C
#define HDA_RIRBSTS	  0x5D
#define HDA_RIRBSIZE  0x5E

#define HDA_GCAP_64OK	  (1u << 0)
#define HDA_GCAP_ISS(g)	  (((g) >> 8) & 0xF)
#define HDA_GCAP_OSS(g)	  (((g) >> 12) & 0xF)
#define HDA_GCTL_CRST	  (1u << 0)
#define HDA_INTCTL_GIE	  (1u << 31)
#define HDA_CORBCTL_RUN	  (1u << 1)
#define HDA_CORBRP_RST	  (1u << 15)
#define HDA_RIRBCTL_RUN	  (1u << 1)
#define HDA_RIRBCTL_RINTCTL (1u << 0)
#define HDA_RIRBWP_RST	  (1u << 15)
#define HDA_RIRBSTS_CLEAR 0x05
#define HDA_RIRB_UNSOL	  (1u << 4) /* response extended: unsolicited */

/* ---- stream descriptors: input ones first, then output, then bidir ---- */
#define HDA_SD_BASE(i) (0x80 + (i) * 0x20)
#define HDA_SD_CTL	   0x00 /* 3 bytes, stream number in bits 23:20 */
#define HDA_SD_CTL2	   0x02
#define HDA_SD_STS	   0x03
#define HDA_SD_LPIB	   0x04
#define HDA_SD_CBL	   0x08
#define HDA_SD_LVI	   0x0C
#define HDA_SD_FMT	   0x12
#define HDA_SD_BDPL	   0x18
#define HDA_SD_BDPU	   0x1C

#define HDA_SDCTL_SRST	(1u << 0)
#define HDA_SDCTL_RUN	(1u << 1)
#define HDA_SDCTL_IOCE	(1u << 2)
#define HDA_SDSTS_BCIS	(1u << 2)
#define HDA_SDSTS_FIFOE (1u << 3)
#define HDA_SDSTS_DESE	(1u << 4)
#define HDA_SDSTS_ALL	(HDA_SDSTS_BCIS | HDA_SDSTS_FIFOE | HDA_SDSTS_DESE)

/* stream / converter format: 48 kHz base, x1, /1, 16 bit, 2 channels --
 * what the Aurora sound layer mixes (DeodhaiAudio) */
#define HDA_FMT_48K_S16_STEREO 0x0011
#define HDA_STREAM_TAG		   1

/* buffer descriptor list entry (spec 3.6.3) */
#pragma pack(push, 1)
typedef struct _hda_bdl_entry_ {
	uint64_t addr;
	uint32_t length;
	uint32_t flags; /* bit 0: interrupt on completion */
} HDABDLEntry;
#pragma pack(pop)

#define HDA_BDL_IOC 1

/* The playback ring: HDA_PERIODS periods of one sound layer write each
 * (4 KiB = 1024 stereo frames = 21.3 ms). A write may run up to
 * HDA_MAX_AHEAD periods ahead of the hardware. */
#define HDA_PERIODS		 8
#define HDA_PERIOD_BYTES 4096
#define HDA_RING_BYTES	 (HDA_PERIODS * HDA_PERIOD_BYTES)
#define HDA_MAX_AHEAD	 4

typedef struct _hd_audio_ {
	volatile uint8_t* mmio;
	bool addr64;
	uint16_t iss;
	uint16_t oss;

	/* command rings */
	volatile uint32_t* corb;
	uint64_t corb_phys;
	uint32_t corb_entries;
	volatile uint32_t* rirb; /* two dwords per entry: response, extended */
	uint64_t rirb_phys;
	uint32_t rirb_entries;
	uint32_t rirb_rp;

	/* the output stream */
	int out_sd;	 /* stream descriptor index */
	uint32_t sd; /* its register base */
	uint8_t* ring;
	uint64_t ring_phys;
	volatile HDABDLEntry* bdl;
	uint64_t bdl_phys;
	int irq;

	volatile bool ready;
	volatile bool running;
	/* positions in periods since the stream started, never wrapped (the
	 * ring index is the position % HDA_PERIODS): the DMA position can
	 * advance several periods at once, and only absolute positions tell a
	 * writer that fell behind from one that is far ahead */
	uint64_t hw;	  /* period the DMA engine is in */
	uint32_t hw_last; /* its ring index when last sampled */
	uint32_t base;	  /* ring index of absolute period 0 */
	uint64_t wr;	  /* next period a write fills */
	uint64_t cleared; /* every period before this one is silenced */
	uint32_t underruns;
	uint32_t periods; /* periods written since the stream started */
} HDAudio;

extern HDAudio g_hda;

/**
 * @brief HDACodecCommand -- send one verb through the CORB and wait for
 * its response in the RIRB
 * @param cad -- codec address
 * @param nid -- node id
 * @param verb -- 20 bit verb + payload (12 bit verb with 8 bit payload,
 * or 4 bit verb with 16 bit payload)
 * @return the response, 0xFFFFFFFF when the codec did not answer
 */
extern uint32_t HDACodecCommand(int cad, int nid, uint32_t verb);

#endif
