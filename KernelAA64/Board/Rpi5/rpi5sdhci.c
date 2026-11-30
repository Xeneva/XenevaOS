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

#include <Board/Rpi5/rpi5.h>
#include <Drivers/sdhci.h>
#include <Drivers/sdio.h>
#include <Mm/vmmngr.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <aucon.h>
#include <dtb.h>
#include <string.h>
#include <bordoisila_io.h>

#ifdef __TARGET_BUILD_RPI5__

/*
 * BCM2712 (Raspberry Pi 5) SD/SDIO controllers, the board half of the
 * SDIO bus. Both are Broadcom STB SDHCI hosts with a config block next to
 * the standard registers (Linux drivers/mmc/host/sdhci-brcmstb.c):
 *
 *   sdio1  SD card slot. Card power and I/O voltage on gio_aon pins,
 *          dedicated pins, card detect is a GPIO the host never sees.
 *   sdio2  CYW43455 WLAN, soldered down. WL_ON (gio 28) powers it, the
 *          bus runs on GPIO30-35 muxed to function sd2.
 *
 * Pin numbers, functions, pulls and the 150 ms WL_ON delay come from
 * bcm2712-rpi-5-b.dts / bcm2712-ds.dtsi; the mux and pad bit positions
 * from drivers/pinctrl/bcm/pinctrl-bcm2712.c (raspberrypi/linux).
 */

/* Broadcom config block (sdhci-brcmstb.c) */
#define SDIO_CFG_CTRL					0x00
#define SDIO_CFG_CTRL_SDCD_N_TEST_EN	(1u << 31)
#define SDIO_CFG_CTRL_SDCD_N_TEST_LEV	(1u << 30)
#define SDIO_CFG_SD_PIN_SEL				0x44
#define SDIO_CFG_SD_PIN_SEL_MASK		0x3u
#define SDIO_CFG_SD_PIN_SEL_SD			(1u << 1)

#define PULL_NONE	0
#define PULL_DOWN	1
#define PULL_UP		2
#define PULL_KEEP	0xFF

/* one pin of the main pin controller, both steppings. Mux: 4-bit field
 * at register mr, slot mb; pad (pulls): 2-bit field at register pr,
 * slot pb (MUX_BIT / GPIO_REGS in pinctrl-bcm2712.c) */
typedef struct _rpi5_pin_ {
	uint8_t pin;
	uint8_t pull;
	uint8_t c0_fsel, c0_mr, c0_mb, c0_pr, c0_pb;
	uint8_t d0_fsel, d0_mr, d0_mb, d0_pr, d0_pb;
} Rpi5Pin;

/* sdio2_30_pins: clk without pull, cmd and data pulled up */
static const Rpi5Pin wl_sdio_pins[] = {
	{ 30, PULL_NONE, 4, 3, 6, 9, 7,  1, 2, 6, 5, 12 },
	{ 31, PULL_UP,   4, 3, 7, 9, 8,  1, 2, 7, 5, 13 },
	{ 32, PULL_UP,   4, 4, 0, 9, 9,  1, 3, 0, 5, 14 },
	{ 33, PULL_UP,   3, 4, 1, 9, 10, 1, 3, 1, 6, 0 },
	{ 34, PULL_UP,   4, 4, 2, 9, 11, 1, 3, 2, 6, 1 },
	{ 35, PULL_UP,   3, 4, 3, 9, 12, 1, 3, 3, 6, 2 },
};

/* wl_on_pins: plain GPIO (function 0), pulls left as they are */
static const Rpi5Pin wl_on_pin = { BCM2712_GIO_WL_ON, PULL_KEEP, 0, 3, 4, 9, 5, 0, 2, 4, 5, 10 };

static AuSdhciHost sd_host;
static AuSdhciHost wl_host;
static volatile uint8_t* sd_cfg;
static volatile uint8_t* wl_cfg;
static volatile uint8_t* gio_aon;
static volatile uint8_t* gio;
static volatile uint8_t* pinctrl;
/* 1 = D0 layout, 0 = C0/C1 layout, -1 = unknown (no device tree) */
static int pinctrl_d0 = -1;
static int wl_pins_done;

static void rpi5_delay_ms(uint32_t ms) {
	uint64_t end = get_cntpct_el0() + (get_cntfrq_el0() * ms) / 1000ULL;
	while (get_cntpct_el0() < end)
		;
}

