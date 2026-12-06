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
 * Wolfson / Cirrus WM8904 on the Dahlia: DAC -> headphone amplifier
 * (HPOUTL/R) -> the 3.5 mm jack. Registers are 8 bit addresses holding
 * 16 bit values, sent most significant byte first.
 *
 * Clocking: MCLK = 24.576 MHz from SAI1, divided by 2 (MCLK_DIV; SYSCLK
 * must stay under 13.5 MHz) to SYSCLK = 12.288 MHz = 256 fs at 48 kHz.
 * The codec is the I2S master: BCLK = SYSCLK / 8 = 1.536 MHz = 32 fs (two
 * 16 bit slots), LRCLK = BCLK / 32.
 *
 * Power-up order (supplies before consumers, as the datasheet's analogue
 * output sequence wants it): bias + VMID, SYSCLK / DSP / zero-cross
 * timeout clocks, charge pump, DACs, then the headphone output in stages
 * (PGA, amplifier input stage, DC servo calibration, output stage, output
 * short removed) and only then the I2S clocks and the DAC unmute.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <bordoisila_io.h>
#include "imx8snd.h"

#define WM8904_I2C_ADDR 0x1A
#define WM8904_ID       0x8904

/* registers */
#define R_SW_RESET_AND_ID     0x00
#define R_BIAS_CONTROL_0      0x04
#define R_VMID_CONTROL_0      0x05
#define R_POWER_MANAGEMENT_2  0x0E
#define R_POWER_MANAGEMENT_6  0x12
#define R_CLOCK_RATES_0       0x14
#define R_CLOCK_RATES_1       0x15
#define R_CLOCK_RATES_2       0x16
#define R_AUDIO_INTERFACE_1   0x19
#define R_AUDIO_INTERFACE_2   0x1A
#define R_AUDIO_INTERFACE_3   0x1B
#define R_DAC_VOLUME_LEFT     0x1E
#define R_DAC_VOLUME_RIGHT    0x1F
#define R_DAC_DIGITAL_1       0x21
#define R_ANALOGUE_OUT1_LEFT  0x39
#define R_ANALOGUE_OUT1_RIGHT 0x3A
#define R_DC_SERVO_0          0x43
#define R_DC_SERVO_1          0x44
#define R_DC_SERVO_READBACK_0 0x4D
#define R_ANALOGUE_HP_0       0x5A
#define R_CHARGE_PUMP_0       0x62
#define R_CLASS_W_0           0x68
#define R_FLL_CONTROL_1       0x74

/* R4 bias control 0 */
#define BIAS_POBCTRL     0x0010
#define BIAS_ISEL_MASK   0x000C
#define BIAS_ISEL(x)     ((x) << 2)
#define BIAS_ENA         0x0001
/* R5 VMID control 0 */
#define VMID_RES_MASK    0x0006
#define VMID_RES(x)      ((x) << 1)	/* 1: 2x50k, 2: 2x250k, 3: 2x5k */
#define VMID_ENA         0x0001
/* R14 power management 2 */
#define HPL_PGA_ENA      0x0002
#define HPR_PGA_ENA      0x0001
/* R18 power management 6 */
#define DACL_ENA         0x0008
#define DACR_ENA         0x0004
/* R20 clock rates 0 */
#define SR_MODE          0x1000
#define MCLK_DIV         0x0001
/* R21 clock rates 1 */
#define CLK_SYS_RATE_MASK 0x3C00
#define CLK_SYS_RATE(x)  ((x) << 10)	/* 3: SYSCLK = 256 fs */
#define SAMPLE_RATE_MASK 0x0007
#define SAMPLE_RATE_48K  5			/* the 44.1 / 48 kHz band */
/* R22 clock rates 2 */
#define SYSCLK_SRC_FLL   0x4000
#define CLK_SYS_ENA      0x0004
#define CLK_DSP_ENA      0x0002
#define TOCLK_ENA        0x0001
/* R25 audio interface 1 */
#define AIF_BCLK_INV     0x0080
#define BCLK_DIR         0x0040		/* BCLK is an output */
#define AIF_LRCLK_INV    0x0010
#define AIF_WL_MASK      0x000C		/* 0: 16 bit */
#define AIF_FMT_MASK     0x0003
#define AIF_FMT_I2S      0x0002
/* R26 audio interface 2 */
#define BCLK_DIV_MASK    0x001F
#define BCLK_DIV_8       8			/* code 8 divides SYSCLK by 8 */
/* R27 audio interface 3 */
#define LRCLK_DIR        0x0800		/* LRCLK is an output */
#define LRCLK_RATE_MASK  0x07FF
/* R30/31 DAC digital volume */
#define DAC_VU           0x0100
/* R33 DAC digital 1 */
#define DAC_SB_FILT      0x0800
#define DAC_UNMUTE_RAMP  0x0200
#define DAC_MUTE         0x0008
/* R57/58 analogue out1 (headphone) */
#define HPOUT_MUTE       0x0100
#define HPOUT_VU         0x0080
#define HPOUT_ZC         0x0040
#define HPOUT_VOL_MASK   0x003F		/* 0x39 = 0 dB, 1 dB steps */
/* R67/68 DC servo */
#define DCS_ENA_CHAN_01  0x0003
#define DCS_TRIG_STARTUP_01 (0x0003 << 4)
#define DCS_CAL_COMPLETE_01 (0x0003 << 8)
/* R90 analogue HP 0 */
#define HPL_RMV_SHORT    0x0080
#define HPL_ENA_OUTP     0x0040
#define HPL_ENA_DLY      0x0020
#define HPL_ENA          0x0010
#define HPR_RMV_SHORT    0x0008
#define HPR_ENA_OUTP     0x0004
#define HPR_ENA_DLY      0x0002
#define HPR_ENA          0x0001
/* R98 charge pump 0, R104 class W 0, R116 FLL control 1 */
#define CP_ENA           0x0001
#define CP_DYN_PWR       0x0001
#define FLL_OSC_ENA      0x0002
#define FLL_ENA          0x0001

