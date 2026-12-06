/**
* @file imx8mp_blkctrl.c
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

#if defined(__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__) || defined(__TARGET_BOARD_IMX8MP_SOC__)

#include <Board/imx8mp/imx8mp_blkctrl.h>
#include <bordoisila_bits.h>
#include <bordoisila_io.h>
#include <_null.h>
#include <Log/klog.h>
#include <Drivers/core.h>
#include <Drivers/res.h>
#include <Mm/kmalloc.h>
#include <string.h>
#include <Drivers/uart.h>
#include <Mm/vmmngr.h>

#define IMX8MP_BLK_CTRL_DDR	  0x3D000000
#define IMX8MP_BLK_CTRL_HSIO  0x32F10000
#define IMX8MP_BLK_CTRL_MEDIA 0x32EC0000
#define IMX8MP_BLK_CTRLAUDIO  0x30E20000
#define IMX8MP_BLK_CTRL_VPU	  0x38330000
#define IMX8MP_BLK_CTRL_HDMI  0x32FC0000

#define BLK_SFT_RSTN	   0x0
#define BLK_CLK_EN		   0x4
#define BLK_MIPI_RESET_DIV 0x8

static uint64_t blk_ctl_hdmi;
static uint64_t blk_ctl_hsio;
static uint64_t blk_ctl_vpu;

/* HSIO blk-ctrl GPR_REG0: clock module enables of its two masters */
#define HSIO_GPR_REG0             0x0
#define HSIO_USB_CLOCK_MODULE_EN  BORDOISILA_BIT(1)

typedef struct _imx8mp_blk_map_ {
	int blk_id;
	uint64_t reg;
	uint32_t rst_mask;
	uint32_t clk_mask;
} imx8mp_blk_map;

static imx8mp_blk_map _map[20];

#define BLK_MAP_ENTRY(n, _id, _reg, _rst_mask, _clk_mask)                                          \
	_map[n].blk_id = _id;                                                                          \
	_map[n].reg = _reg;                                                                            \
	_map[n].rst_mask = _rst_mask;                                                                  \
	_map[n].clk_mask = _clk_mask;

static int _blkctrl_poweron(BordoisilaPower* pwr) {
	if (!pwr)
		return 1;

	if (!pwr->res.data)
		return 1;

	if (pwr->res.is_running)
		return 1;

	imx8mp_blk_map* blk = (imx8mp_blk_map*)pwr->res.data;
	if (imx8mp_blkctl_powerup(blk->blk_id))
		return 1;

	if (imx8mp_blkctrl_release_reset(blk->blk_id))
		return 1;

	pwr->res.is_running = 1;
	return 0;
}

static int _blkctrl_powerdn(BordoisilaPower* pwr) {
	BPrintK(BORDOISILA_WARN, "blkctrl imx8mp power down not implemented \r\n");
	return 0;
}

static void imx8mp_blk_create_ke_resource(char* name, void* data) {
	BordoisilaPower* pwr = (BordoisilaPower*)kmalloc(sizeof(BordoisilaPower));
	if (!pwr)
		return;
	/* every field not set below (parent_bus_enable!) must read as 0 */
	memset(pwr, 0, sizeof(BordoisilaPower));
	strcpy(pwr->res.name, name);
	pwr->res.is_running = false;
	pwr->res.res_type = BORDOISILA_DRIVER_RES_POWER;
	pwr->res.data = data;
	pwr->power_on = _blkctrl_poweron;
	pwr->power_down = _blkctrl_powerdn;
	if (BordoisilaDriverResourceRegister((BordoisilaDriverResource*)pwr)) {
		BPrintK(BORDOISILA_ERROR, "failed to register kernel power resource : %s \r\n", name);
	}
}

/**
 * @brief imx8mp_blkctl_init -- register the block control
 * registry, for now, only MEDIA domain is entered
 */
