/**
* @file imx8mp-samsung-phy.cpp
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

#include "imx8mp_hdmi_tx_c.h"
#include <Drivers/core.h>
#include <Drivers/res.h>
#include <bordoisila_bits.h>
#include <bordoisila_io.h>
#include <Drivers/uart.h>
#include "hdmi_log.h"
#include <Mm/vmmngr.h>
#include <stdint.h>
#include <_null.h>

/*
 * Samsung HDMI 2.0 TX PHY of the i.MX8M Plus HDMIMIX (RM 13.10.3).
 *
 * The PHY has byte wide registers at a 4 byte stride and one PLL. The PLL
 * runs off the 24 MHz HDMI_24M reference and produces the TMDS clock,
 * which also feeds LCDIF3 as its pixel clock, so a locked PLL at the mode's
 * pixel clock is the first thing the HDMI pipeline needs.
 *
 * Register fields used here:
 *   REG01 [3:0]  PMS P (pre divider)        REG02        PMS M (multiplier)
 *   REG03 [7:4]  PMS S - 1 (post divider)   REG04..07    fractional part
 *   REG12 [5:4]  lock detector clock divider (FLD_CK_DIV)
 *   REG13        lock detector target code [7:0]
 *   REG14 [7:4]  lock detector tolerance, [3:1] RP code, [0] target [8]
 *   REG21 [7]    TX clock inversion, [3:0] PMS S again
 *   REG33 [7]    MODE_SET_DONE (start), [1] FIX_DA
 *   REG34 [7]    PHY_READY, [6] PLL_LOCK, [5] PHY_CLK_READY
 *
 * Prerequisites (KernelAA64/Board/imx8mp, imx8mp_board_init_defaults):
 * HDMIMIX powered with its blk-ctrl bus up, HDMI_APB and HDMI_24M running,
 * the blk-ctrl PHY domain (RTX_CLK_CTL1 bits 22/24, RTX_RESET_CTL0 bit 12,
 * TX_CONTROL0 bit 3 clear) and then the GPC HDMI_PHY domain.
 */

#define SAMSUNG_PHY_PHYS     0x32FDFF00ULL
#define HDMI_BLK_CTRL_PHYS   0x32FC0000ULL
#define CCM_PHYS             0x30380000ULL
#define GPC_PHYS             0x303A0000ULL

#define PHY_REF_HZ           24000000UL
#define PHY_LOCK_TIMEOUT_US  20000

#define REG01_P_MASK         BORDOISILA_GENMASK(3, 0)
#define REG03_S_MASK         BORDOISILA_GENMASK(7, 4)
#define REG12_FLD_DIV_MASK   BORDOISILA_GENMASK(5, 4)
#define REG13_TG_LOW_MASK    BORDOISILA_GENMASK(7, 0)
#define REG14_TOL_MASK       BORDOISILA_GENMASK(7, 4)
#define REG14_RP_MASK        BORDOISILA_GENMASK(3, 1)
#define REG14_TG_HIGH_MASK   BORDOISILA_GENMASK(0, 0)
#define REG21_TX_CK_INV      BORDOISILA_BIT(7)
#define REG21_S_MASK         BORDOISILA_GENMASK(3, 0)
#define REG33_MODE_SET_DONE  BORDOISILA_BIT(7)
#define REG33_FIX_DA         BORDOISILA_BIT(1)
#define REG34_PHY_READY      BORDOISILA_BIT(7)
#define REG34_PLL_LOCK       BORDOISILA_BIT(6)
#define REG34_PHY_CLK_READY  BORDOISILA_BIT(5)

#define PHY_REG(reg)         ((reg) * 4)
#define PHY_PLL_DIV_REGS_NUM 7

#ifndef MHZ
#define MHZ (1000UL * 1000UL)
#endif

struct phy_config {
	uint32_t pixclk;
	uint8_t pll_div_regs[PHY_PLL_DIV_REGS_NUM]; /* REG01 .. REG07 */
};

struct reg_settings {
	uint8_t reg;
	uint8_t val;
};

/* PLL settings per pixel clock: P, M, S, then the fractional registers
 * REG04..07. Values from NXP's reference settings. */
