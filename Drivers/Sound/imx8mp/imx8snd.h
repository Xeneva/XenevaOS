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

#ifndef __IMX8SND_H__
#define __IMX8SND_H__

#include <stdint.h>
#include <stdbool.h>

/*
 * Headphone jack of the Toradex Verdin iMX8M Plus on the Dahlia carrier
 * (imx8snd.dll), registered with the kernel sound layer as card
 * "imx8mp-wm8904": 48 kHz, signed 16 bit stereo, like every other card.
 *
 *   WM8904 codec   on I2C4 (Verdin I2C_1) at 0x1A; I2S master: it makes
 *                  BCLK (32 fs) and LRCLK from the MCLK SAI1 gives it
 *   SAI1           I2S transmitter, clock consumer, 16 bit slots; drives
 *                  MCLK (24.576 MHz, SAI1 clock root) to the codec
 *   SDMA2          AUDIOMIX's DMA engine feeds the SAI1 TX FIFO from a
 *                  ring of periods, with its ROM mcu_2_shp script
 *
 * The kernel (Board/imx8mp, imx8mp_board_audio_power) powers AUDIOMIX and
 * runs AUDIO_PLL1, the SAI1 and I2C4 clocks before drivers load.
 *
 *   main.cpp     bring-up order, the period ring, the sound card
 *   sai.cpp      SAI1
 *   sdma.cpp     SDMA2
 *   i2c_imx.cpp  I2C4, polled
 *   wm8904.cpp   the codec
 */

#define SND_RATE        48000u
#define SND_SLOT_BITS   16u

/* ---- sai.cpp ---- */
#define SAI1_PHYS       0x30C10000ULL
#define SAI_TDR0        0x20		/* TX data, line 0: the SDMA writes here */
#define SAI_FIFO_WORDS  128u		/* i.MX8MP SAI FIFO depth, per line */
#define SAI_BURST_WORDS 8u			/* words the SDMA moves per request */

/* TCSR flags the bring-up checks */
#define SAI_CSR_TE      (1u << 31)
#define SAI_CSR_WSF     (1u << 20)	/* a frame started: the codec's clocks arrive */
#define SAI_CSR_FEF     (1u << 18)	/* FIFO underrun */

bool sai_init();
void sai_start();
uint32_t sai_status();
uint32_t sai_fifo_level();
void sai_clear_flags();

/* ---- sdma.cpp ---- */
#define SDMA2_PHYS      0x30E10000ULL
#define SDMA_SAI1_TX_EVENT 1		/* sdma2 request line of SAI1 TX */

/* buffer descriptor status bits */
#define SDMA_BD_DONE    0x01		/* owned by the SDMA; it clears this when done */
#define SDMA_BD_WRAP    0x02
#define SDMA_BD_CONT    0x04
#define SDMA_BD_RROR    0x10
#define SDMA_BD_EXTD    0x80

typedef struct {
	volatile uint32_t mode;			/* count [15:0], status [23:16], command [31:24] */
	volatile uint32_t buffer_addr;
	volatile uint32_t ext_buffer_addr;
} sdma_bd_t;

static inline uint32_t sdma_bd_mode(uint32_t count, uint32_t status, uint32_t command) {
	return (count & 0xFFFFu) | ((status & 0xFFu) << 16) | ((command & 0xFFu) << 24);
}

bool sdma_init();
sdma_bd_t* sdma_bds(uint32_t* phys);
bool sdma_setup_tx(uint32_t channel, uint32_t event, uint32_t fifo_phys, uint32_t burst_bytes,
				   uint32_t bd_phys);
void sdma_start(uint32_t channel);
bool sdma_running(uint32_t channel);
void sdma_dump(uint32_t channel);

/* ---- i2c_imx.cpp ---- */
bool imx_i2c_init();
int imx_i2c_xfer(uint8_t addr, const uint8_t* wbuf, int wlen, uint8_t* rbuf, int rlen);

/* ---- wm8904.cpp ---- */
bool wm8904_probe();
bool wm8904_power_up();
void wm8904_set_master();
void wm8904_unmute();

/* ---- main.cpp ---- */
uint64_t snd_now_ms();
void snd_sleep_ms(uint32_t ms);

#endif