static volatile uint8_t* rpi5_map(uint64_t phys) {
	uint8_t* va = (uint8_t*)AuMapMMIO(phys & ~0xFFFULL, 1);
	if (!va)
		return NULL;
	return (volatile uint8_t*)(va + (phys & 0xFFFULL));
}

static inline uint32_t reg_rd(volatile uint8_t* base, uint32_t off) {
	return bordoisila_rd32(base, off);
}

static inline void reg_wr(volatile uint8_t* base, uint32_t off, uint32_t v) {
	bordoisila_wr32_sync(base, off, v);
}

/* drive a bank 0 pin of a brcmstb GPIO block as an output */
static void gio_set(volatile uint8_t* g, uint32_t pin, int high) {
	uint32_t data = reg_rd(g, BCM2712_GIO_DATA);
	data = high ? (data | (1u << pin)) : (data & ~(1u << pin));
	reg_wr(g, BCM2712_GIO_DATA, data);
	reg_wr(g, BCM2712_GIO_IODIR, reg_rd(g, BCM2712_GIO_IODIR) & ~(1u << pin));
}

/* which pin controller layout this SoC has, from the firmware's DT */
static void rpi5_detect_stepping() {
	uint32_t* node = AuDeviceTreeGetNode(BCM2712_PINCTRL_NODE);
	const char* compat = node ? AuDeviceTreeGetStringProperty(node, "compatible") : NULL;
	if (!compat) {
		AuSdioLog("[rpi5-sdio]: no pinctrl node in the device tree, pin mux left alone \r\n");
		return;
	}
	pinctrl_d0 = strstr(compat, "bcm2712d0") ? 1 : 0;
	AuSdioLog("[rpi5-sdio]: pin controller %s (%s layout) \r\n", compat, pinctrl_d0 ? "D0" : "C0");
}

static void pin_setup(const Rpi5Pin* p) {
	if (!pinctrl || pinctrl_d0 < 0)
		return;
	uint32_t fsel = pinctrl_d0 ? p->d0_fsel : p->c0_fsel;
	uint32_t mreg = (pinctrl_d0 ? p->d0_mr : p->c0_mr) * 4;
	uint32_t mshift = (pinctrl_d0 ? p->d0_mb : p->c0_mb) * 4;
	uint32_t v = reg_rd(pinctrl, mreg);
	v = (v & ~(0xFu << mshift)) | (fsel << mshift);
	reg_wr(pinctrl, mreg, v);
	if (p->pull == PULL_KEEP)
		return;
	uint32_t preg = (pinctrl_d0 ? p->d0_pr : p->c0_pr) * 4;
	uint32_t pshift = (pinctrl_d0 ? p->d0_pb : p->c0_pb) * 2;
	v = reg_rd(pinctrl, preg);
	v = (v & ~(0x3u << pshift)) | ((uint32_t)p->pull << pshift);
	reg_wr(pinctrl, preg, v);
}

/* the Broadcom config block: SD pad timing, card forced present */
static void brcmstb_cfg_init(volatile uint8_t* cfg) {
	if (!cfg)
		return;
	uint32_t v = reg_rd(cfg, SDIO_CFG_SD_PIN_SEL);
	reg_wr(cfg, SDIO_CFG_SD_PIN_SEL, (v & ~SDIO_CFG_SD_PIN_SEL_MASK) | SDIO_CFG_SD_PIN_SEL_SD);
	v = reg_rd(cfg, SDIO_CFG_CTRL);
	reg_wr(cfg, SDIO_CFG_CTRL, (v & ~SDIO_CFG_CTRL_SDCD_N_TEST_LEV) | SDIO_CFG_CTRL_SDCD_N_TEST_EN);
}

/* mux function and pull of one pin as the pin controller reports them */
static void pin_dump(const Rpi5Pin* p) {
	if (!pinctrl || pinctrl_d0 < 0)
		return;
	uint32_t mreg = (pinctrl_d0 ? p->d0_mr : p->c0_mr) * 4;
	uint32_t mshift = (pinctrl_d0 ? p->d0_mb : p->c0_mb) * 4;
	uint32_t preg = (pinctrl_d0 ? p->d0_pr : p->c0_pr) * 4;
	uint32_t pshift = (pinctrl_d0 ? p->d0_pb : p->c0_pb) * 2;
	uint32_t want = pinctrl_d0 ? p->d0_fsel : p->c0_fsel;
	AuSdioLog("[rpi5-sdio]:   gpio%d fsel %d (want %d) pull %d, mux reg +%x = %x \r\n", (uint64_t)p->pin,
		(uint64_t)((reg_rd(pinctrl, mreg) >> mshift) & 0xF), (uint64_t)want,
		(uint64_t)((reg_rd(pinctrl, preg) >> pshift) & 0x3), (uint64_t)mreg, (uint64_t)reg_rd(pinctrl, mreg));
}