static const struct phy_config phy_pll_cfg[] = {
	{ 22250000, {0xd1,0x4b,0xf1,0x89,0x88,0x80,0x40}},
	{ 23750000, {0xd1,0x50,0xf1,0x86,0x85,0x80,0x40}},
	{ 24024000, {0xd1, 0x50, 0xf1, 0x99, 0x02, 0x80, 0x40}},
	{ 25175000, {0xd1, 0x54, 0xfc, 0xcc, 0x91, 0x80, 0x40}},
	{ 26750000, {0xd1, 0x5a, 0xf2, 0x89, 0x88, 0x80, 0x40}},
	{ 27027000, {0xd1, 0x5a, 0xf2, 0xfd, 0x0c, 0x80, 0x40}},
	{ 29500000, {0xd1, 0x62, 0xf4, 0x95, 0x08, 0x80, 0x40}},
	{ 30750000, {0xd1, 0x66, 0xf4, 0x82, 0x01, 0x88, 0x45}},
	{ 30888000, {0xd1, 0x66, 0xf4, 0x99, 0x18, 0x88, 0x45}},
	{ 33750000, {0xd1, 0x70, 0xf4, 0x82, 0x01, 0x80, 0x40}},
	{ 35000000, {0xd1, 0x58, 0xb8, 0x8b, 0x88, 0x80, 0x40}},
	{ 36036000, {0xd1, 0x5a, 0xb2, 0xfd, 0x0c, 0x80, 0x40}},
	{ 43243200, {0xd1, 0x5a, 0x92, 0xfd, 0x0c, 0x80, 0x40}},
	{ 44500000, {0xd1, 0x5c, 0x92, 0x98, 0x11, 0x84, 0x41}},
	{ 47000000, {0xd1, 0x62, 0x94, 0x95, 0x82, 0x80, 0x40}},
	{47500000,  {0xd1, 0x63, 0x96, 0xa1, 0x82, 0x80, 0x40}},
	{ 50349650, {0xd1, 0x54, 0x7c, 0xc3, 0x8f, 0x80, 0x40}},
	{ 53250000, {0xd1, 0x58, 0x72, 0x84, 0x03, 0x82, 0x41}},
	{ 53500000, {0xd1, 0x5a, 0x72, 0x89, 0x88, 0x80, 0x40}},
	{ 54054000, {0xd1, 0x5a, 0x72, 0xfd, 0x0c, 0x80, 0x40}},
	{ 59000000, {0xd1, 0x62, 0x74, 0x95, 0x08, 0x80, 0x40}},
	{ 59340659, {0xd1, 0x62, 0x74, 0xdb, 0x52, 0x88, 0x47}},
	{ 61500000, {0xd1, 0x66, 0x74, 0x82, 0x01, 0x88, 0x45}},
	{ 63500000, {0xd1, 0x69, 0x74, 0x89, 0x08, 0x80, 0x40}},
	{ 67500000, {0xd1, 0x54, 0x52, 0x87, 0x03, 0x80, 0x40}},
	{ 70000000, {0xd1, 0x58, 0x58, 0x8b, 0x88, 0x80, 0x40}},
	{ 72072000, {0xd1, 0x5a, 0x52, 0xfd, 0x0c, 0x80, 0x40}},
	{ 74176000, {0xd1, 0x5d, 0x58, 0xdb, 0xa2, 0x88, 0x41}},
	{ 74250000, {0xd1, 0x5c, 0x52, 0x90, 0x0d, 0x84, 0x41}},
	{ 78500000, {0xd1, 0x62, 0x54, 0x87, 0x01, 0x80, 0x40}},
	{ 82000000, {0xd1, 0x66, 0x54, 0x82, 0x01, 0x88, 0x45}},
	{ 82500000, {0xd1, 0x67, 0x54, 0x88, 0x01, 0x90, 0x49}},
	{ 89000000, {0xd1, 0x70, 0x54, 0x84, 0x83, 0x80, 0x40}},
	{ 90000000, {0xd1, 0x70, 0x54, 0x82, 0x01, 0x80, 0x40}},
	{ 94000000, {0xd1, 0x4e, 0x32, 0xa7, 0x10, 0x80, 0x40}},
	{ 95000000, {0xd1, 0x50, 0x31, 0x86, 0x85, 0x80, 0x40}},
	{ 98901099, {0xd1, 0x52, 0x3a, 0xdb, 0x4c, 0x88, 0x47}},
	{ 99000000, {0xd1, 0x52, 0x32, 0x82, 0x01, 0x88, 0x47}},
	{ 100699300, {0xd1, 0x54, 0x3c, 0xc3, 0x8f, 0x80, 0x40}},
	{ 102500000, {0xd1, 0x55, 0x32, 0x8c, 0x05, 0x90, 0x4b}},
	{ 104750000, {0xd1, 0x57, 0x32, 0x98, 0x07, 0x90, 0x49}},
	{ 106500000, {0xd1, 0x58, 0x32, 0x84, 0x03, 0x82, 0x41}},
	{ 107000000, {0xd1, 0x5a, 0x32, 0x89, 0x88, 0x80, 0x40}},
	{ 108108000, {0xd1, 0x5a, 0x32, 0xfd, 0x0c, 0x80, 0x40}},
	{ 118000000, {0xd1, 0x62, 0x34, 0x95, 0x08, 0x80, 0x40}},
	{ 123000000, {0xd1, 0x66, 0x34, 0x82, 0x01, 0x88, 0x45}},
	{ 127000000, {0xd1, 0x69, 0x34, 0x89, 0x08, 0x80, 0x40}},
	{ 135000000, {0xd1, 0x70, 0x34, 0x82, 0x01, 0x80, 0x40}},
	{ 135580000, {0xd1, 0x71, 0x39, 0xe9, 0x82, 0x9c, 0x5b}},
	{ 137520000, {0xd1, 0x72, 0x38, 0x99, 0x10, 0x85, 0x41}},
	{ 138750000, {0xd1, 0x73, 0x35, 0x88, 0x05, 0x90, 0x4d}},
	{ 140000000, {0xd1, 0x75, 0x36, 0xa7, 0x90, 0x80, 0x40}},
	{ 148352000, {0xd1, 0x7b, 0x35, 0xdb, 0x39, 0x90, 0x45}},
	{ 148500000, {0xd1, 0x7b, 0x35, 0x84, 0x03, 0x90, 0x45}},
	{ 154000000, {0xd1, 0x40, 0x18, 0x83, 0x01, 0x00, 0x40}},
	{ 157000000, {0xd1, 0x41, 0x11, 0xa7, 0x14, 0x80, 0x40}},
	{ 160000000, {0xd1, 0x42, 0x12, 0xa1, 0x20, 0x80, 0x40}},
	{ 162000000, {0xd1, 0x43, 0x18, 0x8b, 0x08, 0x96, 0x55}},
	{ 164000000, {0xd1, 0x45, 0x11, 0x83, 0x82, 0x90, 0x4b}},
	{ 165000000, {0xd1, 0x45, 0x11, 0x84, 0x81, 0x90, 0x4b}},
	{ 185625000, {0xd1, 0x4e, 0x12, 0x9a, 0x95, 0x80, 0x40}},
	{ 188000000, {0xd1, 0x4e, 0x12, 0xa7, 0x10, 0x80, 0x40}},
	{ 198000000, {0xd1, 0x52, 0x12, 0x82, 0x01, 0x88, 0x47}},
	{ 205000000, {0xd1, 0x55, 0x12, 0x8c, 0x05, 0x90, 0x4b}},
	{ 209500000, {0xd1, 0x57, 0x12, 0x98, 0x07, 0x90, 0x49}},
	{ 213000000, {0xd1, 0x58, 0x12, 0x84, 0x03, 0x82, 0x41}},
	{ 216216000, {0xd1, 0x5a, 0x12, 0xfd, 0x0c, 0x80, 0x40}},
	{ 254000000, {0xd1, 0x69, 0x14, 0x89, 0x08, 0x80, 0x40}},
	{ 277500000, {0xd1, 0x73, 0x15, 0x88, 0x05, 0x90, 0x4d}},
	{ 297000000, {0xd1, 0x7b, 0x15, 0x84, 0x03, 0x90, 0x45}},
};