void imx8mp_blkctrl_init() {
	for (int i = 0; i < 20; i++)
		memset(&_map[i], 0, sizeof(imx8mp_blk_map));

	uint64_t blk_ctl_ddr = (uint64_t)AuMapMMIO(IMX8MP_BLK_CTRL_DDR, 1);
	uint64_t blk_ctl_audio = (uint64_t)AuMapMMIO(IMX8MP_BLK_CTRLAUDIO, 1);
	blk_ctl_hdmi = (uint64_t)AuMapMMIO(IMX8MP_BLK_CTRL_HDMI, 1);
	blk_ctl_hsio = (uint64_t)AuMapMMIO(IMX8MP_BLK_CTRL_HSIO, 1);
	uint64_t blk_ctl_media = (uint64_t)AuMapMMIO(IMX8MP_BLK_CTRL_MEDIA, 1);
	blk_ctl_vpu = (uint64_t)AuMapMMIO(IMX8MP_BLK_CTRL_VPU, 1);

	UARTDebugOut("BLK_CTL_DDR : %x \r\n", blk_ctl_ddr);
	UARTDebugOut("BLK_CTL_AUDIO : %x \r\n", blk_ctl_audio);
	UARTDebugOut("BLK_CTL_HDMI : %x \r\n", blk_ctl_hdmi);
	UARTDebugOut("BLK_CTL_HSIO : %x \r\n", blk_ctl_hsio);
	UARTDebugOut("BLK_CTL_MEDIA : %x \r\n", blk_ctl_media);
	UARTDebugOut("BLK_CTL_VPU : %x \r\n", blk_ctl_vpu);

	int n = 0;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_MIPI_DSI_1,
				  blk_ctl_media,
				  BORDOISILA_BIT(0) | BORDOISILA_BIT(1),
				  BORDOISILA_BIT(0) | BORDOISILA_BIT(1));

	imx8mp_blk_create_ke_resource("mediablk_pd_mipi_dsi_1", &_map[n]);
	n++;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_MIPI_CSI2_1,
				  blk_ctl_media,
				  BORDOISILA_BIT(2) | BORDOISILA_BIT(3),
				  BORDOISILA_BIT(2) | BORDOISILA_BIT(3));
	imx8mp_blk_create_ke_resource("mediablk_pd_mipi_csi2_1", &_map[n]);
	n++;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_LCDIF_1,
				  blk_ctl_media,
				  BORDOISILA_BIT(4) | BORDOISILA_BIT(5) | BORDOISILA_BIT(23),
				  BORDOISILA_BIT(4) | BORDOISILA_BIT(5) | BORDOISILA_BIT(23));

	imx8mp_blk_create_ke_resource("mediablk_pd_lcdif1", &_map[n]);
	n++;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_ISI,
				  blk_ctl_media,
				  BORDOISILA_BIT(6) | BORDOISILA_BIT(7),
				  BORDOISILA_BIT(6) | BORDOISILA_BIT(7));

	imx8mp_blk_create_ke_resource("mediablk_pd_isi", &_map[n]);
	n++;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_MIPI_CSI2_2,
				  blk_ctl_media,
				  BORDOISILA_BIT(9) | BORDOISILA_BIT(10),
				  BORDOISILA_BIT(9) | BORDOISILA_BIT(10));

	imx8mp_blk_create_ke_resource("mediablk_pd_mipi_csi2_2", &_map[n]);
	n++;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_LCDIF_2,
				  blk_ctl_media,
				  BORDOISILA_BIT(11) | BORDOISILA_BIT(12) | BORDOISILA_BIT(24),
				  BORDOISILA_BIT(11) | BORDOISILA_BIT(12) | BORDOISILA_BIT(24));
	imx8mp_blk_create_ke_resource("mediablk_pd_lcdif_2", &_map[n]);
	n++;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_ISP,
				  blk_ctl_media,
				  BORDOISILA_BIT(16) | BORDOISILA_BIT(17) | BORDOISILA_BIT(18),
				  BORDOISILA_BIT(16) | BORDOISILA_BIT(17) | BORDOISILA_BIT(18));
	imx8mp_blk_create_ke_resource("mediablk_pd_isp", &_map[n]);
	n++;

	BLK_MAP_ENTRY(n,
				  IMX8MP_MEDIABLK_PD_DWE,
				  blk_ctl_media,
				  BORDOISILA_BIT(19) | BORDOISILA_BIT(20) | BORDOISILA_BIT(21),
				  BORDOISILA_BIT(19) | BORDOISILA_BIT(20) | BORDOISILA_BIT(21));
	imx8mp_blk_create_ke_resource("mediablk_pd_dwe", &_map[n]);
	n++;

	BLK_MAP_ENTRY(
		n, IMX8MP_MEDIABLK_PD_MIPI_DSI_2, blk_ctl_media, BORDOISILA_BIT(22), BORDOISILA_BIT(22));
	imx8mp_blk_create_ke_resource("mediablk_pd_mipi_dsi_2", &_map[n]);

	n++;
	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_IRQSTEER, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_irqsteer", &_map[n]);

	n++;

	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_LCDIF, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_lcdif", &_map[n]);

	n++;

	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_PAI, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_pai", &_map[n]);

	n++;

	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_PVI, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_pvi", &_map[n]);

	n++;

	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_TRNG, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_trng", &_map[n]);

	n++;

	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_HDMI_TX, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_hdmi_tx", &_map[n]);

	n++;

	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_HDMI_TX_PHY, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_hdmi_tx_phy", &_map[n]);

	n++;

	BLK_MAP_ENTRY(n, IMX8MP_HDMIBLK_PD_HRV, blk_ctl_hdmi, 0, 0);
	imx8mp_blk_create_ke_resource("hdmiblk_pd_hrv", &_map[n]);

	n++;

	/* HSIOMIX: the USB domain (both DWC3 cores). Its PHY domains are GPC
	 * only (power_domain_usb1_phy / usb2_phy). */
	BLK_MAP_ENTRY(n, IMX8MP_HSIOBLK_PD_USB, blk_ctl_hsio, 0, 0);
	imx8mp_blk_create_ke_resource("hsioblk_pd_usb", &_map[n]);
}

