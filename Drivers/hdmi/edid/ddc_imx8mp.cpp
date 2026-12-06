/**
* @file ddc_imx8mp.cpp
*
* BSD 2-Clause License
*
* Copyright (c) 2022-2023, Manas Kamal Choudhury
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
 * DDC on the Toradex Verdin iMX8M Plus: the HDMI_DDC_SCL/SDA pads are muxed
 * to the SoC's I2C5 (Verdin "I2C_3_HDMI"), not to the HDMI TX's own I2C
 * master, so the EDID is read with the i.MX I2C controller, polled.
 *
 * i.MX I2C: 8 bit registers at a 4 byte stride
 *   IADR 0x00 own slave address   IFDR 0x04 clock divider
 *   I2CR 0x08 control             I2SR 0x0C status    I2DR 0x10 data
 * A byte transfer ends with I2SR.IIF set (cleared by writing 0); in master
 * receive the next byte is clocked in as soon as I2DR is read, so the
 * no-ack and the stop have to be set up one byte ahead.
 *
 * The kernel turns the I2C5 clock on at boot (24 MHz from the oscillator,
 * board code), this file muxes the pads.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Mm/vmmngr.h>
#include <bordoisila_bits.h>
#include <bordoisila_io.h>
#include "edid.h"
#include "../imx8mp_display.h"

#define I2C5_PHYS	0x30AD0000ULL
#define IOMUXC_PHYS 0x30330000ULL

#define I2C_IADR 0x00
#define I2C_IFDR 0x04
#define I2C_I2CR 0x08
#define I2C_I2SR 0x0C
#define I2C_I2DR 0x10

#define I2CR_IEN  0x80
#define I2CR_MSTA 0x20
#define I2CR_MTX  0x10
#define I2CR_TXAK 0x08
#define I2CR_RSTA 0x04

#define I2SR_IBB  0x20
#define I2SR_IAL  0x10
#define I2SR_IIF  0x02
#define I2SR_RXAK 0x01

/* IFDR code for a divide by 256: 24 MHz / 256 = 93.75 kHz, under DDC's
 * 100 kHz */
#define I2C_IFDR_DIV256 0x33

/* pads: HDMI_DDC_SCL / SDA to I2C5 (ALT3) with SION, open drain pad
 * setting and the I2C5 input select daisy chain, as the Verdin DT has */
#define MUX_HDMI_DDC_SCL 0x240
#define MUX_HDMI_DDC_SDA 0x244
#define PAD_HDMI_DDC_SCL 0x4A0
#define PAD_HDMI_DDC_SDA 0x4A4
#define DAISY_I2C5_SCL	 0x5C4
#define DAISY_I2C5_SDA	 0x5C8
#define MUX_ALT3_SION	 (0x3 | 0x10)
#define PAD_I2C			 0x1C6
#define DAISY_HDMI_DDC	 0x3

#define DDC_EDID_ADDR 0x50
#define DDC_WAIT_US	  20000

static uint64_t i2c;

static inline uint8_t i2c_rd(uint32_t off) {
	return _bordoisila_readb(i2c + off);
}

static inline void i2c_wr(uint32_t off, uint8_t v) {
	_bordoisila_writeb(v, i2c + off);
}

/* wait until (I2SR & mask) == val; arbitration loss ends it early */
static int i2c_wait(uint8_t mask, uint8_t val) {
	uint64_t start = bordoisila_now_us();
	while (1) {
		uint8_t sr = i2c_rd(I2C_I2SR);
		if (sr & I2SR_IAL) {
			i2c_wr(I2C_I2SR, (uint8_t)(sr & ~I2SR_IAL));
			return -2;
		}
		if ((sr & mask) == val)
			return sr;
		if (bordoisila_now_us() - start > DDC_WAIT_US)
			return -1;
	}
}

static void i2c_stop() {
	i2c_wr(I2C_I2CR, (uint8_t)(i2c_rd(I2C_I2CR) & ~(I2CR_MSTA | I2CR_MTX)));
	i2c_wait(I2SR_IBB, 0);
}

static int i2c_tx(uint8_t byte) {
	i2c_wr(I2C_I2SR, 0);
	i2c_wr(I2C_I2DR, byte);
	int sr = i2c_wait(I2SR_IIF, I2SR_IIF);
	if (sr < 0)
		return sr;
	return (sr & I2SR_RXAK) ? -3 : 0;
}

/*
 * ddc_read -- write the register offset, repeated start, read len bytes
 */
