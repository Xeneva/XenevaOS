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
 * SAI1 transmitter, I2S, clock consumer (the WM8904 drives BCLK on
 * SAI5_MCLK and the frame sync on SAI5_RXD1, both routed to SAI1 TX).
 *
 * The i.MX8MP SAI (v3) has its TX/RX registers 8 bytes up from the older
 * layout; data, FIFO and mask registers did not move:
 *   TCSR 0x08  control / status   TCR1 0x0C  FIFO watermark
 *   TCR2 0x10  bit clock          TCR3 0x14  data lines
 *   TCR4 0x18  frame              TCR5 0x1C  word widths
 *   TDR0 0x20  data line 0        TFR0 0x40  FIFO pointers
 *   TMR  0x60  word mask          MCTL 0x100 MCLK pad control
 *
 * Frame: two 16 bit words, MSB first, frame sync one bit early and active
 * low (left channel while low), data driven on the falling BCLK edge --
 * standard I2S. The FIFO words carry the sample in bits 15..0.
 *
 * On the i.MX8MP the MCLK pad only runs while TE (or RE) is set, so the
 * transmitter is enabled once (with the DMA already feeding it) and stays
 * enabled; until the codec starts BCLK nothing leaves the FIFO.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Mm/vmmngr.h>
#include <bordoisila_io.h>
#include "imx8snd.h"

#define IOMUXC_PHYS 0x30330000ULL

#define SAI_VERID  0x00
#define SAI_PARAM  0x04
#define SAI_TCSR   0x08
#define SAI_TCR1   0x0C
#define SAI_TCR2   0x10
#define SAI_TCR3   0x14
#define SAI_TCR4   0x18
#define SAI_TCR5   0x1C
#define SAI_TFR0   0x40
#define SAI_TMR    0x60
#define SAI_MCTL   0x100

/* TCSR */
#define CSR_SR     (1u << 24)		/* software reset */
#define CSR_FR     (1u << 25)		/* FIFO reset */
#define CSR_W1C    ((1u << 20) | (1u << 19) | (1u << 18))	/* WSF SEF FEF */
#define CSR_FRDE   (1u << 0)		/* DMA request on the FIFO watermark */
/* TCR2 */
#define CR2_BCP    (1u << 25)		/* drive on falling, sample on rising */
/* TCR3 */
#define CR3_TCE0   (1u << 16)		/* data line 0 */
/* TCR4 */
#define CR4_FCONT  (1u << 28)		/* after an underrun, resume at the word it hit */
#define CR4_FRSZ(n)  (((n) - 1u) << 16)
#define CR4_SYWD(n)  (((n) - 1u) << 8)
#define CR4_CHMOD  (1u << 5)		/* drive the line in idle slots, no tristate */
#define CR4_MF     (1u << 4)		/* MSB first */
#define CR4_FSE    (1u << 3)		/* frame sync one bit early */
#define CR4_FSP    (1u << 1)		/* frame sync active low */
/* TCR5 */
#define CR5_WNW(n) (((n) - 1u) << 24)
#define CR5_W0W(n) (((n) - 1u) << 16)
#define CR5_FBT(n) ((n) << 8)
/* MCTL */
#define MCTL_MCLK_EN (1u << 30)		/* MCLK pad is an output */

/* pads (Verdin I2S_1): mux register, mode, pad register, pad setting,
 * input select register (0: none) and its value */
typedef struct {
	uint16_t mux;
	uint8_t mode;
	uint16_t pad;
	uint16_t ctl;
	uint16_t daisy;
	uint8_t daisy_val;
} sai_pin_t;

static const sai_pin_t sai1_pins[] = {
	{0x198, 0, 0x3F8, 0x096, 0, 0},		/* SAI1_MCLK -> SAI1_MCLK (to the codec) */
	{0x144, 1, 0x3A4, 0x1D6, 0x4D4, 0},	/* SAI5_MCLK -> SAI1_TX_BCLK */
	{0x138, 2, 0x398, 0x1D6, 0x4D8, 0},	/* SAI5_RXD1 -> SAI1_TX_SYNC */
	{0x12C, 1, 0x38C, 0x096, 0, 0},		/* SAI5_RXFS -> SAI1_TX_DATA00 */
	{0x150, 0, 0x3B0, 0x1D6, 0, 0},		/* SAI1_RXD0 -> SAI1_RX_DATA00 */
};