/* headphone level: -6 dB; the sound layer's master volume scales the
 * samples below this */
#define HP_VOLUME        (0x39 - 6)

static bool wm_ok = true;

static void wm_write(uint8_t reg, uint16_t val) {
	uint8_t b[3] = {reg, (uint8_t)(val >> 8), (uint8_t)val};
	int ret = imx_i2c_xfer(WM8904_I2C_ADDR, b, 3, 0, 0);
	if (ret < 0 && wm_ok) {
		UARTDebugOut("[wm8904]: write R%d failed (%d) \r\n", reg, ret);
		wm_ok = false;
	}
}

static int wm_read(uint8_t reg, uint16_t* val) {
	uint8_t r[2] = {0, 0};
	int ret = imx_i2c_xfer(WM8904_I2C_ADDR, &reg, 1, r, 2);
	*val = (uint16_t)((r[0] << 8) | r[1]);
	return ret;
}

static void wm_update(uint8_t reg, uint16_t mask, uint16_t val) {
	uint16_t old;
	if (wm_read(reg, &old) < 0) {
		if (wm_ok)
			UARTDebugOut("[wm8904]: read R%d failed \r\n", reg);
		wm_ok = false;
		return;
	}
	uint16_t v = (uint16_t)((old & ~mask) | (val & mask));
	if (v != old)
		wm_write(reg, v);
}

/**
 * @brief wm8904_probe -- find the codec on I2C4 and reset it
 */
bool wm8904_probe() {
	uint16_t id = 0;
	int ret = wm_read(R_SW_RESET_AND_ID, &id);
	if (ret < 0) {
		UARTDebugOut("[wm8904]: no answer at I2C4 0x%x (%s) \r\n", WM8904_I2C_ADDR,
					 ret == -3 ? "no ack" : ret == -2 ? "arbitration lost" : "timeout");
		return false;
	}
	if (id != WM8904_ID) {
		UARTDebugOut("[wm8904]: I2C4 0x%x answers with id %x, not a WM8904 \r\n", WM8904_I2C_ADDR,
					 id);
		return false;
	}
	wm_write(R_SW_RESET_AND_ID, 0);
	bordoisila_delay_us(1000);
	return wm_ok;
}

/**
 * @brief wm8904_power_up -- clocks, bias and the DAC -> headphone path, still
 * an I2S slave (no BCLK yet) and with the DAC muted. Needs MCLK running.
 */