/* the registers that do not depend on the pixel clock */
static const struct reg_settings common_phy_cfg[] = {
	{PHY_REG(0), 0x00},
	/* PHY_REG(1-7) pix clk specific */
	{PHY_REG(8), 0x4f},
	{PHY_REG(9), 0x30},
	{PHY_REG(10), 0x33},
	{PHY_REG(11), 0x65},
	/* PHY_REG(12) pix clk specific */
	/* REG13 pixclk specific */
	/* REG14 pixclk specific */
	{PHY_REG(15), 0x80},
	{PHY_REG(16), 0x6c},
	{PHY_REG(17), 0xf2},
	{PHY_REG(18), 0x67},
	{PHY_REG(19), 0x00},
	{PHY_REG(20), 0x10},
	/* REG21 pixclk specific */
	{PHY_REG(22), 0x30},
	{PHY_REG(23), 0x32},
	{PHY_REG(24), 0x60},
	{PHY_REG(25), 0x8f},
	{PHY_REG(26), 0x00},
	{PHY_REG(27), 0x00},
	{PHY_REG(28), 0x08},
	{PHY_REG(29), 0x00},
	{PHY_REG(30), 0x00},
	{PHY_REG(31), 0x00},
	{PHY_REG(32), 0x00},
	{PHY_REG(33), 0x80},
	{PHY_REG(34), 0x00},
	{PHY_REG(35), 0x00},
	{PHY_REG(36), 0x00},
	{PHY_REG(37), 0x00},
	{PHY_REG(38), 0x00},
	{PHY_REG(39), 0x00},
	{PHY_REG(40), 0x00},
	{PHY_REG(41), 0xe0},
	{PHY_REG(42), 0x83},
	{PHY_REG(43), 0x0f},
	{PHY_REG(44), 0x3E},
	{PHY_REG(45), 0xf8},
	{PHY_REG(46), 0x00},
	{PHY_REG(47), 0x00}
};