static int imx8mp_hdmi_poweron(imx8mp_blk_map* domain, uint32_t id);

static imx8mp_blk_map* imx8mp_blkctl_find(uint32_t id) {
	for (int i = 0; i < 20; i++) {
		if (_map[i].blk_id == id) {
			return &_map[i];
		}
	}

	return NULL;
}

int imx8mp_blkctl_powerup(uint32_t id) {
	imx8mp_blk_map* domain = imx8mp_blkctl_find(id);
	if (!domain) {
		BPrintK(BORDOISILA_ERROR, "imx8mp-blk-ctl id : %d, not found \r\n", id);
		return 1;
	}

	/** TODO: take care of the reg if it's mapped using AuMapMMIO **/
	if (domain->reg == blk_ctl_hdmi) {
		return imx8mp_hdmi_poweron(domain, id);
	}
	if (domain->reg == blk_ctl_hsio) {
		/* HSIO has no reset/clock-enable pair per domain: the USB domain
		 * is one clock module enable, left on (Linux does the same) */
		if (id != IMX8MP_HSIOBLK_PD_USB)
			return 1;
		_bordoisila_writel(_bordoisila_readl(blk_ctl_hsio + HSIO_GPR_REG0) | HSIO_USB_CLOCK_MODULE_EN,
						   blk_ctl_hsio + HSIO_GPR_REG0);
		bordoisila_delay_us(5);
		return 0;
	}

	BPrintK(BORDOISILA_DEBUG, "BLK CTRL power up : %x \r\n", domain->reg);
	uint32_t bus_clk = _bordoisila_readl((uint64_t)domain->reg + BLK_CLK_EN);
	BPrintK(BORDOISILA_DEBUG, "blkctl bus val : %x, addr : %x \r\n", (domain->reg + BLK_CLK_EN));
	bus_clk |= BORDOISILA_BIT(8);
	_bordoisila_writel(bus_clk, (uint64_t)domain->reg + BLK_CLK_EN);

	uint32_t bus_rstn = _bordoisila_readl((uint64_t)domain->reg + BLK_SFT_RSTN);
	BPrintK(
		BORDOISILA_DEBUG, "bus rstn : %x , addr : %x \r\n", bus_rstn, (domain->reg + BLK_SFT_RSTN));
	bus_rstn |= BORDOISILA_BIT(8);
	_bordoisila_writel(bus_rstn, (uint64_t)domain->reg + BLK_SFT_RSTN);

	/** device reset assert **/
	uint32_t rstn = _bordoisila_readl((uint64_t)domain->reg + BLK_SFT_RSTN);
	BPrintK(BORDOISILA_DEBUG, "rstn : %x , addr : %x \r\n", rstn, (domain->reg + BLK_SFT_RSTN));
	rstn &= ~domain->rst_mask;
	_bordoisila_writel(rstn, (uint64_t)domain->reg + BLK_SFT_RSTN);

	uint32_t clken = _bordoisila_readl((uint64_t)domain->reg + BLK_CLK_EN);
	clken |= domain->clk_mask;
	_bordoisila_writel(clken, (uint64_t)domain->reg + BLK_CLK_EN);

	/* let the reset propagate with the clocks running */
	bordoisila_delay_us(5);

	BPrintK(BORDOISILA_INFO, "imx8mp-blkctrl: id : %d powered properly \r\n", domain->blk_id);
	return 0;
}

