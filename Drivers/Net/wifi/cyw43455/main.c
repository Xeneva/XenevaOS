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

#include "cyw43455.h"
#include <aucon.h>
#include <aurora.h>
#include <string.h>
#include <Hal/sched.h>
#include <Mm/vmmngr.h>
#include <Sync/bkl.h>
#include <timer.h>

/*
 * cyw43455.dll -- CYW43455 WLAN driver, loaded from /board.cnf on boards
 * that register an SDIO_ROLE_WLAN host (the Pi 5's sdio2).
 *
 * AuDriverMain runs milestones 0-2 (fast) and starts the driver thread,
 * which does the rest:
 *   0  the board powers the chip (WL_ON) and muxes its SDIO pins
 *   1  SDIO enumeration: CMD5/3/7, CCCR, CIS ids, 4-bit, 50 MHz
 *   2  F1/F2 block sizes, F1 on, ALP clock, backplane window, chip id and
 *      the core list from the enumeration ROM
 *   3  ARM halted, firmware + NVRAM into the CR4's TCM, ARM running, HT
 *      clock, F2 on, firmware ready; its console log is printed
 *   4  SDPCM + BCDC: MAC, version, CLM blob, event mask, interface up
 *   5  escan, every network found is printed
 * after that the thread keeps polling the chip and its console.
 *
 * Every stage reports on the kernel console and the debug UART.
 */

static Cyw43455 cyw;
static AuThread* cyw_thr;

#define CYW_START_DELAY_MS	300
#define CYW_SCAN_TIMEOUT_MS 15000
#define CYW_IDLE_POLL_MS	100

static void cyw_set_state(const char* s) {
	strncpy(cyw.state, s, sizeof(cyw.state) - 1);
	cyw.state[sizeof(cyw.state) - 1] = 0;
}

static int cyw_id_ok(const AuSdioCard* card) {
	uint16_t vendor =
		card->func_vendor[CYW_FUNC_WLAN] ? card->func_vendor[CYW_FUNC_WLAN] : card->vendor;
	uint16_t device =
		card->func_device[CYW_FUNC_WLAN] ? card->func_device[CYW_FUNC_WLAN] : card->device;
	return vendor == SDIO_VENDOR_ID_BROADCOM &&
		   (device == SDIO_DEVICE_ID_BROADCOM_43455 || device == SDIO_DEVICE_ID_BROADCOM_4345 ||
			device == SDIO_DEVICE_ID_BROADCOM_43430);
}

static int cyw_probe() {
	memset(&cyw, 0, sizeof(cyw));
	cyw_set_state("no-host");
	AuSdioHost* host = AuSdioFindHost(SDIO_ROLE_WLAN, 0);
	if (!host) {
		CYW_LOG("[cyw43455]: the board registered no WLAN SDIO slot \r\n");
		return -1;
	}

	/* milestones 0 + 1: power, pins, SDIO enumeration */
	cyw_set_state("sdio-enum");
	CYW_LOG("[cyw43455]: powering the WLAN chip on %s \r\n", host->name);
	int r = AuSdioIoInit(host, &cyw.card);
	if (r) {
		CYW_LOG("[cyw43455]: SDIO enumeration failed (%d), controller status %x \r\n",
				(int64_t)r,
				(uint64_t)host->last_status);
		return -1;
	}
	for (uint8_t fn = 1; fn <= cyw.card.num_funcs; fn++)
		CYW_LOG("[cyw43455]:   F%d id %x:%x, max block %d \r\n",
				(uint64_t)fn,
				(uint64_t)cyw.card.func_vendor[fn],
				(uint64_t)cyw.card.func_device[fn],
				(uint64_t)cyw.card.max_blksz[fn]);
	if (cyw.card.num_funcs < CYW_FUNC_WLAN || !cyw_id_ok(&cyw.card)) {
		CYW_LOG("[cyw43455]: not a BCM4345 or BCM43430 chip, stopping \r\n");
		return -1;
	}

	/* milestone 2: function 1, ALP clock, backplane, chip id, cores */
	cyw_set_state("bus-init");
	r = cyw_bus_init(&cyw);
	if (r)
		return -1;
	cyw_set_state("alp-clock");
	r = cyw_clock_alp(&cyw);
	if (r)
		return -1;
	cyw_set_state("chip-attach");
	r = cyw_chip_attach(&cyw);
	if (r)
		return -1;
	if (cyw.chip != BRCM_CC_4345_CHIP_ID && cyw.chip != BRCM_CC_43430_CHIP_ID)
		CYW_LOG("[cyw43455]: unexpected chip %x, continuing \r\n", (uint64_t)cyw.chip);

	cyw_set_state("chip-ready");
	CYW_LOG("[cyw43455]: backplane up, %d cores; the driver thread loads the firmware \r\n",
			(uint64_t)cyw.ncores);
	return 0;
}

