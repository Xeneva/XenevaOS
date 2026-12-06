/**
* @file uart.c
* 
* BSD 2-Clause License
*
* Copyright (c) 2022-2025, Manas Kamal Choudhury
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

#if defined(__GNUC__) || defined(__clang__)
#ifndef __cplusplus
#include <stdbool.h>
#endif
#endif
#include <Drivers/uart.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <Hal/AA64/aa64percpu.h>
#include <Mm/vmmngr.h>
#include <aucon.h>
#include <va_list.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <Board/imx8mp/imx8mp_uart.h>
#include <bordoisila_io.h>
#ifdef __TARGET_BUILD_RPI5__
#include <Board/Rpi5/rpi5.h>
#endif

uint64_t* uartMMIO;
bool _uart_mapped = false;

static inline uint32_t uart_read_reg(uint32_t reg_offset) {
	return bordoisila_rd32((volatile void*)uartMMIO, reg_offset);
}

static inline void uart_write_reg(uint32_t reg_offset, uint32_t value) {
	bordoisila_wr32((volatile void*)uartMMIO, reg_offset, value);
}

/**
 * @brief UARTInitialize -- initialize uart serial output
 */
void UARTInitialize() {
#ifdef __TARGET_BOARD_RPI3__
	/* console is the mini UART, already programmed by LittleBoot */
	uartMMIO = (uint64_t*)AuMapMMIO(RPI_CONSOLE_UART, 1);
#else
	uartMMIO = (uint64_t*)AuMapMMIO(UART0_BASE, 1);
#endif
	AuTextOut("UART MMIO -> %x \n", uartMMIO);

#ifdef __TARGET_BOARD_QEMU_VIRT__
	uart_write_reg(UART_CR, 0);
	uart_write_reg(UART_IBRD, 13);
	uart_write_reg(UART_FBRD, 1);

	uart_write_reg(UART_LCR_H, UART_LCR_H_WLEN_8BIT | UART_LCR_H_FEN);

	uart_write_reg(UART_CR, UART_CR_UARTEN | UART_CR_TXE | UART_CR_RXE);

	uart_write_reg(UART_ICR, 0xffff);

	//enable irq
	uart_write_reg(UART_IMSC, UART_IMSC_RXIM | UART_IMSC_RTIM);
#elif __TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__ || (__TARGET_BOARD_IMX8MP_SOC__)
	au_imx8np_uart_initialize((uint64_t*)uartMMIO);
#endif

	_uart_mapped = true;
}

bool is_uart_initialized() {
	return _uart_mapped;
}

/**
 * @brief uartPutc -- put a single character to uart
 * @param c -- character to print
 */
void uartPutc(char c) {
#if defined(__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__) || defined(__TARGET_BOARD_IMX8MP_SOC__)
	au_imx8mp_uart_putc(c);
#elif defined(__TARGET_BOARD_RPI3__)
	/* mini UART: the PL011 belongs to the Bluetooth controller */
	volatile uint32_t* aux =
		(volatile uint32_t*)(_uart_mapped ? (uint64_t)uartMMIO : (uint64_t)RPI_CONSOLE_UART);
	while (!(aux[RPI_AUX_MU_LSR / 4] & RPI_AUX_MU_LSR_TXE))
		;
	aux[RPI_AUX_MU_IO / 4] = (uint32_t)(uint8_t)c;
#else

	uint64_t* mmioBase = 0;
	if (_uart_mapped)
		mmioBase = uartMMIO;
	else
		mmioBase = (uint64_t*)UART0_BASE;
	/* 32-bit accesses only: the BCM2837 peripheral bus does not support
	 * byte reads of FR / byte writes of DR (QEMU does, real silicon hangs
	 * polling a TXFF bit that never clears) */
	volatile uint32_t* uart0 = (volatile uint32_t*)mmioBase;
	while (uart0[0x18 / 4] & (1 << 5))
		;
	uart0[0] = (uint32_t)(uint8_t)c;
#ifdef __TARGET_BUILD_RPI5__
	/* the 40 pin header UART as well, once RP1 is up (rpi5uart.c) */
	AuRPI5Rp1UartPutc(c);
#endif
#endif
}

/**
 * @brief uartGetcNonBlocking -- read one received character from the
 * console UART if one is waiting
 * @return the character, -1 when nothing arrived
 */
int uartGetcNonBlocking(void) {
#if defined(__TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__) || defined(__TARGET_BOARD_IMX8MP_SOC__)
	return au_imx8mp_uart_getc_nb();
#elif defined(__TARGET_BOARD_RPI3__)
	volatile uint32_t* aux =
		(volatile uint32_t*)(_uart_mapped ? (uint64_t)uartMMIO : (uint64_t)RPI_CONSOLE_UART);
	if (!(aux[RPI_AUX_MU_LSR / 4] & 1u)) /* data ready */
		return -1;
	return (int)(aux[RPI_AUX_MU_IO / 4] & 0xFF);
#else
	/* PL011: FR.RXFE (bit 4) set while the receive FIFO is empty */
	volatile uint32_t* uart0 =
		(volatile uint32_t*)(_uart_mapped ? (uint64_t)uartMMIO : (uint64_t)UART0_BASE);
	if (uart0[0x18 / 4] & (1u << 4))
		return -1;
	uint32_t dr = uart0[0];
	if (dr & 0xF00) /* framing, parity, break, overrun */
		return -1;
	return (int)(dr & 0xFF);
#endif
}