static volatile uint8_t* phy_regs;
static volatile uint8_t* hdmi_blk;
static volatile uint8_t* ccm;
static volatile uint8_t* gpc;
static const struct phy_config* cur_cfg;

/* integer-PMS result for a rate no table entry matches; REG04..07 hold
 * the fractional part, off (0x00 .. 0x80 .. 0x00) for an integer divider */
static struct phy_config int_div_cfg = {0, {0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00}};

static inline void phy_wr(uint32_t reg, uint8_t val) {
	_bordoisila_writeb(val, (uint64_t)phy_regs + PHY_REG(reg));
}

static inline uint8_t phy_rd(uint32_t reg) {
	return _bordoisila_readb((uint64_t)phy_regs + PHY_REG(reg));
}

static inline uint32_t rd32(volatile uint8_t* base, uint32_t off) {
	return *(volatile uint32_t*)(base + off);
}

/**
 * @brief samsung_phy_check_prereq -- dump and judge everything the PHY
 * needs before it can lock; the usual reason for "PLL failed to lock" is
 * one of these, not the PHY programming
 * @return number of problems found
 */
static int samsung_phy_check_prereq() {
	int bad = 0;
	uint32_t clk0 = rd32(hdmi_blk, 0x40), clk1 = rd32(hdmi_blk, 0x50);
	uint32_t rst = rd32(hdmi_blk, 0x20), txc = rd32(hdmi_blk, 0x200);
	HDMI_DBG("[samsung-phy]: blk-ctrl CLK_CTL0 %x CLK_CTL1 %x RESET_CTL0 %x TX_CONTROL0 %x \r\n",
				 clk0, clk1, rst, txc);
	if ((clk0 & 0x403) != 0x403) {
		UARTDebugOut("[samsung-phy]: HDMI bus clocks off (CLK_CTL0 bits 0,1,10) \r\n");
		bad++;
	}
	if (!(rst & 1)) {
		UARTDebugOut("[samsung-phy]: HDMI ADB still in reset (RESET_CTL0 bit 0) \r\n");
		bad++;
	}
	if ((clk1 & ((1u << 22) | (1u << 24))) != ((1u << 22) | (1u << 24))) {
		UARTDebugOut("[samsung-phy]: PHY apb/ref clocks gated (CLK_CTL1 bits 22,24) \r\n");
		bad++;
	}
	if (!(rst & (1u << 12))) {
		UARTDebugOut("[samsung-phy]: PHY held in reset (RESET_CTL0 bit 12) \r\n");
		bad++;
	}
	if (txc & (1u << 3)) {
		UARTDebugOut("[samsung-phy]: PHY powered down (TX_CONTROL0 bit 3) \r\n");
		bad++;
	}

	/* CCM target roots: bit 28 enable, [26:24] mux, [18:16] pre, [5:0] post */
	uint32_t r24 = rd32(ccm, 0xBB80), apb = rd32(ccm, 0x8B00);
	HDMI_DBG("[samsung-phy]: CCM HDMI_24M %x HDMI_APB %x \r\n", r24, apb);
	if (!(r24 & (1u << 28)) || ((r24 >> 24) & 7) != 0 || (r24 & 0x7003F) != 0) {
		UARTDebugOut("[samsung-phy]: HDMI_24M is not osc_24m undivided and on \r\n");
		bad++;
	}
	if (!(apb & (1u << 28))) {
		UARTDebugOut("[samsung-phy]: HDMI_APB root disabled \r\n");
		bad++;
	}

	/* GPC: HDMIMIX (PGC 26) and HDMI PHY (PGC 27) status, PUP requests */
	HDMI_DBG("[samsung-phy]: GPC PUP_REQ %x PWRHSK %x PGC26_SR %x PGC27_SR %x \r\n",
				 rd32(gpc, 0xD8), rd32(gpc, 0x190), rd32(gpc, 0x800 + 26 * 0x40 + 0xC),
				 rd32(gpc, 0x800 + 27 * 0x40 + 0xC));
	return bad;
}