/*
 * AuDriverMain -- driver entry, called by the driver manager from
 * /board.cnf
 */
/* ------------------------------------------------------------------
 * The driver thread
 * ------------------------------------------------------------------ */

/*
 * cyw_sleep_ms -- sleep the driver thread. The scheduler hands a resumed
 * kernel thread one BKL level; nothing here needs it, so it is dropped
 * again (holding it while polling the chip would stall every core)
 */
void cyw_sleep_ms(uint32_t ms) {
	AuThread* self = cyw_thr;
	if (!self) {
		cyw_delay_ms(ms);
		return;
	}
	AuBKLReleaseAll();
	AuSleepThread(self, ms ? ms : 1);
	while (*(volatile uint8_t*)&self->state == THREAD_STATE_SLEEP)
		__asm__ volatile("wfi");
	AuBKLReleaseAll();
}

static void cyw_fail(const char* what) {
	CYW_LOG("[cyw43455]: %s failed, stopped at stage %s \r\n", what, cyw.state);
}

/* milestones 3-5, then keep the chip serviced */
static void cyw_thread(uint64_t arg) {
	(void)arg;
	while (!cyw_thr)
		__asm__ volatile("yield");

	/* VFS work first, while this thread holds the BKL it started with */
	cyw_set_state("load-files");
	if (cyw.chip == BRCM_CC_43430_CHIP_ID) {
		cyw_load_file(CYW43430_FW_PATH, &cyw.fw);
		cyw_load_file(CYW43430_NVRAM_PATH, &cyw.nvram_text);
		cyw_load_file(CYW43430_CLM_PATH, &cyw.clm);
	} else {
		cyw_load_file(CYW_FW_PATH, &cyw.fw);
		cyw_load_file(CYW_NVRAM_PATH, &cyw.nvram_text);
		cyw_load_file(CYW_CLM_PATH, &cyw.clm);
	}
	AuBKLReleaseAll();
	if (!cyw.fw.data || !cyw.nvram_text.data) {
		cyw_fail("loading the firmware files (build_rpi5.sh / build_rpi3.sh pack them)");
		goto idle;
	}

	/* milestone 3, in brcmf_chip_recognition's order: ARM halted first,
	 * then the RAM layout and the PMU / KSO setup */
	cyw_set_state("chip-setup");
	if (cyw_chip_set_passive(&cyw) || cyw_chip_setup(&cyw)) {
		cyw_fail("chip setup");
		goto idle;
	}
	cyw_board_mac(cyw.mac);
	cyw_set_state("download");
	if (cyw_download(&cyw)) {
		cyw_fail("firmware download");
		goto idle;
	}
	cyw_free_blob(&cyw.fw);
	cyw_free_blob(&cyw.nvram_text);
	cyw_set_state("fw-boot");
	if (cyw_sdpcm_start(&cyw)) {
		cyw_fail("firmware boot");
		goto idle;
	}

	/* milestone 4 */
	cyw_set_state("fw-init");
	if (cyw_wlan_init(&cyw)) {
		cyw_fail("firmware setup");
		cyw_console_poll(&cyw);
		goto idle;
	}
	cyw_free_blob(&cyw.clm);

	/* milestone 7: the network interface, before the first scan so its
	 * results are visible to the ioctls */
	cyw_set_state("net");
	if (cyw_net_register(&cyw)) {
		cyw_fail("wlan0 registration");
		goto idle;
	}

	/* milestone 5 */
	cyw_set_state("scan");
	cyw_net_publish_scan(&cyw, 1);
	cyw_wlan_scan(&cyw, CYW_SCAN_TIMEOUT_MS);
	cyw_net_publish_scan(&cyw, 0);
	cyw_set_state("ready");
	CYW_LOG("[cyw43455]: ready: wlan0 takes scan / connect requests \r\n");

	/* milestone 6 and on: serve requests, keep frames moving */
	while (1) {
		CywRequest rq;
		if (cyw_net_take_request(&cyw, &rq)) {
			if (rq.disconnect || rq.connect)
				cyw_rejoin_forget(&cyw);
			if (rq.disconnect)
				cyw_leave(&cyw, "disconnected");
			if (rq.connect)
				cyw_join_retry(&cyw, rq.ssid, rq.pass);
			if (rq.scan) {
				cyw_net_publish_scan(&cyw, 1);
				cyw_wlan_scan(&cyw, CYW_SCAN_TIMEOUT_MS);
				cyw_net_publish_scan(&cyw, 0);
			}
			memset(&rq, 0, sizeof(rq)); /* the password */
		}
		cyw_service(&cyw);
		cyw_link_watch(&cyw);
		cyw_rejoin_poll(&cyw);
		/* busy: poll every millisecond; a queued frame or request wakes
		 * the thread early (cyw_net_wake) */
		uint64_t now = cyw_now_ms();
		uint32_t ms = now - cyw.last_traffic_ms < 500 ? 1 : (cyw.connected ? 10 : 50);
		cyw_sleep_ms(ms);
	}

idle:
	while (1) {
		if (cyw.fw_ready) {
			while (cyw_poll(&cyw))
				;
			cyw_console_poll(&cyw);
		}
		cyw_sleep_ms(CYW_IDLE_POLL_MS);
	}
}

