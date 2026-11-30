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
#ifndef __RPI_SD_H__
#define __RPI_SD_H__

#include <stdint.h>

/*
 * SD memory card driver (rpisd.dll): every MBR partition of the card
 * becomes a vdisk. The controller belongs to the board and is reached
 * through the SDIO bus (BaseHdr/Drivers/sdio.h): the Pi 3 registers its
 * Arasan EMMC host, the Pi 5 its sdio1, both as SDIO_ROLE_SD_SLOT. This
 * driver only speaks the SD protocol.
 */

/* SD commands */
#define SD_GO_IDLE			0
#define SD_ALL_SEND_CID		2
#define SD_SEND_RCA			3
#define SD_SWITCH_FUNC		6
#define SD_SELECT			7
#define SD_SEND_IF_COND		8
#define SD_SEND_CSD			9
#define SD_STOP				12
#define SD_SET_BLOCKLEN		16
#define SD_READ_SINGLE		17
#define SD_READ_MULTI		18
#define SD_WRITE_SINGLE		24
#define SD_WRITE_MULTI		25
#define SD_APP_CMD			55
/* application commands, after SD_APP_CMD */
#define SD_SET_BUS_WIDTH	6
#define SD_SEND_OP_COND		41

/* R1 card status bits that fail a transfer */
#define R1_ERRORS 0xFD380000u

#define OCR_BUSY 0x80000000u
#define OCR_HCS	 0x40000000u
#define OCR_VDD	 0x00FF8000u

#define SD_BLOCK		512
#define SD_SEGMENT		128	/* blocks per locked transfer (64 KiB) */
#define SD_RETRIES		3
#define SD_MAX_PARTS	4

#endif