int imx8mp_blkctrl_release_reset(uint32_t id) {
	imx8mp_blk_map* domain = imx8mp_blkctl_find(id);
	if (!domain) {
		BPrintK(BORDOISILA_ERROR, "imx8mp-blk-ctl id : %d, not found \r\n", id);
		return 1;
	}

	/* domain->reg is the mapped address: compare against the mapping,
	 * not the physical 0x32FC0000 (that never matched) */
	if (domain->reg == blk_ctl_hdmi || domain->reg == blk_ctl_hsio)
		return 0;

	uint32_t rstn = _bordoisila_readl((uint64_t)domain->reg + BLK_SFT_RSTN);
	rstn |= domain->rst_mask;
	_bordoisila_writel(rstn, (uint64_t)domain->reg + BLK_SFT_RSTN);

	BPrintK(BORDOISILA_INFO, "imx8mp-blkctrl: id : %d reset deasserted \r\n", domain->blk_id);
	return 0;
}

/**
 * =======================================================================
 * HDMI BLK CONTROL Management
 *========================================================================
 */

#define HDMI_RTX_RESET_CTL0		  0x20
#define HDMI_RTX_CLK_CTL0		  0x40
#define HDMI_RTX_CLK_CTL1		  0x50
#define HDMI_RTX_CLK_CTL2		  0x60
#define HDMI_RTX_CLK_CTL3		  0x70
#define HDMI_RTX_CLK_CTL4		  0x80
#define HDMI_TX_CONTROL0		  0x200
#define HDMI_LCDIF_NOC_HURRY_MASK BORDOISILA_GENMASK(14, 12)

/* set and clear helpers on the HDMI blk-ctrl (read, modify, write) */
static inline void hdmi_blk_set(uint32_t off, uint32_t bits) {
	_bordoisila_writel(_bordoisila_readl(blk_ctl_hdmi + off) | bits, blk_ctl_hdmi + off);
}

static inline void hdmi_blk_clr(uint32_t off, uint32_t bits) {
	_bordoisila_writel(_bordoisila_readl(blk_ctl_hdmi + off) & ~bits, blk_ctl_hdmi + off);
}

/**
 * @brief imx8mp_hdmi_bus_init -- HDMIMIX just got power: put the blk-ctrl
 * in a known state and bring up its bus
 *
 * Unlike the other mixes, the HDMI blk-ctrl keeps its reset and clock
 * registers across a power cycle, so a clean reset pulse needs everything
 * asserted first: clear RTX_RESET_CTL0 and RTX_CLK_CTL0/1, then enable the
 * bus clocks (CLK_CTL0 bits 0, 1, 10) and release the ADB reset
 * (RESET_CTL0 bit 0). The GPC's ADB-400 handshake acknowledges after this.
 * Must run after the GPC power up, never before (the registers sit inside
 * the mix).
 */
static void imx8mp_hdmi_bus_init(BordoisilaPower* power) {
	if (!power)
		return;
	_bordoisila_writel(0, blk_ctl_hdmi + HDMI_RTX_RESET_CTL0);
	_bordoisila_writel(0, blk_ctl_hdmi + HDMI_RTX_CLK_CTL0);
	_bordoisila_writel(0, blk_ctl_hdmi + HDMI_RTX_CLK_CTL1);
	hdmi_blk_set(HDMI_RTX_CLK_CTL0, BORDOISILA_BIT(0) | BORDOISILA_BIT(1) | BORDOISILA_BIT(10));
	hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(0));
	bordoisila_delay_us(5);
	UARTDebugOut("[imx8mp-blkctrl]: hdmi bus up, CLK_CTL0 %x RESET_CTL0 %x \r\n",
				 _bordoisila_readl(blk_ctl_hdmi + HDMI_RTX_CLK_CTL0),
				 _bordoisila_readl(blk_ctl_hdmi + HDMI_RTX_RESET_CTL0));
}

/**
 * @brief media_parent_bus_callback -- called by the GPC once MEDIAMIX is
 * powered: enable the media blk-ctrl bus clock and release its bus reset
 * (bit 8 of BLK_CLK_EN / BLK_SFT_RSTN), which lets the ADB-400 handshake
 * acknowledge
 */