static void cfg_dump(const char* name, volatile uint8_t* cfg) {
	if (!cfg)
		return;
	AuSdioLog("[rpi5-sdio]: %s cfg: ctrl %x pin_sel %x \r\n", name, (uint64_t)reg_rd(cfg, SDIO_CFG_CTRL),
		(uint64_t)reg_rd(cfg, SDIO_CFG_SD_PIN_SEL));
}

static void wl_board_dump(AuSdhciHost* h) {
	(void)h;
	cfg_dump("sdio2", wl_cfg);
	if (gio)
		AuSdioLog("[rpi5-sdio]: gio bank0: data %x iodir %x oden %x (WL_ON = gpio%d, %s) \r\n",
			(uint64_t)reg_rd(gio, BCM2712_GIO_DATA), (uint64_t)reg_rd(gio, BCM2712_GIO_IODIR),
			(uint64_t)reg_rd(gio, BCM2712_GIO_ODEN), (uint64_t)BCM2712_GIO_WL_ON,
			(reg_rd(gio, BCM2712_GIO_DATA) >> BCM2712_GIO_WL_ON) & 1 ? "high" : "low");
	AuSdioLog("[rpi5-sdio]: pin controller layout %s \r\n",
		pinctrl_d0 < 0 ? "unknown (mux not set)" : (pinctrl_d0 ? "D0" : "C0"));
	pin_dump(&wl_on_pin);
	for (uint32_t i = 0; i < sizeof(wl_sdio_pins) / sizeof(wl_sdio_pins[0]); i++)
		pin_dump(&wl_sdio_pins[i]);
}

static void sd_board_dump(AuSdhciHost* h) {
	(void)h;
	cfg_dump("sdio1", sd_cfg);
}

static void sd_board_reset(AuSdhciHost* h) {
	(void)h;
	brcmstb_cfg_init(sd_cfg);
}

static void wl_board_reset(AuSdhciHost* h) {
	(void)h;
	brcmstb_cfg_init(wl_cfg);
}

/*
 * SD card power: off is 50 ms of sd_vcc low, on selects 3.3 V I/O (the
 * boot loader may have left a UHS card at 1.8 V, which only a power
 * cycle undoes) and gives the card 20 ms
 */
static int sd_board_power(AuSdhciHost* h, int on) {
	(void)h;
	if (!gio_aon)
		return SDIO_OK;
	if (!on) {
		gio_set(gio_aon, BCM2712_GIO_SD_VCC, 0);
		rpi5_delay_ms(50);
		return SDIO_OK;
	}
	gio_set(gio_aon, BCM2712_GIO_SD_IO_1V8, 0);
	gio_set(gio_aon, BCM2712_GIO_SD_VCC, 1);
	rpi5_delay_ms(20);
	return SDIO_OK;
}

/*
 * WLAN power: WL_ON low holds the WLAN half of the CYW43455 in reset
 * (Bluetooth has its own BT_ON). The first power up also muxes the SDIO
 * pins, nothing else uses GPIO30-35
 */
static int wl_board_power(AuSdhciHost* h, int on) {
	(void)h;
	if (!gio)
		return SDIO_ERR_IO;
	if (!wl_pins_done) {
		pin_setup(&wl_on_pin);
		for (uint32_t i = 0; i < sizeof(wl_sdio_pins) / sizeof(wl_sdio_pins[0]); i++)
			pin_setup(&wl_sdio_pins[i]);
		wl_pins_done = 1;
	}
	if (!on) {
		gio_set(gio, BCM2712_GIO_WL_ON, 0);
		rpi5_delay_ms(20);
		return SDIO_OK;
	}
	gio_set(gio, BCM2712_GIO_WL_ON, 1);
	rpi5_delay_ms(BCM2712_WL_ON_DELAY_MS);
	AuSdioLog("[rpi5-sdio]: WL_ON high (gio data %x), sdio2 pins %s \r\n", (uint64_t)reg_rd(gio, BCM2712_GIO_DATA),
		pinctrl_d0 < 0 ? "NOT muxed" : "muxed to sd2");
	return SDIO_OK;
}

