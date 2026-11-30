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
#include <Board/RPI3bp/rpi3bp_pm.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <Hal/AA64/sched.h>
#include <Sync/bkl.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <Fs/vfs.h>
#include <Mm/kmalloc.h>
#include <Fs/Dev/devfs.h>
#include <Cred/group.h>
#include <Board/RPI3bp/rpi3bp.h>
#include <string.h>
#include <stdio.h>
#include <bordoisila_io.h>

#ifdef __TARGET_BOARD_RPI3__

#define PM_RSTC			   0x1C
#define PM_RSTS			   0x20
#define PM_WDOG			   0x24
#define PM_PASSWORD		   0x5A000000u
#define PM_RSTC_WRCFG_MASK 0x30u
#define PM_RSTC_FULL_RESET 0x20u
#define PM_RSTC_RESET	   0x102u
#define PM_WDOG_MASK	   0xFFFFFu
#define PM_WDOG_HZ		   65536u
#define PM_RSTS_HALT_BITS  0xAAAu /* partition 63 spread over the RSTS bits */
#define PM_RSTS_CLEAR	   0xFFFFFAAAu
#define PM_RESET_TICKS	   10u

static volatile uint8_t* pm_base;
static volatile uint32_t pm_ending;
static AA64Thread* wdog_thread;
static uint32_t wdog_timeout = RPI_WDOG_TIMEOUT_MS;

static inline uint32_t pm_read(uint32_t off) {
	return bordoisila_rd32(pm_base, off);
}

static inline void pm_write(uint32_t off, uint32_t val) {
	bordoisila_wr32_sync(pm_base, off, val);
}

/**
 @brief AuRPIPMInitialize -- map the pm base to
 mmio space
 */
void AuRPIPMInitialize() {
	if (pm_base)
		return;
	pm_base = (volatile uint8_t*)AuMapMMIO(RPI_PM_BASE, 1);
}

static void pm_arm(uint32_t ticks) {
	pm_write(PM_WDOG, PM_PASSWORD | (ticks & PM_WDOG_MASK));
	pm_write(PM_RSTC, PM_PASSWORD | (pm_read(PM_RSTC) & ~PM_RSTC_WRCFG_MASK) | PM_RSTC_FULL_RESET);
}

void AuRPIWatchdogStart(uint32_t timeout_ms) {
	if (!pm_base)
		return;
	if (timeout_ms > RPI_WDOG_MAX_MS)
		timeout_ms = RPI_WDOG_MAX_MS;
	pm_arm((uint32_t)(((uint64_t)timeout_ms * PM_WDOG_HZ) / 1000));
}

void AuRPIWatchdogPet() {
	if (pm_base && !pm_ending)
		AuRPIWatchdogStart(wdog_timeout);
}

void AuRPIWatchdogStop() {
	if (pm_base)
		pm_write(PM_RSTC, PM_PASSWORD | PM_RSTC_RESET);
}

uint32_t AuRPIWatchdogRemainingMS() {
	if (!pm_base || !(pm_read(PM_RSTC) & PM_RSTC_FULL_RESET))
		return 0;
	return (uint32_t)(((uint64_t)(pm_read(PM_WDOG) & PM_WDOG_MASK) * 1000) / PM_WDOG_HZ);
}

static void pm_reset_now() {
	__atomic_store_n(&pm_ending, 1, __ATOMIC_RELEASE);
	mask_irqs();
	pm_arm(PM_RESET_TICKS);
	for (;;)
		__asm__ volatile("wfi");
}

void AuRPIReboot() {
	AuRPIPMInitialize();
	UARTDebugOut("[rpi3-pm]: resetting \r\n");
	pm_reset_now();
}

void AuRPIPowerOff() {
	AuRPIPMInitialize();
	UARTDebugOut("[rpi3-pm]: halting \r\n");
	pm_write(PM_RSTS, PM_PASSWORD | (pm_read(PM_RSTS) & PM_RSTS_CLEAR) | PM_RSTS_HALT_BITS);
	pm_reset_now();
}

/*
 * ARM clock governor, run from the watchdog thread once a second (no thread
 * of its own). While cores are isolated for bound work the ARM is asked to
 * stay at its maximum rate; otherwise the firmware's own policy applies.
 * The firmware's protections still win: under-voltage and the temperature
 * limits cap the clock whatever is requested here, and the governor never
 * asks for more than "get max clock rate" reports. Its only job is to undo
 * a drop once the cause is gone (the firmware lowers the clock at once but
 * is slow to raise it again) and to report each change once.
 */
static uint32_t gov_max_hz, gov_min_hz, gov_requested_hz, gov_last_hz, gov_last_thr;
static uint32_t gov_target_hz, gov_calm_ticks;

