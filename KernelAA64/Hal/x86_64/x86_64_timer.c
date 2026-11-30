/**
* @file x86_64_timer.c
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
 * The x86_64 time base: the TSC stands in for the AArch64 generic counter
 * (get_cntpct_el0 / get_cntfrq_el0). Its frequency is measured against the
 * 8254 PIT; the local APIC timer (the scheduler tick) is then measured
 * against the TSC. The clock helpers below keep the units of Hal/aa64cpu.c
 * (AA64CPUGetFreqencyHz is the counter frequency / 10000) because the
 * shared timer and TCP code compute with them.
 */

#include <Hal/x86_64/x86_64_cpu.h>
#include <Hal/x86_64/x86_64_lowlevel.h>
#include <Hal/x86_64/x86_64_irq.h>
#include <Hal/x86_64/x86_64_percpu.h>
#include <Board/board.h>
#include <Drivers/uart.h>
#include <aucon.h>
#include <_null.h>

#define PIT_HZ 1193182ULL

static uint64_t cpuFrequency; /* TSC Hz / 10000, see AA64CPUGetFreqencyHz */
static uint64_t basisTime;
static uint64_t bootTime;

/* TSC ticks over `count` PIT ticks: channel 2 in one shot mode, gated by
 * port 0x61, OUT2 (bit 5) rises at terminal count */
static uint64_t x64PitMeasure(uint16_t count) {
	uint8_t p61 = x64_inportb(0x61);
	x64_outportb(0x61, (p61 & ~0x02) | 0x01); /* gate on, speaker off */
	x64_outportb(0x43, 0xB0);				  /* ch2, lo/hi, mode 0 */
	x64_outportb(0x42, count & 0xFF);
	x64_outportb(0x42, count >> 8);
	p61 = x64_inportb(0x61);
	x64_outportb(0x61, p61 & ~0x01); /* restart: gate low, then high */
	x64_outportb(0x61, p61 | 0x01);
	uint64_t t0 = x64_rdtsc();
	uint64_t guard = 0;
	while (!(x64_inportb(0x61) & 0x20)) {
		if (++guard > 100000000ULL)
			return 0;
	}
	return x64_rdtsc() - t0;
}

static uint64_t x64CalibrateTSC() {
	/* best of three 20 ms windows: a VM exit can only make one longer */
	const uint16_t count = (uint16_t)(PIT_HZ / 50);
	uint64_t best = 0;
	for (int i = 0; i < 3; i++) {
		uint64_t t = x64PitMeasure(count);
		if (t && (best == 0 || t < best))
			best = t;
	}
	if (!best)
		return 0;
	return best * PIT_HZ / count;
}

/**
 * @brief X64TimerInitialize -- measure the TSC, then the local APIC timer
 */
void X64TimerInitialize() {
	uint32_t edx = 0;
	x64_cpuid(0x80000007, 0, NULL, NULL, NULL, &edx);
	uint64_t hz = x64CalibrateTSC();
	if (hz < 100000000ULL || hz > 20000000000ULL) {
		UARTDebugOut("[timer]: TSC calibration failed (%d), assuming 2 GHz \r\n", (int)(hz / 1000));
		hz = 2000000000ULL;
	}
	_x64_tsc_hz = hz;
	UARTDebugOut("[timer]: TSC %d MHz%s \r\n", (int)(hz / 1000000),
				 (edx & (1u << 8)) ? ", invariant" : "");

	cpuFrequency = _x64_tsc_hz / 10000;
	basisTime = x64_rdtsc() / cpuFrequency;
	bootTime = AuAA64BoardGetBootEpoch();

	X64LAPICTimerCalibrate();
	X64PerCPU* p = AuGetPerCPU();
	if (p)
		p->timer_freq = _x64_tsc_hz;
}

/* the AArch64 clock helpers, same units (see Hal/aa64cpu.c) */
uint64_t AA64CPUGetFreqencyHz() {
	return cpuFrequency;
}

uint64_t AA64GetPhysicalTimerCount() {
	return x64_rdtsc();
}

#define SUBSECONDS_PER_SECOND 1000000

static void updateTicks(uint64_t ticks, uint64_t* timerTick, uint64_t* timerSubticks) {
	*timerSubticks = ticks - basisTime;
	*timerTick = *timerSubticks / SUBSECONDS_PER_SECOND;
	*timerSubticks = *timerSubticks % SUBSECONDS_PER_SECOND;
}

void aa64_calculate_ticks(uint64_t seconds, uint64_t subsec, uint64_t* out_seconds,
						  uint64_t* out_subsec) {
	if (bootTime == 0 || cpuFrequency == 0) {
		*out_seconds = 0;
		*out_subsec = 0;
		return;
	}
	uint64_t curr = AA64GetPhysicalTimerCount();
	uint64_t timer_ticks, timer_subticks;
	updateTicks(curr / cpuFrequency, &timer_ticks, &timer_subticks);
	if (subsec + timer_subticks >= SUBSECONDS_PER_SECOND) {
		*out_seconds = timer_ticks + seconds + (subsec + timer_subticks) / SUBSECONDS_PER_SECOND;
		*out_subsec = (subsec + timer_subticks) % SUBSECONDS_PER_SECOND;
	} else {
		*out_seconds = timer_ticks + seconds;
		*out_subsec = timer_subticks + subsec;
	}
}