static volatile uint8_t* sai;

static inline uint32_t rd(uint32_t off) {
	return bordoisila_rd32(sai, off);
}

static inline void wr(uint32_t off, uint32_t v) {
	bordoisila_wr32_sync(sai, off, v);
}

/**
 * @brief sai_init -- pads, then SAI1 TX configured but not enabled
 */
bool sai_init() {
	volatile uint8_t* iomuxc = (volatile uint8_t*)AuMapMMIO(IOMUXC_PHYS, 1);
	sai = (volatile uint8_t*)AuMapMMIO(SAI1_PHYS, 1);
	if (!iomuxc || !sai)
		return false;
	for (unsigned i = 0; i < sizeof(sai1_pins) / sizeof(sai1_pins[0]); i++) {
		const sai_pin_t* p = &sai1_pins[i];
		bordoisila_wr32(iomuxc, p->mux, p->mode);
		bordoisila_wr32(iomuxc, p->pad, p->ctl);
		if (p->daisy)
			bordoisila_wr32(iomuxc, p->daisy, p->daisy_val);
	}

	uint32_t verid = rd(SAI_VERID);
	uint32_t param = rd(SAI_PARAM);
	if (verid == 0 || verid == 0xFFFFFFFFu) {
		UARTDebugOut("[imx8snd]: SAI1 does not respond (VERID %x): AUDIOMIX clocks off? \r\n",
					 verid);
		return false;
	}

	/* software reset, then FIFO reset, transmitter off */
	wr(SAI_TCSR, CSR_SR);
	wr(SAI_TCSR, 0);
	wr(SAI_TCSR, CSR_FR);

	/* request data while the FIFO holds no more than depth - burst words */
	wr(SAI_TCR1, SAI_FIFO_WORDS - SAI_BURST_WORDS);
	/* asynchronous, bit clock in from the pad */
	wr(SAI_TCR2, CR2_BCP);
	wr(SAI_TCR3, CR3_TCE0);
	wr(SAI_TCR4, CR4_FCONT | CR4_FRSZ(2) | CR4_SYWD(SND_SLOT_BITS) | CR4_CHMOD | CR4_MF | CR4_FSE |
					 CR4_FSP);
	wr(SAI_TCR5, CR5_WNW(SND_SLOT_BITS) | CR5_W0W(SND_SLOT_BITS) | CR5_FBT(SND_SLOT_BITS - 1));
	/* both words of the frame carry data */
	wr(SAI_TMR, ~0x3u);
	/* MCLK pad out; it runs once TE is set */
	wr(SAI_MCTL, MCTL_MCLK_EN);

	UARTDebugOut("[imx8snd]: SAI1 version %d.%d, %d data lines, FIFO %d words \r\n",
				 (verid >> 24) & 0xFF, (verid >> 16) & 0xFF, param & 0xF,
				 1u << ((param >> 8) & 0xF));
	return true;
}

/**
 * @brief sai_start -- DMA requests on, transmitter (and MCLK) on
 */
void sai_start() {
	wr(SAI_TCSR, CSR_FRDE | CSR_W1C);
	wr(SAI_TCSR, SAI_CSR_TE | CSR_FRDE);
}

uint32_t sai_status() {
	return rd(SAI_TCSR);
}

/* words in the TX FIFO: write pointer minus read pointer */
uint32_t sai_fifo_level() {
	uint32_t tfr = rd(SAI_TFR0);
	uint32_t wfp = (tfr >> 16) & 0xFF;
	uint32_t rfp = tfr & 0xFF;
	return (wfp - rfp) & 0xFF;
}

void sai_clear_flags() {
	wr(SAI_TCSR, (rd(SAI_TCSR) & ~CSR_W1C) | CSR_W1C);
}