bool wm8904_power_up() {
	/* register defaults worth changing: volume updates latch on the right
	 * channel's VU write, zero-cross on the headphone volume, no
	 * sample-rate mode for a single rate, dynamic charge pump power,
	 * normal bias source */
	wm_update(R_DAC_VOLUME_LEFT, DAC_VU, DAC_VU);
	wm_update(R_DAC_VOLUME_RIGHT, DAC_VU, DAC_VU);
	wm_update(R_CLOCK_RATES_0, SR_MODE, 0);
	wm_update(R_CLASS_W_0, CP_DYN_PWR, CP_DYN_PWR);
	wm_update(R_BIAS_CONTROL_0, BIAS_POBCTRL, 0);

	/* clocks: gated while they change. SYSCLK straight from MCLK (FLL off),
	 * MCLK / 2, 256 fs at 48 kHz */
	wm_write(R_CLOCK_RATES_2, 0);
	wm_update(R_FLL_CONTROL_1, FLL_OSC_ENA | FLL_ENA, 0);
	wm_update(R_CLOCK_RATES_0, MCLK_DIV, MCLK_DIV);
	wm_update(R_CLOCK_RATES_1, CLK_SYS_RATE_MASK | SAMPLE_RATE_MASK,
			  CLK_SYS_RATE(3) | SAMPLE_RATE_48K);

	/* I2S, 16 bit, no inversion; BCLK = SYSCLK / 8, 32 BCLKs per frame.
	 * The direction bits (master) come last, in wm8904_set_master */
	wm_update(R_AUDIO_INTERFACE_1,
			  AIF_BCLK_INV | BCLK_DIR | AIF_LRCLK_INV | AIF_WL_MASK | AIF_FMT_MASK, AIF_FMT_I2S);
	wm_update(R_AUDIO_INTERFACE_2, BCLK_DIV_MASK, BCLK_DIV_8);
	wm_update(R_AUDIO_INTERFACE_3, LRCLK_DIR | LRCLK_RATE_MASK, 2 * SND_SLOT_BITS);
	/* the sideband filter is for rates up to 24 kHz; keep the DAC muted */
	wm_update(R_DAC_DIGITAL_1, DAC_SB_FILT | DAC_UNMUTE_RAMP | DAC_MUTE,
			  DAC_UNMUTE_RAMP | DAC_MUTE);

	/* bias and VMID: fast start through 2x5k, then 2x250k to hold it, then
	 * the 2x50k / normal bias current used while playing */
	wm_update(R_BIAS_CONTROL_0, BIAS_ENA, BIAS_ENA);
	wm_update(R_VMID_CONTROL_0, VMID_ENA | VMID_RES_MASK, VMID_ENA | VMID_RES(3));
	snd_sleep_ms(2);
	wm_update(R_VMID_CONTROL_0, VMID_RES_MASK, VMID_RES(2));
	wm_update(R_BIAS_CONTROL_0, BIAS_ISEL_MASK, BIAS_ISEL(0));
	wm_update(R_VMID_CONTROL_0, VMID_RES_MASK, VMID_RES(1));
	wm_update(R_BIAS_CONTROL_0, BIAS_ISEL_MASK, BIAS_ISEL(2));

	/* SYSCLK, DSP clock and the zero-cross timeout clock */
	wm_write(R_CLOCK_RATES_2, CLK_SYS_ENA | CLK_DSP_ENA | TOCLK_ENA);

	/* charge pump for the headphone rails; 500 us worst case start */
	wm_update(R_CHARGE_PUMP_0, CP_ENA, CP_ENA);
	bordoisila_delay_us(500);

	wm_update(R_POWER_MANAGEMENT_6, DACL_ENA | DACR_ENA, DACL_ENA | DACR_ENA);

	/* headphone output, in stages */
	wm_update(R_POWER_MANAGEMENT_2, HPL_PGA_ENA | HPR_PGA_ENA, HPL_PGA_ENA | HPR_PGA_ENA);
	wm_update(R_ANALOGUE_HP_0, HPL_ENA | HPR_ENA, HPL_ENA | HPR_ENA);
	wm_update(R_ANALOGUE_HP_0, HPL_ENA_DLY | HPR_ENA_DLY, HPL_ENA_DLY | HPR_ENA_DLY);

	/* DC servo: power it and run the start-up offset calibration */
	wm_update(R_DC_SERVO_0, DCS_ENA_CHAN_01, DCS_ENA_CHAN_01);
	wm_write(R_DC_SERVO_1, DCS_TRIG_STARTUP_01);
	uint16_t dcs = 0;
	uint64_t start = snd_now_ms();
	for (;;) {
		if (wm_read(R_DC_SERVO_READBACK_0, &dcs) == 0 &&
			(dcs & DCS_CAL_COMPLETE_01) == DCS_CAL_COMPLETE_01)
			break;
		if (snd_now_ms() - start > 500) {
			UARTDebugOut("[wm8904]: DC servo calibration timed out (%x) \r\n", dcs);
			break;
		}
		snd_sleep_ms(1);
	}

	wm_update(R_ANALOGUE_HP_0, HPL_ENA_OUTP | HPR_ENA_OUTP, HPL_ENA_OUTP | HPR_ENA_OUTP);
	/* volume, now that the PGAs are powered: left, then right with VU to
	 * apply both */
	wm_write(R_ANALOGUE_OUT1_LEFT, HPOUT_ZC | HP_VOLUME);
	wm_write(R_ANALOGUE_OUT1_RIGHT, HPOUT_VU | HPOUT_ZC | HP_VOLUME);
	wm_update(R_ANALOGUE_HP_0, HPL_RMV_SHORT | HPR_RMV_SHORT, HPL_RMV_SHORT | HPR_RMV_SHORT);

	if (!wm_ok)
		UARTDebugOut("[wm8904]: register access failed during power-up \r\n");
	return wm_ok;
}

/**
 * @brief wm8904_set_master -- start BCLK and LRCLK: from here the SAI
 * transmits
 */
void wm8904_set_master() {
	wm_update(R_AUDIO_INTERFACE_1, BCLK_DIR, BCLK_DIR);
	wm_update(R_AUDIO_INTERFACE_3, LRCLK_DIR, LRCLK_DIR);
}

void wm8904_unmute() {
	wm_update(R_DAC_DIGITAL_1, DAC_MUTE, 0);
}