/*
 * Thermal / supply aware: while cores are reserved for the model, the
 * clock tracks the highest step that stays below the firmware's own
 * limits instead of sitting at the maximum until the firmware cuts it to
 * the minimum (throttled at ~80 C, or at once on an under-voltage). A lower
 * clock draws less current and lets the firmware lower the core voltage,
 * so a weak supply recovers and the temperature levels off: steady tok/s
 * instead of max-then-600 MHz.
 *   under-voltage now, or >= 78 C, or firmware throttling: 200 MHz down
 *   >= 72 C: 100 MHz down
 *   <= 65 C with no under-voltage for 10 s: 100 MHz up (to the maximum)
 */
#define GOV_STEP_HZ      100000000u
#define GOV_HOT_MC       78000u
#define GOV_WARM_MC      72000u
#define GOV_COOL_MC      65000u
#define GOV_CALM_TICKS   10

static void clock_governor_tick() {
	uint32_t hz = 0, thr = 0, temp = 0;
	if (!gov_max_hz && (!AuRPIGetFirmwareValue(RPI_FW_TAG_GET_MAX_CLOCK, RPI_FW_CLOCK_ARM, &gov_max_hz) || !gov_max_hz))
		return;
	if (!gov_min_hz && (!AuRPIGetFirmwareValue(RPI_FW_TAG_GET_MIN_CLOCK, RPI_FW_CLOCK_ARM, &gov_min_hz) ||
						   !gov_min_hz || gov_min_hz > gov_max_hz))
		gov_min_hz = 600000000u;
	AuRPIGetFirmwareValue(RPI_FW_TAG_GET_CLOCK_MEASURED, RPI_FW_CLOCK_ARM, &hz);
	AuRPIGetFirmwareValue(RPI_FW_TAG_GET_THROTTLED, 0, &thr);
	AuRPIGetFirmwareValue(RPI_FW_TAG_GET_TEMPERATURE, 0, &temp);
	bool managed = AuCpuGetIsolatedMask() != 0;
	if (!managed) {
		gov_requested_hz = 0;   /* the firmware's own policy (idle clocks down) */
		gov_target_hz = 0;
	} else {
		if (!gov_target_hz)
			gov_target_hz = gov_max_hz;
		uint32_t t = gov_target_hz;
		/* bits 0-3: under-voltage, capped, throttled, soft limit right now */
		if ((thr & 1) || (thr & 4) || temp >= GOV_HOT_MC) {
			t = t > gov_min_hz + 2 * GOV_STEP_HZ ? t - 2 * GOV_STEP_HZ : gov_min_hz;
			gov_calm_ticks = 0;
		} else if (temp >= GOV_WARM_MC || (thr & 8)) {
			t = t > gov_min_hz + GOV_STEP_HZ ? t - GOV_STEP_HZ : gov_min_hz;
			gov_calm_ticks = 0;
		} else if (temp && temp <= GOV_COOL_MC && ++gov_calm_ticks >= GOV_CALM_TICKS) {
			t = t + GOV_STEP_HZ < gov_max_hz ? t + GOV_STEP_HZ : gov_max_hz;
			gov_calm_ticks = 0;
		}
		if (t != gov_target_hz || gov_requested_hz != gov_target_hz) {
			UARTDebugOut("[rpi3-pm]: governor: ARM %d -> %d MHz (%d.%d C%s) \r\n", gov_target_hz / 1000000,
				t / 1000000, temp / 1000, temp % 1000 / 100, (thr & 1) ? ", under-voltage" : "");
			gov_target_hz = t;
			gov_requested_hz = AuRPISetClockRate(RPI_FW_CLOCK_ARM, t);
			if (!gov_requested_hz)
				gov_requested_hz = t;   /* do not ask every second */
		}
	}
	/* a nonzero state the governor could not request away: say why, once */
	if ((thr & 0xF) != (gov_last_thr & 0xF) && (thr & 0xF))
		UARTDebugOut("[rpi3-pm]: ARM at %d MHz, firmware limit: %s%s%s%s \r\n", hz / 1000000,
			(thr & 1) ? "under-voltage " : "", (thr & 2) ? "clock capped " : "",
			(thr & 4) ? "throttled " : "", (thr & 8) ? "soft temperature limit" : "");
	gov_last_thr = thr;
	gov_last_hz = hz;
}

static void wdog_sleep_ms(uint64_t ms) {
	AA64Thread* self = AuGetCurrentThread();
	AuBKLReleaseAll();
	AuSleepThread(self, ms);
	while (*(volatile uint8_t*)&self->state == THREAD_STATE_SLEEP)
		__asm__ volatile("wfi");
	AuBKLReleaseAll();
}