static int rpi5_attach(AuSdhciHost* h, const char* name, uint32_t role, uint64_t phys,
	int (*power)(AuSdhciHost*, int), void (*reset)(AuSdhciHost*), void (*dump)(AuSdhciHost*)) {
	memset(h, 0, sizeof(*h));
	h->regs = (volatile uint8_t*)AuMapMMIO(phys, 1);
	if (!h->regs)
		return SDIO_ERR_IO;
	strncpy(h->bus.name, name, sizeof(h->bus.name) - 1);
	h->bus.role = role;
	h->bus.caps = SDIO_HOST_CAP_4BIT | SDIO_HOST_CAP_HS;
	h->bus.base_hz = BCM2712_SDIO1_CLOCK_HZ;
	h->bus.f_max = SDIO_HS_HZ;
	h->board_power = power;
	h->board_reset = reset;
	h->board_dump = dump;
	return AuSdhciAttach(h);
}

/**
 * @brief AuRPI5SdhciInitialize -- map the controllers and the GPIO blocks
 * and register both slots. Nothing is powered or reset here: the card
 * drivers do that when they start
 */
void AuRPI5SdhciInitialize() {
	gio_aon = rpi5_map(BCM2712_GIO_AON_BASE);
	gio = rpi5_map(BCM2712_GIO_BASE);
	pinctrl = rpi5_map(BCM2712_PINCTRL_BASE);
	sd_cfg = rpi5_map(BCM2712_SDIO1_CFG_BASE);
	wl_cfg = rpi5_map(BCM2712_SDIO2_CFG_BASE);
	rpi5_detect_stepping();

	if (rpi5_attach(&sd_host, "sdio1", SDIO_ROLE_SD_SLOT, BCM2712_SDIO1_BASE, sd_board_power, sd_board_reset, sd_board_dump))
		AuSdioLog("[rpi5-sdio]: sdio1 (SD card) not registered \r\n");
	if (rpi5_attach(&wl_host, "sdio2", SDIO_ROLE_WLAN, BCM2712_SDIO2_BASE, wl_board_power, wl_board_reset, wl_board_dump))
		AuSdioLog("[rpi5-sdio]: sdio2 (WLAN) not registered \r\n");
}

/*
 * Bluetooth half of the CYW43455 (Drivers/Bt/RPI, BOARD=rpi5): its UART is
 * uarta (brcm,bcm7271-uart) on gpio24-27, function uart0 (uarta_24_pins in
 * bcm2712-rpi-5-b.dts), and its regulator enable BT_ON is gio 29
 * (bt_shutdown_pins). Fields: pin, pull, then C0 and D0 fsel, mux register,
 * mux slot, pad register, pad slot (pinctrl-bcm2712.c).
 */
static const Rpi5Pin bt_uart_pins[] = {
	{ 24, PULL_NONE, 3, 3, 0, 9, 1,  4, 2, 0, 5, 6 },  /* RTS */
	{ 25, PULL_UP,   4, 3, 1, 9, 2,  4, 2, 1, 5, 7 },  /* CTS */
	{ 26, PULL_NONE, 4, 3, 2, 9, 3,  4, 2, 2, 5, 8 },  /* TXD */
	{ 27, PULL_UP,   4, 3, 3, 9, 4,  4, 2, 3, 5, 9 },  /* RXD */
};
static const Rpi5Pin bt_on_pin = { BCM2712_GIO_BT_ON, PULL_KEEP, 0, 3, 5, 9, 6, 0, 2, 5, 5, 11 };

/**
 * @brief AuRPI5BtPower -- mux the Bluetooth UART pins (first call) and
 * drive BT_ON. Returns 1, or 0 when the pin controller or the GPIO block
 * is not mapped
 */
AU_EXTERN AU_EXPORT int AuRPI5BtPower(int on) {
	static int pins_done;
	if (!gio || !pinctrl || pinctrl_d0 < 0)
		return 0;
	if (!pins_done) {
		for (uint32_t i = 0; i < sizeof(bt_uart_pins) / sizeof(bt_uart_pins[0]); i++)
			pin_setup(&bt_uart_pins[i]);
		pin_setup(&bt_on_pin);
		pins_done = 1;
		for (uint32_t i = 0; i < sizeof(bt_uart_pins) / sizeof(bt_uart_pins[0]); i++)
			pin_dump(&bt_uart_pins[i]);
	}
	gio_set(gio, BCM2712_GIO_BT_ON, on);
	return 1;
}

#endif
