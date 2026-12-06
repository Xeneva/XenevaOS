/**
* @file imx8mp_board.c
*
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

#include <Board/imx8mp/imx8mp_clk.h>
#include <Board/imx8mp/imx8mp_pll.h>
#include <Board/imx8mp/imx8mp_clk_gate.h>
#include <Board/imx8mp/imx8mp_blkctrl.h>
#include <Board/imx8mp/imx8mp_gpc.h>
#include <Board/imx8mp/imx8mp_wdog.h>
#include <Strings/export_imx8mp.h>
#include <Drivers/uart.h>
#include <Board/board.h>
#include <stdint.h>
#include <aucon.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <Log/klog.h>
#include <bordoisila_io.h>
#include <Drivers/res.h>

#if defined(__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__) || defined(__TARGET_BOARD_IMX8MP_SOC__)

static void imx8mp_clk_on(const char* name, uint64_t rate) {
	BordoisilaClk* clk =
		(BordoisilaClk*)BordoisilaGetDriverResource((char*)name, BORDOISILA_DRIVER_RES_CLK);
	if (!clk || !clk->enable) {
		UARTDebugOut("[imx8mp]: clock %s not registered \r\n", name);
		return;
	}
	clk->enable(clk, rate);
}

static int imx8mp_power_on(const char* name) {
	BordoisilaPower* pwr =
		(BordoisilaPower*)BordoisilaGetDriverResource((char*)name, BORDOISILA_DRIVER_RES_POWER);
	if (!pwr || !pwr->power_on) {
		UARTDebugOut("[imx8mp]: power domain %s not registered \r\n", name);
		return -1;
	}
	int ret = pwr->power_on(pwr);
	if (ret == 1 && !pwr->res.is_running)
		UARTDebugOut("[imx8mp]: power domain %s failed \r\n", name);
	return ret;
}

/**
 * @brief imx8mp_board_init_defaults -- clocks and power for the display
 * pipelines, in the order the hardware needs them:
 *
 *   1. every clock a mix needs while it powers up runs first, at the
 *      rates the SoC device tree assigns (pgc_hdmimix: HDMI AXI 500 MHz,
 *      HDMI APB 133 MHz; hdmi_tx: REF_266M from SYS_PLL1_266M; PHY ref
 *      24 MHz), because the reset propagates on those clocks
 *   2. the GPC powers the mix; its bus callback then enables the blk-ctrl
 *      bus clocks and releases the ADB reset (nothing in a mix can be
 *      written before it has power)
 *   3. the blk-ctrl domains, consumers in pipeline order
 *   4. the HDMI PHY: its blk-ctrl clocks/reset and the TX_CONTROL0 power
 *      down bit first, then the GPC HDMI_PHY domain
 */
static void imx8mp_board_init_defaults() {
	/* MEDIAMIX: LCDIF1 / MIPI DSI pipeline */
	imx8mp_clk_on(IMX8MP_MEDIA_AXI_NAME, 500000000UL);
	imx8mp_clk_on(IMX8MP_MEDIA_APB_NAME, 200000000UL);
	imx8mp_power_on(IMX8MP_POWER_MEDIAMIX_NAME);
	imx8mp_power_on(IMX8MP_POWER_LCDIF1_NAME);

#ifdef __IMX8MP_NO_HDMI_POWER__
	UARTDebugOut("[imx8mp]: HDMI power-up skipped (IMX8MP_NO_HDMI_POWER=1) \r\n");
	return;
#endif
	/* HDMIMIX: LCDIF3 -> PVI -> HDMI TX -> Samsung PHY */
	imx8mp_clk_on(IMX8MP_HDMI_AXI_NAME, 500000000UL);
	imx8mp_clk_on(IMX8MP_HDMI_APB_NAME, 133333333UL);
	imx8mp_clk_on(IMX8MP_HDMI_266M_NAME, 266666666UL);
	imx8mp_clk_on(IMX8MP_HDMI_24M_NAME, 24000000UL);
	imx8mp_clk_on(IMX8MP_HDMI_FDCC_TST_NAME, 24000000UL);
	/* DDC (EDID) bus, read by hdmi.dll: 24 MHz straight from the
	 * oscillator, divided down to < 100 kHz in the controller */
	imx8mp_clk_on(IMX8MP_I2C5_NAME, 24000000UL);

	if (imx8mp_power_on(IMX8MP_POWER_HDMIMIX_NAME) == 1) {
		UARTDebugOut("[imx8mp]: HDMIMIX did not power up, HDMI stays off \r\n");
		return;
	}
	imx8mp_power_on(IMX8MP_POWER_HDMI_IRQSTEER_NAME);
	imx8mp_power_on(IMX8MP_POWER_HDMI_LCDIF_NAME);
	imx8mp_power_on(IMX8MP_POWER_HDMI_PD_PVI_NAME);
	imx8mp_power_on(IMX8MP_POWER_HDMI_TX_NAME);
	imx8mp_power_on(IMX8MP_POWER_HDMI_TX_PHY_NAME);
	imx8mp_power_on(IMX8MP_POWER_HDMI_PHY_NAME);
	UARTDebugOut("[imx8mp]: HDMI power and clocks ready \r\n");
}