int media_parent_bus_callback(BordoisilaPower* power) {
	(void)power;
	uint64_t media = 0;
	for (int i = 0; i < 20; i++) {
		if (_map[i].blk_id == IMX8MP_MEDIABLK_PD_LCDIF_1 && _map[i].reg) {
			media = _map[i].reg;
			break;
		}
	}
	if (!media)
		return 1;
	_bordoisila_writel(_bordoisila_readl(media + BLK_CLK_EN) | BORDOISILA_BIT(8), media + BLK_CLK_EN);
	_bordoisila_writel(_bordoisila_readl(media + BLK_SFT_RSTN) | BORDOISILA_BIT(8),
					   media + BLK_SFT_RSTN);
	bordoisila_delay_us(5);
	return 0;
}

/**
 * @brief hsio_parent_bus_callback -- called by the GPC once HSIOMIX is
 * powered. The ADB-400 bridge of the mix acknowledges its handshake only
 * while the USB clock module runs, so pulse GPR_REG0's USB clock enable
 * (the USB root clock is on already, board code); the USB domain sets it
 * for good later.
 */
int hsio_parent_bus_callback(BordoisilaPower* power) {
	(void)power;
	if (!blk_ctl_hsio)
		return 1;
	_bordoisila_writel(_bordoisila_readl(blk_ctl_hsio + HSIO_GPR_REG0) | HSIO_USB_CLOCK_MODULE_EN,
					   blk_ctl_hsio + HSIO_GPR_REG0);
	bordoisila_delay_us(5);
	_bordoisila_writel(_bordoisila_readl(blk_ctl_hsio + HSIO_GPR_REG0) & ~HSIO_USB_CLOCK_MODULE_EN,
					   blk_ctl_hsio + HSIO_GPR_REG0);
	return 0;
}

/**
 * @brief hdmi_parent_bus_callback -- called by the GPC once HDMIMIX is
 * powered (see imx8mp_pwr_on)
 */
/*
 * VPU blk-ctrl (0x38330000): BLK_SFT_RSTN / BLK_CLK_EN bit 0 is G2, bit 1
 * G1, bit 2 the VC8000E encoder. The ADB bridge of VPUMIX has no reset or
 * clock bit of its own: it runs on the decoders' clocks, so they are
 * ungated (with the decoders held in reset) for the bridge handshake to
 * complete. Then the "fuse" words at 0x08..0x14 are set to all ones,
 * which enables the codecs.
 */
int vpu_parent_bus_callback(BordoisilaPower* power) {
	(void)power;
	if (!blk_ctl_vpu)
		return 1;
	uint32_t all = BORDOISILA_BIT(0) | BORDOISILA_BIT(1) | BORDOISILA_BIT(2);
	_bordoisila_writel(_bordoisila_readl(blk_ctl_vpu + BLK_SFT_RSTN) & ~all, blk_ctl_vpu + BLK_SFT_RSTN);
	_bordoisila_writel(_bordoisila_readl(blk_ctl_vpu + BLK_CLK_EN) | all, blk_ctl_vpu + BLK_CLK_EN);
	bordoisila_delay_us(5);
	for (uint32_t off = 0x08; off <= 0x14; off += 4)
		_bordoisila_writel(0xFFFFFFFF, blk_ctl_vpu + off);
	return 0;
}

/*
 * imx8mp_vpublk_reset -- hold (assert true) or release one VPU core's
 * reset in the VPU blk-ctrl; its clock enable is set either way (the core
 * powers up in reset with its clock running, then reset is released)
 */
int imx8mp_vpublk_reset(uint32_t core_mask, bool assert) {
	if (!blk_ctl_vpu)
		return 1;
	_bordoisila_writel(_bordoisila_readl(blk_ctl_vpu + BLK_CLK_EN) | core_mask, blk_ctl_vpu + BLK_CLK_EN);
	uint32_t rst = _bordoisila_readl(blk_ctl_vpu + BLK_SFT_RSTN);
	rst = assert ? (rst & ~core_mask) : (rst | core_mask);
	_bordoisila_writel(rst, blk_ctl_vpu + BLK_SFT_RSTN);
	return 0;
}

int hdmi_parent_bus_callback(BordoisilaPower* power) {
	BPrintK(BORDOISILA_INFO, "imx8mp enabling hdmi parent bus \r\n");
	imx8mp_hdmi_bus_init(power);
	return 0;
}

/**
 * @brief imx8mp_hdmi_poweron -- clocks and resets of one HDMI blk-ctrl
 * domain. The upstream clocks of the domain are running already; for the
 * PHY domain the GPC HDMI_PHY power up comes after this (board code).
 */