/* /wdog.cnf holds "timeout=<ms>"; no file keeps the watchdog off (QEMU resets at once) */
static uint32_t wdog_read_config() {
	AuVFSNode* fsys = AuVFSFind((char*)"/");
	AuVFSNode* file = AuVFSOpen((char*)"/wdog.cnf");
	uint32_t ms = 0;
	if (!fsys || !file)
		return 0;
	char* buf = (char*)kmalloc(4096);
	if (!buf)
		return 0;
	memset(buf, 0, 4096);
	AuVFSNodeReadBlock(fsys, file, (uint64_t*)buf);
	char* p = strstr(buf, "timeout=");
	ms = RPI_WDOG_TIMEOUT_MS;
	if (p) {
		uint32_t v = 0;
		for (p += 8; *p >= '0' && *p <= '9'; p++)
			v = v * 10 + (uint32_t)(*p - '0');
		if (v)
			ms = v;
	}
	kfree(buf);
	return ms;
}

static void wdog_thread_main(uint64_t arg) {
	(void)arg;
	uint32_t timeout = wdog_read_config();
	AuBKLReleaseAll();
	if (!timeout) {
		UARTDebugOut("[rpi3-pm]: no /wdog.cnf, watchdog stays off \r\n");
		for (;;) {
			wdog_sleep_ms(RPI_WDOG_PET_MS);
			clock_governor_tick();
		}
	}
	if (timeout > RPI_WDOG_MAX_MS)
		timeout = RPI_WDOG_MAX_MS;
	wdog_timeout = timeout;
	AuRPIWatchdogStart(timeout);
	UARTDebugOut("[rpi3-pm]: watchdog armed, %d ms \r\n", timeout);
	for (;;) {
		wdog_sleep_ms(RPI_WDOG_PET_MS);
		AuRPIWatchdogPet();
		clock_governor_tick();
	}
}

void AuRPIWatchdogStartThread() {
	AuRPIPMInitialize();
	if (wdog_thread)
		return;
	wdog_thread = AuCreateKthread(wdog_thread_main, AuGetRootPageTable(), (char*)"rpi-wdog");
	if (!wdog_thread)
		UARTDebugOut("[rpi3-pm]: could not create the watchdog thread \r\n");
}

static char* fw_put(char* p, const char* key, uint64_t v, int base) {
	strcpy(p, key);
	p += strlen(p);
	if (base == 16) {
		*p++ = '0';
		*p++ = 'x';
	}
	sztoa(v, p, base);
	return p + strlen(p);
}

/* /dev/rpifw: "arm_mhz=N temp_mc=N throttled=0xN\n", fresh on every read */
static size_t fw_read(AuVFSNode* node, AuVFSNode* file, uint64_t* buffer, uint32_t length) {
	(void)node;
	(void)file;
	uint32_t hz = 0, temp = 0, thr = 0, core = 0;
	if (!AuRPIGetFirmwareValue(RPI_FW_TAG_GET_CLOCK_MEASURED, RPI_FW_CLOCK_ARM, &hz) || !hz)
		AuRPIGetFirmwareValue(RPI_FW_TAG_GET_CLOCK, RPI_FW_CLOCK_ARM, &hz);
	/* the core clock drives the L2 cache and the memory bus */
	AuRPIGetFirmwareValue(RPI_FW_TAG_GET_CLOCK_MEASURED, RPI_FW_CLOCK_CORE, &core);
	AuRPIGetFirmwareValue(RPI_FW_TAG_GET_TEMPERATURE, 0, &temp);
	AuRPIGetFirmwareValue(RPI_FW_TAG_GET_THROTTLED, 0, &thr);
	char text[96];
	char* p = fw_put(text, "arm_mhz=", hz / 1000000u, 10);
	p = fw_put(p, " temp_mc=", temp, 10);
	p = fw_put(p, " throttled=", thr, 16);
	p = fw_put(p, " core_mhz=", core / 1000000u, 10);
	*p++ = '\n';
	uint32_t n = (uint32_t)(p - text);
	if (!buffer || length < n)
		return 0;
	memcpy(buffer, text, n);
	return n;
}

/**
 * @brief AuRPIFirmwareNodeInitialize -- /dev/rpifw, the ARM clock,
 * SoC temperature and throttle state as the firmware reports them
 */
void AuRPIFirmwareNodeInitialize() {
	AuVFSNode* dev = AuVFSFind((char*)"/dev");
	if (!dev)
		return;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	if (!node)
		return;
	memset(node, 0, sizeof(AuVFSNode));
	strcpy(node->filename, "rpifw");
	node->flags = FS_FLAG_DEVICE;
	node->gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD);
	node->read = fw_read;
	AuDevFSAddFile(dev, "/", node);
}

#endif