static int ddc_read(uint8_t addr, uint8_t offset, uint8_t* buf, int len) {
	int ret;

	/* idle bus, then take it */
	i2c_wr(I2C_I2SR, 0);
	if ((ret = i2c_wait(I2SR_IBB, 0)) < 0)
		return ret;
	i2c_wr(I2C_I2CR, I2CR_IEN | I2CR_MSTA);
	if ((ret = i2c_wait(I2SR_IBB, I2SR_IBB)) < 0)
		goto fail;
	i2c_wr(I2C_I2CR, I2CR_IEN | I2CR_MSTA | I2CR_MTX | I2CR_TXAK);

	if ((ret = i2c_tx((uint8_t)(addr << 1))) < 0)
		goto fail;
	if ((ret = i2c_tx(offset)) < 0)
		goto fail;

	/* repeated start, address with the read bit */
	i2c_wr(I2C_I2CR, (uint8_t)(i2c_rd(I2C_I2CR) | I2CR_RSTA));
	if ((ret = i2c_tx((uint8_t)((addr << 1) | 1))) < 0)
		goto fail;

	/* master receive; acknowledge every byte but the last */
	{
		uint8_t cr = (uint8_t)(i2c_rd(I2C_I2CR) & ~(I2CR_MTX | I2CR_TXAK));
		if (len == 1)
			cr |= I2CR_TXAK;
		i2c_wr(I2C_I2CR, cr);
	}
	i2c_wr(I2C_I2SR, 0);
	(void)i2c_rd(I2C_I2DR); /* dummy read starts the first byte */

	for (int i = 0; i < len; i++) {
		if ((ret = i2c_wait(I2SR_IIF, I2SR_IIF)) < 0)
			goto fail;
		if (i == len - 1) {
			/* last byte is in: stop before reading it, or reading
			 * I2DR would clock in another */
			i2c_stop();
		} else if (i == len - 2) {
			/* the byte after this one is the last: no ack for it */
			i2c_wr(I2C_I2CR, (uint8_t)(i2c_rd(I2C_I2CR) | I2CR_TXAK));
		}
		i2c_wr(I2C_I2SR, 0);
		buf[i] = i2c_rd(I2C_I2DR);
	}
	return 0;

fail:
	i2c_stop();
	return ret;
}

static void ddc_pads() {
	uint64_t iomuxc = (uint64_t)AuMapMMIO(IOMUXC_PHYS, 1);
	if (!iomuxc)
		return;
	_bordoisila_writel(MUX_ALT3_SION, iomuxc + MUX_HDMI_DDC_SCL);
	_bordoisila_writel(MUX_ALT3_SION, iomuxc + MUX_HDMI_DDC_SDA);
	_bordoisila_writel(PAD_I2C, iomuxc + PAD_HDMI_DDC_SCL);
	_bordoisila_writel(PAD_I2C, iomuxc + PAD_HDMI_DDC_SDA);
	_bordoisila_writel(DAISY_HDMI_DDC, iomuxc + DAISY_I2C5_SCL);
	_bordoisila_writel(DAISY_HDMI_DDC, iomuxc + DAISY_I2C5_SDA);
}

/**
 * @brief imx8mp_ddc_read_edid -- read the base block and, when the display
 * has one, the first extension block
 * @param buf -- at least EDID_BLOCK_SIZE * EDID_MAX_BLOCKS bytes
 * @return bytes read (128 or 256), or < 0 when the display did not answer
 */
int imx8mp_ddc_read_edid(uint8_t* buf) {
	if (!i2c) {
		ddc_pads();
		i2c = (uint64_t)AuMapMMIO(I2C5_PHYS, 1);
		if (!i2c)
			return -1;
	}

	/* reset the controller: disabled, divider, clean status, enabled */
	i2c_wr(I2C_I2CR, 0);
	i2c_wr(I2C_IFDR, I2C_IFDR_DIV256);
	i2c_wr(I2C_I2SR, 0);
	i2c_wr(I2C_I2CR, I2CR_IEN);
	bordoisila_delay_us(50);

	int ret = -1;
	for (int attempt = 0; attempt < 3; attempt++) {
		ret = ddc_read(DDC_EDID_ADDR, 0, buf, EDID_BLOCK_SIZE);
		if (ret == 0)
			break;
		bordoisila_delay_us(5000);
	}
	if (ret < 0) {
		UARTDebugOut("[ddc]: no answer from the display on I2C5 (%s) \r\n",
					 ret == -3	 ? "no ack"
					 : ret == -2 ? "arbitration lost"
								 : "timeout");
		i2c_wr(I2C_I2CR, 0);
		return -1;
	}

	int len = EDID_BLOCK_SIZE;
	if (buf[126] && EDID_MAX_BLOCKS > 1) {
		if (ddc_read(DDC_EDID_ADDR, EDID_BLOCK_SIZE, buf + EDID_BLOCK_SIZE, EDID_BLOCK_SIZE) == 0)
			len += EDID_BLOCK_SIZE;
		else
			UARTDebugOut("[ddc]: extension block read failed \r\n");
	}
	i2c_wr(I2C_I2CR, 0);
	return len;
}
