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
 * I2C4 (Verdin I2C_1), polled: the WM8904's control bus on the Dahlia.
 *
 * i.MX I2C: 8 bit registers at a 4 byte stride
 *   IADR 0x00 own slave address   IFDR 0x04 clock divider
 *   I2CR 0x08 control             I2SR 0x0C status    I2DR 0x10 data
 * Every byte ends with I2SR.IIF set (cleared by writing 0). In master
 * receive, reading I2DR clocks in the next byte, so the no-ack for the last
 * byte and the stop are set up one byte ahead.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Mm/vmmngr.h>
#include <bordoisila_io.h>
#include "imx8snd.h"

#define I2C4_PHYS     0x30A50000ULL
#define IOMUXC_PHYS   0x30330000ULL

#define I2C_IADR      0x00
#define I2C_IFDR      0x04
#define I2C_I2CR      0x08
#define I2C_I2SR      0x0C
#define I2C_I2DR      0x10

#define I2CR_IEN      0x80
#define I2CR_MSTA     0x20
#define I2CR_MTX      0x10
#define I2CR_TXAK     0x08
#define I2CR_RSTA     0x04

#define I2SR_IBB      0x20
#define I2SR_IAL      0x10
#define I2SR_IIF      0x02
#define I2SR_RXAK     0x01

/* 24 MHz / 256 = 93.75 kHz; the bus is rated for 400 kHz, the codec needs
 * a handful of register writes */
#define I2C_IFDR_DIV256 0x33

/* pads: I2C4_SCL / I2C4_SDA in their I2C4 function (ALT0) with SION, open
 * drain pull-up pad setting, input daisy chain from these pads */
#define MUX_I2C4_SCL    0x218
#define MUX_I2C4_SDA    0x21C
#define PAD_I2C4_SCL    0x478
#define PAD_I2C4_SDA    0x47C
#define DAISY_I2C4_SCL  0x5BC
#define DAISY_I2C4_SDA  0x5C0
#define MUX_ALT0_SION   0x10
#define PAD_I2C         0x1C6
#define DAISY_I2C4_PAD  0x5

#define I2C_WAIT_US     20000

static volatile uint8_t* i2c;

static inline uint8_t i2c_rd(uint32_t off) {
	return bordoisila_rd8(i2c, off);
}

static inline void i2c_wr(uint32_t off, uint8_t v) {
	bordoisila_wr8(i2c, off, v);
}

/* wait until (I2SR & mask) == want: the status, or < 0 (-1 timeout,
 * -2 arbitration lost) */
static int i2c_wait(uint8_t mask, uint8_t want) {
	uint64_t start = bordoisila_now_us();
	for (;;) {
		uint8_t sr = i2c_rd(I2C_I2SR);
		if (sr & I2SR_IAL) {
			i2c_wr(I2C_I2SR, (uint8_t)(sr & ~I2SR_IAL));
			return -2;
		}
		if ((sr & mask) == want)
			return sr;
		if (bordoisila_now_us() - start > I2C_WAIT_US)
			return -1;
	}
}

static void i2c_stop() {
	i2c_wr(I2C_I2CR, (uint8_t)(i2c_rd(I2C_I2CR) & ~(I2CR_MSTA | I2CR_MTX)));
	i2c_wait(I2SR_IBB, 0);
}

/* one byte out; -3 when the device did not acknowledge it */
static int i2c_put(uint8_t byte) {
	i2c_wr(I2C_I2SR, 0);
	i2c_wr(I2C_I2DR, byte);
	int sr = i2c_wait(I2SR_IIF, I2SR_IIF);
	if (sr < 0)
		return sr;
	return (sr & I2SR_RXAK) ? -3 : 0;
}

bool imx_i2c_init() {
	volatile uint8_t* iomuxc = (volatile uint8_t*)AuMapMMIO(IOMUXC_PHYS, 1);
	i2c = (volatile uint8_t*)AuMapMMIO(I2C4_PHYS, 1);
	if (!iomuxc || !i2c)
		return false;
	bordoisila_wr32(iomuxc, MUX_I2C4_SCL, MUX_ALT0_SION);
	bordoisila_wr32(iomuxc, MUX_I2C4_SDA, MUX_ALT0_SION);
	bordoisila_wr32(iomuxc, PAD_I2C4_SCL, PAD_I2C);
	bordoisila_wr32(iomuxc, PAD_I2C4_SDA, PAD_I2C);
	bordoisila_wr32(iomuxc, DAISY_I2C4_SCL, DAISY_I2C4_PAD);
	bordoisila_wr32(iomuxc, DAISY_I2C4_SDA, DAISY_I2C4_PAD);

	/* controller off, divider, clean status, on */
	i2c_wr(I2C_I2CR, 0);
	i2c_wr(I2C_IFDR, I2C_IFDR_DIV256);
	i2c_wr(I2C_I2SR, 0);
	i2c_wr(I2C_I2CR, I2CR_IEN);
	bordoisila_delay_us(50);
	return true;
}

/**
 * @brief imx_i2c_xfer -- write wlen bytes to a 7 bit address, then (when
 * rlen > 0) a repeated start and read rlen bytes
 * @return 0, -1 timeout, -2 arbitration lost, -3 no acknowledge
 */
int imx_i2c_xfer(uint8_t addr, const uint8_t* wbuf, int wlen, uint8_t* rbuf, int rlen) {
	int ret;

	i2c_wr(I2C_I2SR, 0);
	if ((ret = i2c_wait(I2SR_IBB, 0)) < 0)
		return ret;
	i2c_wr(I2C_I2CR, I2CR_IEN | I2CR_MSTA);
	if ((ret = i2c_wait(I2SR_IBB, I2SR_IBB)) < 0)
		goto fail;
	i2c_wr(I2C_I2CR, I2CR_IEN | I2CR_MSTA | I2CR_MTX | I2CR_TXAK);

	if ((ret = i2c_put((uint8_t)(addr << 1))) < 0)
		goto fail;
	for (int i = 0; i < wlen; i++)
		if ((ret = i2c_put(wbuf[i])) < 0)
			goto fail;

	if (rlen > 0) {
		i2c_wr(I2C_I2CR, (uint8_t)(i2c_rd(I2C_I2CR) | I2CR_RSTA));
		if ((ret = i2c_put((uint8_t)((addr << 1) | 1))) < 0)
			goto fail;

		/* receive, acknowledging every byte but the last */
		uint8_t cr = (uint8_t)(i2c_rd(I2C_I2CR) & ~(I2CR_MTX | I2CR_TXAK));
		if (rlen == 1)
			cr |= I2CR_TXAK;
		i2c_wr(I2C_I2CR, cr);
		i2c_wr(I2C_I2SR, 0);
		(void)i2c_rd(I2C_I2DR); /* starts the first byte */

		for (int i = 0; i < rlen; i++) {
			if ((ret = i2c_wait(I2SR_IIF, I2SR_IIF)) < 0)
				goto fail;
			if (i == rlen - 1)
				i2c_stop(); /* before the read, or it clocks in one more */
			else if (i == rlen - 2)
				i2c_wr(I2C_I2CR, (uint8_t)(i2c_rd(I2C_I2CR) | I2CR_TXAK));
			i2c_wr(I2C_I2SR, 0);
			rbuf[i] = i2c_rd(I2C_I2DR);
		}
		return 0;
	}

	i2c_stop();
	return 0;

fail:
	i2c_stop();
	return ret;
}