/* one pass: chip events and frames in, queued frames out, frames to the
 * stack, the firmware's console now and then */
void cyw_service(Cyw43455* dev) {
	static uint64_t last_console;
	if (!dev->fw_ready)
		return;
	for (int i = 0; i < 8 && cyw_poll(dev); i++)
		;
	if (dev->nic) {
		cyw_net_tx_pump(dev);
		cyw_net_deliver(dev);
	}
	uint64_t now = cyw_now_ms();
	if (now - last_console >= 500) {
		cyw_console_poll(dev);
		last_console = now;
	}
}

/* a request or a frame for the thread: wake it now */
void cyw_net_wake(void) {
	if (cyw_thr)
		AuThreadMakeReady(cyw_thr);
}

/* kernel timer callback, first ticks after the scheduler started:
 * kernel threads created before AuSchedulerInitialize do not survive */
static void cyw_start_thread(void* param) {
	(void)param;
	if (cyw_thr)
		return;
	cyw_thr = AuCreateKthread(cyw_thread, AuGetRootPageTable(), (char*)"cyw43455");
	if (!cyw_thr)
		CYW_LOG("[cyw43455]: could not create the driver thread \r\n");
}

/*
 * AuDriverMain -- driver entry, called by the driver manager from
 * /board.cnf
 */
AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	int r = cyw_probe();
	if (r) {
		CYW_LOG("[cyw43455]: stopped at stage %s \r\n", cyw.state);
		return 1;
	}
	if (AuroraTimerStart(CYW_START_DELAY_MS, cyw_start_thread, NULL, -1) < 0) {
		CYW_LOG("[cyw43455]: no kernel timer free for the driver thread \r\n");
		return 1;
	}
	return 0;
}

/*
 * AuDriverUnload -- leave the chip as it is; nothing else uses the slot
 */
AU_EXTERN AU_EXPORT int AuDriverUnload(void* drv) {
	(void)drv;
	return 0;
}
