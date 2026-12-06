/**
* @file imx8mp_wdog.c
* @brief i.MX8M Plus WDOG1 service
**/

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

#if defined(__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__) || defined(__TARGET_BOARD_IMX8MP_SOC__)

#include <Board/imx8mp/imx8mp_wdog.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <stdint.h>

static volatile uint8_t* _wdog_va;

static inline uint16_t wdog_read(uint32_t off) {
	return *(volatile uint16_t*)(_wdog_va + off);
}

static inline void wdog_write(uint32_t off, uint16_t val) {
	*(volatile uint16_t*)(_wdog_va + off) = val;
}

/*
 * imx8mp_wdog_ping -- the service sequence: two writes to WSR, in order;
 * anything else written between them restarts the sequence
 */
void imx8mp_wdog_ping() {
	if (!_wdog_va)
		return;
	wdog_write(IMX8MP_WDOG_WSR, 0x5555);
	wdog_write(IMX8MP_WDOG_WSR, 0xAAAA);
}

/*
 * imx8mp_wdog_init -- WDOG1 is only reported and serviced when the boot
 * firmware enabled it: the kernel never starts the watchdog itself.
 * WT (bits 15:8) may be rewritten at any time; the write-once bits
 * (WDZST, WDBG, WDE, ...) are written back with the value they already
 * hold, so nothing else changes
 */
void imx8mp_wdog_init() {
	_wdog_va = (volatile uint8_t*)AuMapMMIO(IMX8MP_WDOG1_BASE_ADDRESS, 1);
	if (!_wdog_va)
		return;

	uint16_t wcr = wdog_read(IMX8MP_WDOG_WCR);
	uint16_t wrsr = wdog_read(IMX8MP_WDOG_WRSR);
	if (!(wcr & IMX8MP_WDOG_WCR_WDE)) {
		UARTDebugOut("[imx8mp-wdog]: WDOG1 not running (WCR %x, WRSR %x) \r\n", wcr, wrsr);
		return;
	}

	uint32_t old_ms = (((uint32_t)(wcr >> IMX8MP_WDOG_WCR_WT_SHIFT)) + 1) * 500;
	imx8mp_wdog_ping();
	/* power-down counter: forces a reset 16 s after a reset unless cleared;
	 * U-Boot normally has, clearing it again is harmless */
	wdog_write(IMX8MP_WDOG_WMCR, 0);
	wcr = (uint16_t)((wcr & 0x00FFu) | (0xFFu << IMX8MP_WDOG_WCR_WT_SHIFT));
	wdog_write(IMX8MP_WDOG_WCR, wcr);
	imx8mp_wdog_ping();
	UARTDebugOut("[imx8mp-wdog]: WDOG1 running (timeout %d ms -> 128000 ms, WRSR %x), kernel services it \r\n",
				 old_ms, wrsr);
}

#endif
