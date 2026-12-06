/**
* @file imx8mp_hdmi_tx_c.h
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

#ifndef __IMX8MP_HDMI_TX_CONTROLLER_H__
#define __IMX8MP_HDMI_TX_CONTROLLER_H__

#define IMX8MP_HDMI_TX_CONTROLLER_BASE 0x32FD8000

#define DESIGN_ID  0x00
/* byte registers (reg-io-width 1), 0x7eff bytes: 8 pages */
#define IMX8MP_HDMI_TX_CONTROLLER_PAGES 8
#define HDMI_REVISION_ID 0x0001
#define HDMI_PRODUCT_ID0 0x0002
#define HDMI_PRODUCT_ID1 0x0003
#define HDMI_PHY_STAT0   0x3004
#define HDMI_MC_CLKDIS   0x4001
/* main controller PHY reset, bit 0 PHYRSTZ, active low: on the 8M Plus
 * this is the reset of the Samsung PHY core, so its PLL cannot lock
 * until it reads 1 */
#define HDMI_MC_PHYRSTZ  0x4005
#define HDMI_MC_PHYRSTZ_PHYRSTZ 0x01
#define INTERRUPT  0x100


#endif