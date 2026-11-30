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

#ifndef __RASPBERRY_PI5_H__
#define __RASPBERRY_PI5_H__

#ifdef __TARGET_BUILD_RPI5__

#include <stdint.h>
#include <stdbool.h>
#include <aurora.h>
#include <Board/Rpi5/bcm2712.h>

/* property mailbox channels and status bits (BCM2835 layout) */
#define RPI5_MBOX_CH_PROP	8
#define RPI5_MBOX_REQUEST	0
#define RPI5_MBOX_RESPONSE	0x80000000
#define RPI5_MBOX_FULL		0x80000000
#define RPI5_MBOX_EMPTY		0x40000000

/* firmware property tags (include/soc/bcm2835/raspberrypi-firmware.h) */
#define RPI_FW_TAG_GET_FIRMWARE_REV		0x00000001
#define RPI_FW_TAG_GET_BOARD_REV		0x00010002
#define RPI_FW_TAG_GET_BOARD_SERIAL		0x00010004
#define RPI_FW_TAG_GET_ARM_MEMORY		0x00010005
#define RPI_FW_TAG_GET_CLOCK			0x00030002
#define RPI_FW_TAG_GET_MAX_CLOCK		0x00030004
#define RPI_FW_TAG_GET_TEMPERATURE		0x00030006 /* id 0, millidegrees C */
#define RPI_FW_TAG_GET_THROTTLED		0x00030046
#define RPI_FW_TAG_GET_RTC_REG			0x00030087 /* Pi 5 PMIC RTC */
#define RPI_FW_TAG_LAST					0x00000000

/* firmware clock ids */
#define RPI_FW_CLOCK_UART	2
#define RPI_FW_CLOCK_ARM	3
#define RPI_FW_CLOCK_CORE	4

/* RTC register ids for RPI_FW_TAG_GET_RTC_REG */
#define RPI5_RTC_TIME		0 /* seconds since the Unix epoch */

/* PSCI 0.2 function ids, the Pi 5 firmware runs TF-A (bl31) at EL3 */
#define RPI5_PSCI_SYSTEM_OFF	0x84000008
#define RPI5_PSCI_SYSTEM_RESET	0x84000009

/*
 * AuRPI5Initialize -- initialize the basic board requirement:
 * the firmware mailbox, and report what the firmware says about
 * the board
 */
extern void AuRPI5Initialize();

/*
 * AuRPI5PostSchedulerInitialize -- board work once the console is up:
 * repeat the PCIe/RP1 state where it can be read on HDMI
 */
extern void AuRPI5PostSchedulerInitialize();

/**
 * @brief AuRPI5SdhciInitialize -- register the BCM2712 SDHCI hosts on the
 * SDIO bus: sdio1 (SD card slot) and sdio2 (CYW43455 WLAN)
 */
extern void AuRPI5SdhciInitialize();

/**
 * @brief AuRPI5RngInitialize -- the SoC hardware RNG as the hwrng behind
 * /dev/random and /dev/urandom (Board/Rpi5/rpi5rng.c)
 */
extern void AuRPI5RngInitialize();

/*
 * AuRPI5DisplayInitialize -- when LittleBoot passed a desktop override
 * smaller than the framebuffer, repoint the console at a desktop sized
 * surface and stretch it over the HDMI mode (rpi5display.c). Called right
 * after AuConsolePostInitialise.
 */
extern void AuRPI5DisplayInitialize(KERNEL_BOOT_INFO* info);

/*
 * Serial console on the 40 pin header (GPIO14 TX / GPIO15 RX, 115200 8N1)
 * through RP1's uart0, for when only a GPIO serial cable is at hand.
 * Output is buffered until RP1 is up (rpi5uart.c).
 */
extern void AuRPI5Rp1UartInitialize();
extern void AuRPI5Rp1UartPutc(char c);

/*
 * AuRPI5PowerOff -- PSCI SYSTEM_OFF, does not return
 */
extern void AuRPI5PowerOff();

/*
 * AuRPI5Reboot -- PSCI SYSTEM_RESET, does not return
 */
extern void AuRPI5Reboot();

/*
 * AuRPI5GetRTCTime -- seconds since the Unix epoch from the PMIC RTC,
 * 0 when the firmware mailbox is not up yet or the RTC was never set
 */
extern uint64_t AuRPI5GetRTCTime();

/*
 * AuRPIGetFirmwareValue -- one value from a firmware "get" tag, returns
 * 1 on success
 */
AU_EXTERN AU_EXPORT int AuRPIGetFirmwareValue(uint32_t tag, uint32_t id, uint32_t* value);

/*
 * AuRPIGetClockRate -- firmware clock rate in Hz, 0 on failure
 */
AU_EXTERN AU_EXPORT uint32_t AuRPIGetClockRate(uint32_t clock_id);

/*
 * AuRPIGetBoardSerial -- 64-bit board serial number, 0 on failure
 */
AU_EXTERN AU_EXPORT uint64_t AuRPIGetBoardSerial();

/*
 * AuRPI5BtPower -- mux the Bluetooth UART pins (gpio24-27) on first use and
 * drive BT_ON (gio 29); returns 0 if the pin controller is not mapped
 */
AU_EXTERN AU_EXPORT int AuRPI5BtPower(int on);

#endif

#endif
