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

#ifndef __IMX8MP_WDOG_H__
#define __IMX8MP_WDOG_H__

#include <stdint.h>
#include <aurora.h>

/*
 * WDOG1 (0x30280000). U-Boot's watchdog driver starts it (60 s) before
 * bootefi, and an i.MX WDOG cannot be stopped again once WCR.WDE is set,
 * so the kernel must keep servicing it or the SoC resets.
 */
#define IMX8MP_WDOG1_BASE_ADDRESS 0x30280000

#define IMX8MP_WDOG_WCR  0x00 /* 16 bit control */
#define IMX8MP_WDOG_WSR  0x02 /* 16 bit service: 0x5555 then 0xAAAA */
#define IMX8MP_WDOG_WRSR 0x04 /* 16 bit reset status */
#define IMX8MP_WDOG_WMCR 0x08 /* 16 bit misc: bit 0 PDE, write-once clear */

#define IMX8MP_WDOG_WCR_WDE (1u << 2)
#define IMX8MP_WDOG_WCR_WT_SHIFT 8

/*
 * imx8mp_wdog_init -- map WDOG1, report its state, stretch its timeout
 * to the 128 s maximum and service it once
 */
extern void imx8mp_wdog_init();

/*
 * imx8mp_wdog_ping -- service WDOG1; safe before imx8mp_wdog_init (does
 * nothing) and from interrupt context
 */
AU_EXTERN AU_EXPORT void imx8mp_wdog_ping();

#endif