/**
 * @brief samsung_phy_lock_detector -- program the frequency lock detector
 *
 * The detector divides the PLL output by 2^FLD_CK_DIV and counts 24 MHz
 * reference cycles over 256 cycles of that divided clock; lock is declared
 * when the count is within the tolerance of the target code. The divided
 * clock must stay below 50 MHz, the target code is the expected count,
 * 256 * 24 MHz / f_div, rounded up (it is a 9 bit field).
 */
static int samsung_phy_lock_detector(uint32_t pixclk) {
	uint32_t div = 0;
	while (div < 4 && (pixclk >> div) >= 50 * MHZ)
		div++;
	if (div == 4)
		return -1;
	uint32_t fld_clk = pixclk >> div;
	uint64_t target = ((uint64_t)PHY_REF_HZ * 256 + fld_clk - 1) / fld_clk;
	if (target > 0x1FF)
		return -1;

	phy_wr(12, BORDOISILA_PREP_FIELD(REG12_FLD_DIV_MASK, div));
	phy_wr(13, BORDOISILA_PREP_FIELD(REG13_TG_LOW_MASK, (uint32_t)target & 0xFF));
	phy_wr(14, BORDOISILA_PREP_FIELD(REG14_TOL_MASK, 2) | BORDOISILA_PREP_FIELD(REG14_RP_MASK, 2) |
				   BORDOISILA_PREP_FIELD(REG14_TG_HIGH_MASK, (uint32_t)target >> 8));
	HDMI_DBG("[samsung-phy]: lock detector div %d target %d \r\n", div, (uint32_t)target);
	return 0;
}

/**
 * @brief samsung_phy_pms_search -- integer PLL settings for a pixel clock
 *
 * At 8 bit colour the TMDS character clock equals the pixel clock and the
 * PLL runs at five times it: f_pll = 24 MHz * M / P / S, with the VCO
 * (24 MHz * M / P) inside 750 MHz .. 3 GHz, P 1..11, M up to 255, S 1 or
 * even up to 16, never 14.
 * @return the pixel clock reached (0 if nothing fits)
 */
