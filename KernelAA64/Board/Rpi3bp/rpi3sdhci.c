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

#include <Board/RPI3bp/rpi3bp.h>
#include <Board/RPI3bp/rpi3bp_gpio.h>
#include <Drivers/sdhci.h>
#include <Drivers/sdio.h>
#include <Mm/vmmngr.h>
#include <aucon.h>
#include <string.h>

#ifdef __TARGET_BOARD_RPI3__

/*
 * BCM2837 (Raspberry Pi 3) EMMC controller, an Arasan SDHCI, as the SD
 * card slot of the SDIO bus. Power and clock belong to the VideoCore
 * firmware; GPIO48-53 (ALT3) route the card to it. The CYW43455's own
 * SDIO lines (GPIO34-39) are detached, so this host only sees the card.
 */

#define RPI3_EMMC_PHYS		0x3F300000ULL
#define RPI_FW_CLOCK_EMMC	1

/* WL_ON of the Pi 3B+, line 1 of the firmware GPIO expander, and the time
 * the chip needs after it (bcm2710-rpi-3-b-plus.dts, wifi_pwrseq) */
#define RPI3_EXPGPIO_WL_ON	(128 + 1)
#define RPI3_WL_ON_DELAY_MS 150
/* the WLAN bus clock: 25 MHz to start with on this board */
#define RPI3_WL_MAX_HZ		SDIO_DEFAULT_HZ

static AuSdhciHost emmc_host;

#ifndef __XENEVA_RPI3_WIFI__
static int rpi3_sd_power(AuSdhciHost* h, int on) {
	(void)h;
	if (!on)
		return SDIO_OK;
	AuRPISetPowerState(RPI_POWERUP_SDCARD);
	AuRPI3BPGpioMap();
	for (uint8_t pin = 34; pin <= 39; pin++)
		AuRPIGPIOSetFunction(pin, RPI_GPIO_FUNC_INPUT);
	for (uint8_t pin = 48; pin <= 53; pin++) {
		AuRPIGPIOSetFunction(pin, RPI_GPIO_FUNC_ALT3);
		AuRPIGPIOSetPull(pin, pin == 48 ? RPI_GPIO_PULL_NONE : RPI_GPIO_PULL_UP);
	}
	return SDIO_OK;
}
#endif

#ifdef __XENEVA_RPI3_WIFI__
/*
 * RPI3_WIFI=1: the EMMC controller drives the CYW43455 on GPIO34-39
 * (ALT3, Linux sdio_pins: clk without pull, cmd and data pulled up) and
 * the SD card moves to SDHOST (rpi3sdhost.c). WL_ON low holds the WLAN
 * half of the chip in reset; Bluetooth has its own BT_ON (expander 0)
 */
static int rpi3_wl_power(AuSdhciHost* h, int on) {
	(void)h;
	if (!on) {
		AuRPISetExpGPIO(RPI3_EXPGPIO_WL_ON, 0);
		AuRPIDelayMS(20);
		return SDIO_OK;
	}
	AuRPISetPowerState(RPI_POWERUP_SDCARD);
	AuRPI3BPGpioMap();
	for (uint8_t pin = 34; pin <= 39; pin++) {
		AuRPIGPIOSetFunction(pin, RPI_GPIO_FUNC_ALT3);
		AuRPIGPIOSetPull(pin, pin == 34 ? RPI_GPIO_PULL_NONE : RPI_GPIO_PULL_UP);
	}
	if (!AuRPISetExpGPIO(RPI3_EXPGPIO_WL_ON, 1)) {
		AuSdioLog("[rpi3]: WL_ON (expander gpio %d) not set by the firmware \r\n", (uint64_t)RPI3_EXPGPIO_WL_ON);
		return SDIO_ERR_IO;
	}
	AuRPIDelayMS(RPI3_WL_ON_DELAY_MS);
	AuSdioLog("[rpi3]: WL_ON high, EMMC on GPIO34-39 for the WLAN \r\n");
	return SDIO_OK;
}

extern void AuRPI3SdhostInitialize();
#endif

/**
 * @brief AuRPI3SdhciInitialize -- register the EMMC controller on the SDIO
 * bus: the SD card slot, or with RPI3_WIFI=1 the WLAN (and SDHOST becomes
 * the SD card slot)
 */
void AuRPI3SdhciInitialize() {
	memset(&emmc_host, 0, sizeof(emmc_host));
	emmc_host.regs = (volatile uint8_t*)AuMapMMIO(RPI3_EMMC_PHYS, 1);
	if (!emmc_host.regs)
		return;
	strncpy(emmc_host.bus.name, "emmc", sizeof(emmc_host.bus.name) - 1);
#ifdef __XENEVA_RPI3_WIFI__
	AuRPI3SdhostInitialize();
	emmc_host.bus.role = SDIO_ROLE_WLAN;
#else
	emmc_host.bus.role = SDIO_ROLE_SD_SLOT;
#endif
	emmc_host.bus.caps = SDIO_HOST_CAP_4BIT | SDIO_HOST_CAP_HS;
	emmc_host.bus.base_hz = AuRPIGetClockRate(RPI_FW_CLOCK_EMMC);
	emmc_host.bus.f_max = SDIO_HS_HZ;
	/* Linux sdhci-iproc (bcm2835): no HISPD bit; and the write delay at
	 * the identification clock rpi_sd.cpp always had */
	emmc_host.quirks = SDHCI_QUIRK_SLOW_WRITE | SDHCI_QUIRK_NO_HISPD;
#ifdef __XENEVA_RPI3_WIFI__
	emmc_host.bus.f_max = RPI3_WL_MAX_HZ;
	emmc_host.board_power = rpi3_wl_power;
	if (AuSdhciAttach(&emmc_host))
		AuSdioLog("[rpi3]: EMMC (WLAN) host not registered \r\n");
#else
	emmc_host.board_power = rpi3_sd_power;
	if (AuSdhciAttach(&emmc_host))
		AuSdioLog("[rpi3]: EMMC (SD card) host not registered \r\n");
#endif
}

#endif