static int imx8mp_hdmi_poweron(imx8mp_blk_map* domain, uint32_t id) {
	(void)domain;
	switch (id) {
	case IMX8MP_HDMIBLK_PD_IRQSTEER:
		hdmi_blk_set(HDMI_RTX_CLK_CTL0, BORDOISILA_BIT(9));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(16));
		break;
	case IMX8MP_HDMIBLK_PD_LCDIF:
		hdmi_blk_set(HDMI_RTX_CLK_CTL0, BORDOISILA_BIT(16) | BORDOISILA_BIT(17) |
											BORDOISILA_BIT(18) | BORDOISILA_BIT(19) |
											BORDOISILA_BIT(20));
		hdmi_blk_set(HDMI_RTX_CLK_CTL1, BORDOISILA_BIT(11));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(4) | BORDOISILA_BIT(5) | BORDOISILA_BIT(6));
		/* NoC hurry level 7 for the LCDIF read master */
		hdmi_blk_set(HDMI_TX_CONTROL0, BORDOISILA_PREP_FIELD(HDMI_LCDIF_NOC_HURRY_MASK, 7));
		break;
	case IMX8MP_HDMIBLK_PD_PAI:
		hdmi_blk_set(HDMI_RTX_CLK_CTL1, BORDOISILA_BIT(17));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(18));
		break;
	case IMX8MP_HDMIBLK_PD_PVI:
		hdmi_blk_set(HDMI_RTX_CLK_CTL1, BORDOISILA_BIT(28));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(22));
		break;
	case IMX8MP_HDMIBLK_PD_TRNG:
		hdmi_blk_set(HDMI_RTX_CLK_CTL1, BORDOISILA_BIT(27) | BORDOISILA_BIT(30));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(20));
		break;
	case IMX8MP_HDMIBLK_PD_HDMI_TX:
		hdmi_blk_set(HDMI_RTX_CLK_CTL0, BORDOISILA_BIT(2) | BORDOISILA_BIT(4) | BORDOISILA_BIT(5));
		hdmi_blk_set(HDMI_RTX_CLK_CTL1, BORDOISILA_BIT(12) | BORDOISILA_BIT(13) |
											BORDOISILA_BIT(14) | BORDOISILA_BIT(15) |
											BORDOISILA_BIT(16) | BORDOISILA_BIT(18) |
											BORDOISILA_BIT(19) | BORDOISILA_BIT(20) |
											BORDOISILA_BIT(21));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(7) | BORDOISILA_BIT(10) | BORDOISILA_BIT(11));
		hdmi_blk_set(HDMI_TX_CONTROL0, BORDOISILA_BIT(1));
		break;
	case IMX8MP_HDMIBLK_PD_HDMI_TX_PHY:
		/* PHY APB + reference clocks, PHY out of reset, and TX_CONTROL0
		 * bit 3 cleared (it holds the PHY powered down). Bits 1/2 of
		 * TX_CONTROL0 are not the PHY's: bit 1 belongs to the HDMI TX
		 * domain above. */
		hdmi_blk_set(HDMI_RTX_CLK_CTL0, BORDOISILA_BIT(7));
		hdmi_blk_set(HDMI_RTX_CLK_CTL1, BORDOISILA_BIT(22) | BORDOISILA_BIT(24));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(12));
		hdmi_blk_clr(HDMI_TX_CONTROL0, BORDOISILA_BIT(3));
		break;
	case IMX8MP_HDMIBLK_PD_HRV:
		hdmi_blk_set(HDMI_RTX_CLK_CTL1, BORDOISILA_BIT(3) | BORDOISILA_BIT(4) | BORDOISILA_BIT(5));
		hdmi_blk_set(HDMI_RTX_RESET_CTL0, BORDOISILA_BIT(15));
		break;
	default:
		return 1;
	}
	bordoisila_delay_us(5);
	UARTDebugOut("[imx8mp-blkctrl]: hdmi domain %d: CLK0 %x CLK1 %x RST %x TXC %x \r\n", id,
				 _bordoisila_readl(blk_ctl_hdmi + HDMI_RTX_CLK_CTL0),
				 _bordoisila_readl(blk_ctl_hdmi + HDMI_RTX_CLK_CTL1),
				 _bordoisila_readl(blk_ctl_hdmi + HDMI_RTX_RESET_CTL0),
				 _bordoisila_readl(blk_ctl_hdmi + HDMI_TX_CONTROL0));
	return 0;
}

#endif