static uint32_t samsung_phy_pms_search(uint32_t pixclk, uint8_t* p_out, uint8_t* m_out, uint8_t* s_out) {
	uint64_t want = (uint64_t)pixclk * 5;
	uint64_t best_freq = 0;
	int64_t best_err = INT64_MAX;
	for (uint32_t p = 1; p <= 11; p++) {
		for (uint32_t s = 1; s <= 16; s = (s == 1) ? 2 : s + 2) {
			if (s == 14)
				continue;
			uint64_t m = (want * p * s) / PHY_REF_HZ;
			if (m == 0 || m > 255)
				continue;
			uint64_t vco = (uint64_t)PHY_REF_HZ * m / p;
			if (vco < 750 * MHZ || vco > 3000 * MHZ)
				continue;
			uint64_t f = vco / s;
			int64_t err = (int64_t)f - (int64_t)want;
			if (err < 0)
				err = -err;
			if (err < best_err) {
				best_err = err;
				best_freq = f;
				*p_out = (uint8_t)p;
				*m_out = (uint8_t)m;
				*s_out = (uint8_t)s;
				if (!err)
					return (uint32_t)(best_freq / 5);
			}
		}
	}
	return (uint32_t)(best_freq / 5);
}

/**
 * @brief samsung_phy_find_settings -- the closest of the table entry and
 * the integer divider to the requested pixel clock
 */
static const struct phy_config* samsung_phy_find_settings(uint32_t pixclk) {
	const int n = (int)(sizeof(phy_pll_cfg) / sizeof(phy_pll_cfg[0]));
	if (pixclk < phy_pll_cfg[0].pixclk || pixclk > phy_pll_cfg[n - 1].pixclk)
		return NULL;

	const struct phy_config* table = &phy_pll_cfg[0];
	for (int i = 0; i < n; i++) {
		int64_t d_new = (int64_t)phy_pll_cfg[i].pixclk - pixclk;
		int64_t d_old = (int64_t)table->pixclk - pixclk;
		if ((d_new < 0 ? -d_new : d_new) < (d_old < 0 ? -d_old : d_old))
			table = &phy_pll_cfg[i];
	}
	if (table->pixclk == pixclk)
		return table;

	uint8_t p = 0, m = 0, s = 0;
	uint32_t int_clk = samsung_phy_pms_search(pixclk, &p, &m, &s);
	if (int_clk) {
		int64_t d_int = (int64_t)int_clk - pixclk;
		int64_t d_tab = (int64_t)table->pixclk - pixclk;
		if ((d_int < 0 ? -d_int : d_int) < (d_tab < 0 ? -d_tab : d_tab)) {
			int_div_cfg.pixclk = int_clk;
			int_div_cfg.pll_div_regs[0] = BORDOISILA_PREP_FIELD(REG01_P_MASK, p);
			int_div_cfg.pll_div_regs[1] = m;
			int_div_cfg.pll_div_regs[2] = BORDOISILA_PREP_FIELD(REG03_S_MASK, s - 1);
			return &int_div_cfg;
		}
	}
	return table;
}

/**
 * @brief samsung_phy_configure -- program the PHY for one pixel clock and
 * wait for the PLL
 */
static int samsung_phy_configure(const struct phy_config* cfg) {
	cur_cfg = cfg;
	HDMI_DBG("[samsung-phy]: configuring for %d Hz \r\n", cfg->pixclk);

	/* hold the PHY in setup mode while it is reprogrammed */
	phy_wr(33, REG33_FIX_DA);

	for (uint32_t i = 0; i < sizeof(common_phy_cfg) / sizeof(common_phy_cfg[0]); i++)
		_bordoisila_writeb(common_phy_cfg[i].val, (uint64_t)phy_regs + common_phy_cfg[i].reg);

	for (uint32_t i = 0; i < PHY_PLL_DIV_REGS_NUM; i++)
		phy_wr(1 + i, cfg->pll_div_regs[i]);

	/* S lives in REG03[7:4] and again in REG21[3:0] */
	phy_wr(21, REG21_TX_CK_INV | BORDOISILA_PREP_FIELD(REG21_S_MASK, cfg->pll_div_regs[2] >> 4));

	if (samsung_phy_lock_detector(cfg->pixclk)) {
		UARTDebugOut("[samsung-phy]: pixel clock %d out of the lock detector's range \r\n",
					 cfg->pixclk);
		return -1;
	}

	/* read back what the PHY took: a write that never reached it (APB
	 * clock gated, PHY in reset) reads back 0 here */
	HDMI_DBG("[samsung-phy]: REG01..03 %x %x %x REG21 %x \r\n", phy_rd(1), phy_rd(2),
				 phy_rd(3), phy_rd(21));

	/* start: the PLL begins locking */
	phy_wr(33, REG33_FIX_DA | REG33_MODE_SET_DONE);

	uint64_t start = bordoisila_now_us();
	uint8_t st = 0;
	do {
		st = phy_rd(34);
		if (st & REG34_PLL_LOCK)
			break;
		bordoisila_delay_us(50);
	} while (bordoisila_now_us() - start < PHY_LOCK_TIMEOUT_US);

	HDMI_DBG("[samsung-phy]: REG34 %x: phy_ready %d pll_lock %d clk_ready %d after %d us \r\n",
				 st, (st & REG34_PHY_READY) ? 1 : 0, (st & REG34_PLL_LOCK) ? 1 : 0,
				 (st & REG34_PHY_CLK_READY) ? 1 : 0, (uint32_t)(bordoisila_now_us() - start));
	if (!(st & REG34_PLL_LOCK)) {
		UARTDebugOut("[samsung-phy]: PLL failed to lock \r\n");
		return -1;
	}
	return 0;
}

