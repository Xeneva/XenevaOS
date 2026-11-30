/**
* @file x86_64_serial.c
*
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

/*
 * The kernel serial console on x86_64: the 16550 at COM1 (0x3F8). Same
 * interface (Drivers/uart.h) and the same formatter as the AArch64 PL011
 * driver (Drivers/uart.c): %d %x %c %s %f, one message at a time across
 * cores, recursive on the owning core.
 */

#include <Drivers/uart.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <string.h>
#include <stdio.h>

#define COM1 0x3F8

static bool _uart_initialized;

void UARTInitialize() {
	x64_outportb(COM1 + 1, 0x00); /* no interrupts */
	x64_outportb(COM1 + 3, 0x80); /* DLAB */
	x64_outportb(COM1 + 0, 0x01); /* 115200 baud */
	x64_outportb(COM1 + 1, 0x00);
	x64_outportb(COM1 + 3, 0x03); /* 8N1 */
	x64_outportb(COM1 + 2, 0xC7); /* FIFO on, cleared, 14 byte threshold */
	x64_outportb(COM1 + 4, 0x03); /* DTR, RTS */
	_uart_initialized = true;
}

bool is_uart_initialized() {
	return _uart_initialized;
}

void uartPutc(char c) {
	for (int i = 0; i < 100000 && !(x64_inportb(COM1 + 5) & 0x20); i++)
		x64_pause();
	x64_outportb(COM1, (uint8_t)c);
}

void uartPuts(const char* s) {
	while (*s)
		uartPutc(*s++);
}

/*
 * The formatter walks 8 byte argument slots, the layout of a Microsoft
 * x64 variadic call (va_list is a pointer to them). `end` bounds the walk
 * for UARTDebugOutUser: past it every argument reads 0.
 */
static void uartFormat(const char* format, uint64_t* arg, uint64_t* end) {
#define NEXT_ARG() ((end && arg >= end) ? 0 : *arg++)
	while (*format) {
		if (*format == '%') {
			++format;
			if (*format == 'd') {
				/* an int fills only the low half of its slot */
				uint32_t v = (uint32_t)NEXT_ARG();
				char buffer[sizeof(size_t) * 8 + 1];
				if ((int)v < 0) {
					uartPuts("-");
					v = (uint32_t)(-(int)v);
				}
				sztoa(v, buffer, 10);
				uartPuts(buffer);
			} else if (*format == 'c') {
				uartPutc((char)NEXT_ARG());
			} else if (*format == 'x') {
				uint64_t x = NEXT_ARG();
				char buffer[sizeof(size_t) * 8 + 1];
				sztoa(x, buffer, 16);
				uartPuts(buffer);
			} else if (*format == 's') {
				char* x = (char*)NEXT_ARG();
				if (!x)
					return;
				uartPuts(x);
			} else if (*format == 'f') {
				uint64_t bits = NEXT_ARG();
				double x;
				memcpy(&x, &bits, sizeof(x));
				uartPuts(ftoa(x, 2));
			} else if (*format == '%') {
				uartPuts("%");
			} else {
				char buf[3] = {'%', *format, 0};
				uartPuts(buf);
			}
		} else {
			uartPutc(*format);
		}
		++format;
	}
#undef NEXT_ARG
}

/* print lock: one message at a time across cores, recursive on the owner
 * core (a fault while printing still gets its report out), IRQ safe */
static uint32_t s_uart_lock_word;
static volatile uint32_t s_uart_owner;
static uint32_t s_uart_depth;

static void uartLockedFormat(const char* format, uint64_t* args, uint64_t* end) {
	uint64_t d = read_daif();
	mask_irqs();
	uint32_t me = AuGetCPUNum() + 1;
	if (s_uart_owner == me) {
		s_uart_depth++;
	} else {
		aa64_spinlock_acquire(&s_uart_lock_word);
		s_uart_owner = me;
		s_uart_depth = 1;
	}
	uartFormat(format, args, end);
	if (--s_uart_depth == 0) {
		s_uart_owner = 0;
		aa64_spinlock_release(&s_uart_lock_word);
	}
	restore_daif(d);
}

void UARTDebugOut(const char* format, ...) {
	__builtin_va_list ap;
	__builtin_va_start(ap, format);
	uartLockedFormat(format, (uint64_t*)ap, NULL);
	__builtin_va_end(ap);
}

/**
 * @brief UARTDebugOutUser -- SYS_TEXTOUT for a user process: the format
 * and five arguments, a sixth conversion or later reads 0
 */
void UARTDebugOutUser(const char* format, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
					  uint64_t a5) {
	uint64_t args[5] = {a1, a2, a3, a4, a5};
	if (!format)
		return;
	uartLockedFormat(format, args, &args[5]);
}