/**
 * @brief uartPuts --serial output interface
 * @param s -- String
 */
void uartPuts(const char* s) {
	while (*s)
		uartPutc(*s++);
}

extern void AuUartPutString(const char* s);
/**
 * @brief UARTDebugOut -- standard text printing function
 * for early kernel using UART
 * @param text -- text to output
 */
static void UARTDebugOut_CallUnlocked(const char* format, void* reg_save_area, void* entry_sp) {
	/* x1..x7 sit in the save area; from the 8th argument on, AAPCS64 and
	 * Windows ARM64 variadics both pass them on the caller's stack at
	 * entry_sp. The save area is the stub's own frame, not contiguous with
	 * that stack, so a va_list over it read garbage from the 9th value of
	 * a call on (the MSVC-ABI build, which has no __GNUC__, used one). */
	uint64_t* arg_ptr = (uint64_t*)((uint8_t*)reg_save_area + 8);
	uint64_t* arg_reg_end = (uint64_t*)((uint8_t*)reg_save_area + 64);
#define AU_VA_SLOT() ((arg_ptr == arg_reg_end ? (arg_ptr = (uint64_t*)entry_sp) : 0), *arg_ptr++)
#define AU_VA_ARG(type) ((type)AU_VA_SLOT())
	while (*format) {
		if (*format == '%') {
			++format;
			if (*format == 'd') {
				size_t width = 0;
				if (format[1] == '.') {
					for (size_t i = 2; format[i] >= '0' && format[i] <= '9'; ++i) {
						width *= 10;
						width += format[i] - '0';
					}
				}
				/* an int fills only the low half of its slot */
				size_t i = (uint32_t)AU_VA_ARG(size_t);
				char buffer[sizeof(size_t) * 8 + 1];
				//	size_t len
				if ((int)i < 0) {
					uartPuts("-");
					i = ((int)i * -1);
					sztoa(i, buffer, 10);
				} else {
					sztoa(i, buffer, 10);
					size_t len = strlen(buffer);
				}
				/*	while (len++ < width)
				puts("0");*/
				uartPuts(buffer);
			} else if (*format == 'c') {
				int c = AU_VA_ARG(int);
				//char buffer[sizeof(size_t) * 8 + 1];
				//sztoa(c, buffer, 10);
				//puts(buffer);
				uartPutc(c);
			} else if (*format == 'x') {
				size_t x = AU_VA_ARG(size_t);
				char buffer[sizeof(size_t) * 8 + 1];
				sztoa(x, buffer, 16);
				//puts("0x");
				uartPuts(buffer);
			} else if (*format == 's') {
				char* x = AU_VA_ARG(char*);
				if (!x)
					return;
				uartPuts(x);
			} else if (*format == 'f') {
#ifdef __GNUC__
				double x = AU_VA_ARG(double);
#else
				/* Windows ARM64 passes variadic doubles in the integer
				 * registers / stack slots: same bits, reinterpret them */
				uint64_t bits = AU_VA_SLOT();
				double x;
				memcpy(&x, &bits, sizeof(x));
#endif
				uartPuts(ftoa(x, 2));
			} else if (*format == '%') {
				uartPuts("%");
			} else {
				char buf[3];
				buf[0] = '%';
				buf[1] = *format;
				buf[2] = '\0';
				uartPuts(buf);
			}
		} else {
			char buf[2];
			buf[0] = *format;
			buf[1] = '\0';
			uartPuts(buf);
		}
		++format;
	}
#undef AU_VA_ARG
#undef AU_VA_SLOT
}

/* UART print lock: one message at a time across cores. Recursive on the
 * owning core (a fault while printing still gets its report out) and IRQ
 * safe (interrupt handlers print too) */
extern void aa64_spinlock_acquire(uint32_t* lock);
extern void aa64_spinlock_release(uint32_t* lock);
static uint32_t s_uart_lock_word;
static volatile uint32_t s_uart_owner;
static uint32_t s_uart_depth;

void UARTDebugOut_Call(const char* format, void* reg_save_area, void* entry_sp) {
	uint64_t d = read_daif();
	mask_irqs();
	uint32_t me = AA64GetCPUNum() + 1;
	if (s_uart_owner == me) {
		s_uart_depth++;
	} else {
		aa64_spinlock_acquire(&s_uart_lock_word);
		s_uart_owner = me;
		s_uart_depth = 1;
	}
	UARTDebugOut_CallUnlocked(format, reg_save_area, entry_sp);
	if (--s_uart_depth == 0) {
		s_uart_owner = 0;
		aa64_spinlock_release(&s_uart_lock_word);
	}
	restore_daif(d);
}

/**
 * @brief UARTDebugOutUser -- SYS_TEXTOUT (_KePrint): print for a user
 * process. The syscall carries the format and five arguments in x0..x5;
 * nothing else of the caller's reaches the kernel, so a sixth conversion
 * or later reads 0 (a %s of it prints nothing) instead of whatever the
 * kernel stack or a stale register holds, which a %s would dereference.
 */
void UARTDebugOutUser(const char* format, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
					  uint64_t a5) {
	static const uint64_t beyond[32];
	uint64_t regs[8] = {(uint64_t)format, a1, a2, a3, a4, a5, 0, 0};
	if (!format)
		return;
	UARTDebugOut_Call(format, regs, (void*)beyond);
}