/**
 * @brief samsung_phy_rate -- pixel clock the PHY currently produces
 */
uint32_t samsung_phy_rate() {
	return cur_cfg ? cur_cfg->pixclk : 0;
}

/**
 * @brief samsung_phy_round_rate -- the pixel clock the PHY would make for
 * a request (nearest table entry or integer divider), without touching the
 * hardware; 0 when out of range
 */
uint32_t samsung_phy_round_rate(uint32_t pixclk) {
	const struct phy_config* cfg = samsung_phy_find_settings(pixclk);
	return cfg ? cfg->pixclk : 0;
}

/**
 * @brief samsung_phy_set_rate -- lock the PHY PLL at (close to) a pixel
 * clock; LCDIF3 takes this as its pixel clock
 * @return 0 when locked
 */
int samsung_phy_set_rate(uint32_t pixclk) {
	const struct phy_config* cfg = samsung_phy_find_settings(pixclk);
	if (!cfg) {
		UARTDebugOut("[samsung-phy]: no PLL setting for %d Hz \r\n", pixclk);
		return -1;
	}
	return samsung_phy_configure(cfg);
}

static int samsung_hdmi_phy_probe(BordoisilaDriver* driver) {
	(void)driver;
	phy_regs = (volatile uint8_t*)AuMapMMIO(SAMSUNG_PHY_PHYS & ~0xFFFULL, 1) +
			   (SAMSUNG_PHY_PHYS & 0xFFF);
	hdmi_blk = (volatile uint8_t*)AuMapMMIO(HDMI_BLK_CTRL_PHYS, 1);
	ccm = (volatile uint8_t*)AuMapMMIO(CCM_PHYS, 16);
	gpc = (volatile uint8_t*)AuMapMMIO(GPC_PHYS, 1);
	if (!phy_regs || !hdmi_blk || !ccm || !gpc) {
		UARTDebugOut("[samsung-phy]: MMIO mapping failed \r\n");
		return 1;
	}

	int bad = samsung_phy_check_prereq();
	if (bad)
		UARTDebugOut("[samsung-phy]: %d prerequisite(s) missing, trying anyway \r\n", bad);
	HDMI_DBG("[samsung-phy]: REG34 before setup %x \r\n", phy_rd(34));

	/* the PLL is locked later, at the pixel clock of the mode the display
	 * driver picks (samsung_phy_set_rate) */
	return 0;
}

static BordoisilaDriver _samsung_hdmi;
static char _samsung_hdmi_name[] = "imx8mp-samsung-phy";

int fsl_samsung_hdmi_phy_init() {
	_samsung_hdmi.name = _samsung_hdmi_name;
	_samsung_hdmi.type = BORDOISILA_DRIVER_NORMAL;
	_samsung_hdmi.probe = &samsung_hdmi_phy_probe;
	_samsung_hdmi.remove = 0;
	_samsung_hdmi.resume = 0;
	_samsung_hdmi.suspend = 0;

	if (BordoisilaDriverRegister(&_samsung_hdmi)) {
		UARTDebugOut("[samsung-phy]: driver registration failed \r\n");
		return 1;
	}
	return _samsung_hdmi.probe(&_samsung_hdmi);
}