/**
 * @brief imx8mp_board_usb_power -- HSIOMIX and the USB domains, for the two
 * DWC3 controllers (dwc3.dll programs the glue, PHY and cores). Same order
 * as the HSIO blk-ctrl in Linux:
 *
 *   1. HSIO AXI at 500 MHz (+ hsio_root), the DWC3 reference clock (+ the
 *      USB root / bus clock gate) and the USB PHY reference, all from
 *      24 MHz except the AXI
 *   2. GPC powers HSIOMIX; its bus callback pulses the blk-ctrl USB clock
 *      module enable so the ADB-400 handshake can acknowledge
 *   3. blk-ctrl USB domain: USB clock module enable on for good
 *   4. GPC powers the USB PHYs (USB_1: the Verdin's USB-C, USB_2: the
 *      carrier's hub)
 */
static void imx8mp_board_usb_power() {
	imx8mp_clk_on(IMX8MP_HSIO_AXI_NAME, 500000000UL);
	imx8mp_clk_on(IMX8MP_USB_CORE_REF_NAME, 24000000UL);
	imx8mp_clk_on(IMX8MP_USB_PHY_REF_NAME, 24000000UL);
	if (imx8mp_power_on(IMX8MP_POWER_HSIOMIX_NAME) == 1) {
		UARTDebugOut("[imx8mp]: HSIOMIX did not power up, no USB \r\n");
		return;
	}
	imx8mp_power_on(IMX8MP_POWER_HSIO_USB_NAME);
	imx8mp_power_on(IMX8MP_POWER_USB1_PHY_NAME);
	imx8mp_power_on(IMX8MP_POWER_USB2_PHY_NAME);
	UARTDebugOut("[imx8mp]: USB power and clocks ready \r\n");
}

/**
 * @brief imx8mp_board_gpu_power -- GPUMIX and its two Vivante cores
 * (vivante.dll drives them), as pgc_gpumix / pgc_gpu2d / pgc_gpu3d in the
 * SoC device tree, at nominal-voltage rates:
 *
 *   1. the mix's bus clocks (GPU AXI 400 MHz, GPU AHB 200 MHz) and the core
 *      clocks (GC7000UL core + shader, GC520L, 800 MHz each): a domain's
 *      reset propagates on its clocks while it powers up
 *   2. GPC powers GPUMIX, then the 2D and 3D domains inside it
 */
static void imx8mp_board_gpu_power() {
	imx8mp_clk_on(IMX8MP_GPU_AXI_NAME, 400000000UL);
	imx8mp_clk_on(IMX8MP_GPU_AHB_NAME, 200000000UL);
	imx8mp_clk_on(IMX8MP_GPU3D_CORE_NAME, 800000000UL);
	imx8mp_clk_on(IMX8MP_GPU3D_SHADER_NAME, 800000000UL);
	imx8mp_clk_on(IMX8MP_GPU2D_NAME, 800000000UL);
	if (imx8mp_power_on(IMX8MP_POWER_GPUMIX_NAME) == 1) {
		UARTDebugOut("[imx8mp]: GPUMIX did not power up, no GPU \r\n");
		return;
	}
	imx8mp_power_on(IMX8MP_POWER_GPU2D_NAME);
	imx8mp_power_on(IMX8MP_POWER_GPU3D_NAME);
	UARTDebugOut("[imx8mp]: GPU power and clocks ready \r\n");
}

