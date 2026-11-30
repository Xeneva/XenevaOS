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

#ifdef __TARGET_BUILD_RPI5__

#include <Board/Rpi5/rpi5.h>
#include <Mm/vmmngr.h>
#include <bordoisila_io.h>

/*
 * Serial console on the 40 pin header (pin 8 TX = GPIO14, pin 10 RX =
 * GPIO15, pin 6 GND), 115200 8N1, for boards without the 3 pin debug
 * connector's cable. The UART is the PL011 "uart0" inside RP1, so it is
 * reachable only once the PCIe link to RP1 is up: output before that is
 * kept in a buffer and written when the UART comes up, and LittleBoot's
 * own lines (before the kernel) never reach it.
 *
 * Register layout from the Linux RP1 drivers (pinctrl-rp1.c, clk-rp1.c):
 * GPIO14/15 take function ALT4 for uart0, the UART clock is clk_uart
 * with the crystal (50 MHz) as its auxiliary source.
 */

#define RP1_UART0_OFFSET	0x30000
#define RP1_CLOCKS_OFFSET	0x18000
#define RP1_IO_BANK0_OFFSET	0xD0000
#define RP1_PADS_BANK0_OFFSET 0xF0000

#define RP1_CLK_UART_CTRL	0x54
#define RP1_CLK_UART_DIV_INT 0x58
#define RP1_CLK_ENABLE		(1u << 11)
#define RP1_CLK_AUXSRC_SHIFT 5
#define RP1_CLK_AUXSRC_XOSC	2u
#define RP1_XOSC_HZ			50000000u

#define RP1_GPIO_CTRL(n)	(RP1_IO_BANK0_OFFSET + (n) * 8 + 4)
#define RP1_GPIO_FUNC_MASK	0x1Fu
#define RP1_GPIO_FUNC_UART0	4u
#define RP1_PAD(n)			(RP1_PADS_BANK0_OFFSET + 4 + (n) * 4)
#define RP1_PAD_IN_ENABLE	(1u << 6)
#define RP1_PAD_OUT_DISABLE	(1u << 7)

/* PL011 */
#define PL011_DR	0x00
#define PL011_FR	0x18
#define PL011_IBRD	0x24
#define PL011_FBRD	0x28
#define PL011_LCRH	0x2C
#define PL011_CR	0x30
#define PL011_ICR	0x44
#define PL011_FR_TXFF (1u << 5)
#define PL011_FR_BUSY (1u << 3)
#define PL011_LCRH_8N1_FIFO 0x70u
#define PL011_CR_ENABLE 0x301u /* UARTEN, TXE, RXE */

#define EARLY_BUF_SIZE 32768

static volatile uint8_t* rp1;
static volatile uint32_t* uart;
static bool uart_up;
static char early_buf[EARLY_BUF_SIZE];
static uint32_t early_len;

static inline uint32_t rp1Read(uint32_t off) {
	return bordoisila_rd32(rp1, off);
}

static inline void rp1Write(uint32_t off, uint32_t v) {
	bordoisila_wr32(rp1, off, v);
}

static void uartSend(char c) {
	/* a bounded wait: a stuck FIFO must never hang the kernel's output */
	for (uint32_t i = 0; i < 100000 && (uart[PL011_FR / 4] & PL011_FR_TXFF); i++)
		;
	uart[PL011_DR / 4] = (uint32_t)(uint8_t)c;
}

/**
 * @brief AuRPI5Rp1UartPutc -- one character to the header UART; kept
 * for later until the UART is up
 */
void AuRPI5Rp1UartPutc(char c) {
	if (uart_up) {
		uartSend(c);
		return;
	}
	if (early_len < EARLY_BUF_SIZE)
		early_buf[early_len++] = c;
}

/**
 * @brief AuRPI5Rp1UartInitialize -- pin mux, clock and PL011 of RP1's
 * uart0, then everything printed so far
 */
void AuRPI5Rp1UartInitialize() {
	if (uart_up || !AuRPI5RP1Available())
		return;
	rp1 = (volatile uint8_t*)AuMapMMIO(RP1_PERIPH_BASE, RP1_PERIPH_SIZE / PAGE_SIZE);
	if (!rp1)
		return;

	/* clk_uart from the crystal, undivided: a known 50 MHz whatever the
	 * firmware left behind */
	rp1Write(RP1_CLOCKS_OFFSET + RP1_CLK_UART_DIV_INT, 1);
	rp1Write(RP1_CLOCKS_OFFSET + RP1_CLK_UART_CTRL,
			 (RP1_CLK_AUXSRC_XOSC << RP1_CLK_AUXSRC_SHIFT) | RP1_CLK_ENABLE);

	/* GPIO14 (TX) and GPIO15 (RX): pad driving and listening, uart0 on
	 * the pin */
	for (uint32_t pin = 14; pin <= 15; pin++) {
		uint32_t pad = rp1Read(RP1_PAD(pin));
		rp1Write(RP1_PAD(pin), (pad | RP1_PAD_IN_ENABLE) & ~RP1_PAD_OUT_DISABLE);
		uint32_t ctrl = rp1Read(RP1_GPIO_CTRL(pin));
		/* OUTOVER and OEOVER 0: the peripheral drives and enables the pin */
		ctrl &= ~(RP1_GPIO_FUNC_MASK | (3u << 12) | (3u << 14));
		rp1Write(RP1_GPIO_CTRL(pin), ctrl | RP1_GPIO_FUNC_UART0);
	}

	/* 115200 baud: 50 MHz / (16 * 115200) = 27.1267 -> IBRD 27, FBRD 8 */
	uart = (volatile uint32_t*)(rp1 + RP1_UART0_OFFSET);
	uart[PL011_CR / 4] = 0;
	uart[PL011_ICR / 4] = 0x7FF;
	uart[PL011_IBRD / 4] = 27;
	uart[PL011_FBRD / 4] = 8;
	uart[PL011_LCRH / 4] = PL011_LCRH_8N1_FIFO;
	uart[PL011_CR / 4] = PL011_CR_ENABLE;
	uart_up = true;

	static const char banner[] = "\r\n[rpi5]: header UART up (GPIO14/15, 115200 8N1)\r\n";
	for (uint32_t i = 0; banner[i]; i++)
		uartSend(banner[i]);
	for (uint32_t i = 0; i < early_len; i++)
		uartSend(early_buf[i]);
	early_len = 0;
}

#endif
