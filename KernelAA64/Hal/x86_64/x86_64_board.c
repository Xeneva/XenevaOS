/**
* @file x86_64_board.c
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
 * The x86_64 "board": a PC compatible machine. Implements the board
 * interface of BaseHdr/Board/board.h (Board/board.c on AArch64): power
 * control through ACPI and the boot time from the CMOS real time clock.
 */

#include <Board/board.h>
#include <Hal/x86_64/x86_64_acpi.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/basicacpi.h>
#include <Drivers/uart.h>
#include <aucon.h>

void AuAA64BoardInitialize() {
	AuTextOut("[aurora]: initializing board data (PC) \r\n");
	AuACPIEnable();
}

void AuAA64BoardPostSchedulerInitialize() {}

void AuAA64BoardSleepUS(uint32_t us) {
	uint64_t ticks = (get_cntfrq_el0() / 1000000ULL) * us;
	uint64_t start = get_cntpct_el0();
	while ((get_cntpct_el0() - start) < ticks)
		_wfi();
}

void AuAA64BoardSleepMS(uint32_t ms) {
	AuAA64BoardSleepUS(ms * 1000ULL);
}

void AuAA64BoardPowerDown() {
	UARTDebugOut("[aurora]: shutting down your system \r\n");
	X64AcpiShutdown();
}

void AuAA64BoardReboot() {
	UARTDebugOut("[aurora]: restarting your system \r\n");
	X64AcpiReset();
}

/* ---------------------------------------------------------------------
 * CMOS real time clock
 * --------------------------------------------------------------------- */
static uint8_t cmosRead(uint8_t reg) {
	x64_outportb(0x70, reg | 0x80); /* NMI stays disabled */
	return x64_inportb(0x71);
}

static uint8_t bcd(uint8_t v) {
	return (v & 0x0F) + (v >> 4) * 10;
}

static int64_t daysFromCivil(int64_t y, unsigned m, unsigned d) {
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const unsigned yoe = (unsigned)(y - era * 400);
	const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + (int64_t)doe - 719468;
}

/**
 * @brief AuAA64BoardGetBootEpoch -- seconds since the Unix epoch
 */
uint64_t AuAA64BoardGetBootEpoch() {
	/* wait for the end of an update cycle, read until two reads agree */
	uint8_t sec, min, hour, day, mon, year, cent = 0, regb;
	uint8_t s2, m2, h2, d2, mo2, y2;
	for (int i = 0; i < 1000000 && (cmosRead(0x0A) & 0x80); i++)
		;
	sec = cmosRead(0x00);
	min = cmosRead(0x02);
	hour = cmosRead(0x04);
	day = cmosRead(0x07);
	mon = cmosRead(0x08);
	year = cmosRead(0x09);
	do {
		s2 = sec;
		m2 = min;
		h2 = hour;
		d2 = day;
		mo2 = mon;
		y2 = year;
		for (int i = 0; i < 1000000 && (cmosRead(0x0A) & 0x80); i++)
			;
		sec = cmosRead(0x00);
		min = cmosRead(0x02);
		hour = cmosRead(0x04);
		day = cmosRead(0x07);
		mon = cmosRead(0x08);
		year = cmosRead(0x09);
	} while (s2 != sec || m2 != min || h2 != hour || d2 != day || mo2 != mon || y2 != year);
	cent = cmosRead(0x32);
	regb = cmosRead(0x0B);
	bool pm = (hour & 0x80) != 0;
	hour &= 0x7F;
	if (!(regb & 0x04)) {
		sec = bcd(sec);
		min = bcd(min);
		hour = bcd(hour);
		day = bcd(day);
		mon = bcd(mon);
		year = bcd(year);
		cent = bcd(cent);
	}
	if (!(regb & 0x02) && pm)
		hour = (hour + 12) % 24;
	int64_t full_year = (cent >= 19 && cent <= 30) ? cent * 100 + year : 2000 + year;
	if (mon < 1 || mon > 12 || day < 1 || day > 31)
		return 0;
	int64_t days = daysFromCivil(full_year, mon, day);
	return (uint64_t)(days * 86400 + hour * 3600 + min * 60 + sec);
}