/**
 * @brief imx8mp_board_vpu_power -- VPUMIX and its two Hantro decoders
 * (vpu.dll drives them), as pgc_vpumix / vpumix_blk_ctrl in the SoC device
 * tree, at nominal-voltage rates:
 *
 *   1. the bus clock (VPU_BUS) and the G1 / G2 core clocks, 400 MHz each
 *      from SYS_PLL1_800M (the nominal limits are 600 / 600 / 500 MHz)
 *   2. GPC powers VPUMIX; its bus callback ungates the decoder clocks in
 *      the VPU blk-ctrl so the bridge handshake completes, and sets the
 *      codec "fuse" enables
 *   3. each decoder: held in reset with its clock on while its GPC domain
 *      powers up, then released (as the Linux blk-ctrl driver does)
 */
static void imx8mp_board_vpu_power() {
	imx8mp_clk_on(IMX8MP_VPU_BUS_NAME, 400000000UL);
	imx8mp_clk_on(IMX8MP_VPU_G1_NAME, 400000000UL);
	imx8mp_clk_on(IMX8MP_VPU_G2_NAME, 400000000UL);
	if (imx8mp_power_on(IMX8MP_POWER_VPUMIX_NAME) == 1) {
		UARTDebugOut("[imx8mp]: VPUMIX did not power up, no VPU \r\n");
		return;
	}
	imx8mp_vpublk_reset(IMX8MP_VPUBLK_G1, true);
	imx8mp_power_on(IMX8MP_POWER_VPU_G1_NAME);
	bordoisila_delay_us(5);
	imx8mp_vpublk_reset(IMX8MP_VPUBLK_G1, false);
	imx8mp_vpublk_reset(IMX8MP_VPUBLK_G2, true);
	imx8mp_power_on(IMX8MP_POWER_VPU_G2_NAME);
	bordoisila_delay_us(5);
	imx8mp_vpublk_reset(IMX8MP_VPUBLK_G2, false);
	UARTDebugOut("[imx8mp]: VPU power and clocks ready \r\n");
}

/**
 * @brief imx8mp_board_audio_power -- AUDIOMIX for the Dahlia's headphone
 * jack (imx8snd.dll drives SAI1, SDMA2 and the WM8904 codec), at the rates
 * the SoC device tree assigns:
 *
 *   1. the mix's bus clocks first (pgc_audio: AUDIO_AHB 400 MHz and
 *      AUDIO_AXI 800 MHz, both from SYS_PLL1_800M)
 *   2. GPC powers AUDIOMIX (its ADB handshake needs nothing from the
 *      blk-ctrl, unlike HSIO / HDMI)
 *   3. SAI1 at 24.576 MHz from AUDIO_PLL1 (the codec's MCLK, 512 * 48 kHz)
 *      and I2C4 at 24 MHz for the codec's control bus
 */
static void imx8mp_board_audio_power() {
	imx8mp_clk_on(IMX8MP_AUDIO_AHB_NAME, 400000000UL);
	imx8mp_clk_on(IMX8MP_AUDIO_AXI_NAME, 800000000UL);
	if (imx8mp_power_on(IMX8MP_POWER_AUDIOMIX_NAME) == 1) {
		UARTDebugOut("[imx8mp]: AUDIOMIX did not power up, no audio \r\n");
		return;
	}
	imx8mp_clk_on(IMX8MP_SAI1_NAME, 24576000UL);
	imx8mp_clk_on(IMX8MP_I2C4_NAME, 24000000UL);
	UARTDebugOut("[imx8mp]: audio power and clocks ready \r\n");
}

/**
 * @brief imx8mp_board_initiailze -- initialize required 
 * subsystems of board
 */
void imx8mp_board_initialize() {
	/* first: U-Boot left WDOG1 running and nothing services it until the
	 * scheduler tick does */
	imx8mp_wdog_init();
	/** initialize the ccm module **/
	imx8mp_gpc_init();
	imx8mp_pll_init();
	/* before the clock tree reads the PLL rates back */
	if (imx8mp_audio_pll1_enable())
		UARTDebugOut("[imx8mp]: AUDIO_PLL1 did not lock \r\n");
	imx8mp_blkctrl_init();
	imx8mp_ccm_init();
	imx8mp_gate_init();

	imx8mp_board_init_defaults();
	imx8mp_board_usb_power();
	imx8mp_board_audio_power();
	imx8mp_board_gpu_power();
	imx8mp_board_vpu_power();
	imx8mp_wdog_ping();
}

#endif