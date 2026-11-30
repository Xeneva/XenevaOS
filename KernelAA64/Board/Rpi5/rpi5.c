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

#include <Board/Rpi5/rpi5.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <Sync/spinlock.h>
#include <aucon.h>
#include <string.h>
#include <Board/Rpi5/rpi5_pcie.h>
#include <bordoisila_io.h>

#ifdef __TARGET_BUILD_RPI5__

/*
 * BCM2712 (Raspberry Pi 5) board support.
 *
 * Most of the Pi 5 is driven by board neutral code: the GIC-400 by the
 * GICv2 path in Hal/gic.c, the debug UART by the PL011 path in
 * Drivers/uart.c, the secondary cores by PSCI CPU_ON (Hal/aa64smp.c) and
 * the timer by the generic CNTV code. What stays here is what only the
 * firmware knows about: the VideoCore property mailbox (board revision,
 * clocks, temperature, the PMIC RTC) and PSCI power off / reset.
 *
 * The HDMI framebuffer is allocated by LittleBoot through the same
 * mailbox before the kernel runs (KERNEL_BOOT_INFO.graphics_framebuffer).
 */

/* mailbox register offsets from BCM2712_MBOX_BASE */
#define VCMBOX_READ	  0x00
#define VCMBOX_STATUS 0x18
#define VCMBOX_WRITE  0x20

/* how long the VideoCore gets to answer a property request */
#define RPI5_MBOX_TIMEOUT_MS 1000

extern int64_t aa64_psci_call_smc(uint64_t fn, uint64_t arg1, uint64_t arg2, uint64_t arg3);

static volatile uint8_t* mbox_regs;
static uint64_t mbox_phys;
static volatile uint32_t* mbox;
static Spinlock* mbox_lock;

static inline void mmio_write32(volatile uint8_t* base, uint32_t off, uint32_t v) {
	bordoisila_wr32(base, off, v);
}

static inline uint32_t mmio_read32(volatile uint8_t* base, uint32_t off) {
	return bordoisila_rd32(base, off);
}

/* ------------------------------------------------------------------
 * VideoCore property mailbox
 * ------------------------------------------------------------------ */

static void mbox_dcache_clean_inval(void) {
	for (uint64_t va = (uint64_t)mbox; va < (uint64_t)mbox + PAGE_SIZE; va += 64)
		__asm__ volatile("dc civac, %0" ::"r"(va) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static void mbox_dcache_inval(void) {
	for (uint64_t va = (uint64_t)mbox; va < (uint64_t)mbox + PAGE_SIZE; va += 64)
		__asm__ volatile("dc ivac, %0" ::"r"(va) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

/**
 * @brief AuRPI5MailboxCall -- run the request in the mailbox buffer
 * on a mailbox channel and wait for the VideoCore's answer
 * @param channel -- mailbox channel
 * @return true if the firmware reported success
 */
static bool AuRPI5MailboxCall(uint8_t channel) {
	/* the VideoCore reaches ARM SDRAM through its bus alias */
	uint32_t msg = ((uint32_t)mbox_phys | BCM2712_VC_BUS_ALIAS) | (channel & 0xF);
	uint64_t timeout = (get_cntfrq_el0() / 1000) * RPI5_MBOX_TIMEOUT_MS;
	uint64_t start = get_cntpct_el0();

	/* the VideoCore reads and writes the buffer in memory */
	mbox_dcache_clean_inval();
	while (mmio_read32(mbox_regs, VCMBOX_STATUS) & RPI5_MBOX_FULL) {
		if ((get_cntpct_el0() - start) > timeout)
			return false;
	}
	mmio_write32(mbox_regs, VCMBOX_WRITE, msg);
	for (;;) {
		while (mmio_read32(mbox_regs, VCMBOX_STATUS) & RPI5_MBOX_EMPTY) {
			if ((get_cntpct_el0() - start) > timeout)
				return false;
		}
		if (mmio_read32(mbox_regs, VCMBOX_READ) == msg)
			break;
	}
	mbox_dcache_inval();
	return mbox[1] == RPI5_MBOX_RESPONSE;
}

/**
 * @brief AuRPI5MailboxGet -- run a "get" tag with an 8 byte value
 * buffer: words[0] goes in, both words come back
 * @return 1 on success
 */
static int AuRPI5MailboxGet(uint32_t tag, uint32_t words[2]) {
	if (!mbox)
		return 0;
	uint64_t flags = AuAcquireSpinlockIrqSave(mbox_lock);
	memset((void*)mbox, 0, 8 * sizeof(uint32_t));
	mbox[0] = 8 * 4;
	mbox[1] = RPI5_MBOX_REQUEST;
	mbox[2] = tag;
	mbox[3] = 8;
	mbox[4] = 0;
	mbox[5] = words[0];
	mbox[6] = 0;
	mbox[7] = RPI_FW_TAG_LAST;
	int ok = AuRPI5MailboxCall(RPI5_MBOX_CH_PROP) && (mbox[4] & RPI5_MBOX_RESPONSE);
	if (ok) {
		words[0] = mbox[5];
		words[1] = mbox[6];
	}
	AuReleaseSpinlockIrqRestore(mbox_lock, flags);
	return ok;
}

/**
 * @brief AuRPIGetFirmwareValue -- one value from a firmware "get" tag
 * @param tag -- property tag
 * @param id -- clock / sensor / register id the tag takes
 * @param value -- where to put the answer
 * @return 1 on success
 */
int AuRPIGetFirmwareValue(uint32_t tag, uint32_t id, uint32_t* value) {
	uint32_t words[2] = { id, 0 };
	if (!value || !AuRPI5MailboxGet(tag, words))
		return 0;
	*value = words[1];
	return 1;
}

/**
 * @brief AuRPIGetClockRate -- firmware clock rate in Hz, 0 on failure
 * @param clock_id -- firmware clock id (RPI_FW_CLOCK_*)
 */
uint32_t AuRPIGetClockRate(uint32_t clock_id) {
	uint32_t rate = 0;
	if (!AuRPIGetFirmwareValue(RPI_FW_TAG_GET_CLOCK, clock_id, &rate))
		return 0;
	return rate;
}

/**
 * @brief AuRPIGetBoardSerial -- 64-bit board serial number, 0 on failure
 */
uint64_t AuRPIGetBoardSerial() {
	uint32_t words[2] = { 0, 0 };
	if (!AuRPI5MailboxGet(RPI_FW_TAG_GET_BOARD_SERIAL, words))
		return 0;
	return ((uint64_t)words[1] << 32) | words[0];
}

/**
 * @brief AuRPI5GetRTCTime -- seconds since the Unix epoch from the
 * PMIC RTC, 0 when unavailable
 */
uint64_t AuRPI5GetRTCTime() {
	uint32_t secs = 0;
	if (!AuRPIGetFirmwareValue(RPI_FW_TAG_GET_RTC_REG, RPI5_RTC_TIME, &secs))
		return 0;
	return secs;
}

/**
 * @brief AuRPI5PrintBoard -- decode the new style board revision code
 * (bits 23:20 memory size, 11:4 board type, 3:0 revision)
 */
static void AuRPI5PrintBoard(uint32_t rev) {
	static const char* mem_size[] = { "256 MiB", "512 MiB", "1 GiB",  "2 GiB",
									  "4 GiB",	 "8 GiB",	"16 GiB" };
	uint32_t mem = (rev >> 20) & 0xF;
	uint32_t type = (rev >> 4) & 0xFF;
	AuTextOut("[rpi5]: board revision %x (type %x, rev 1.%d, %s) \r\n", rev, type, rev & 0xF,
			  mem < 7 ? mem_size[mem] : "unknown RAM");
}

/* ------------------------------------------------------------------
 * Board entry points
 * ------------------------------------------------------------------ */

/**
 * @brief AuRPI5Initialize -- initialize the basic board requirement
 */
void AuRPI5Initialize() {
	AuTextOut("[rpi5]: Raspberry Pi 5 (BCM2712) board initializing \r\n");

	mbox_regs = (volatile uint8_t*)AuMapMMIO(BCM2712_MBOX_BASE & ~0xFFFULL, 1) +
				(BCM2712_MBOX_BASE & 0xFFFULL);
	mbox_lock = AuCreateSpinlock(false);
	/* the buffer has to sit below 1 GiB, where the VideoCore's bus alias
	 * reaches ARM memory */
	uint64_t phys = AuPmmngrAllocPages(1, 1, BCM2712_VC_BUS_MASK, AURORA_PAGE_KERNEL);
	if (phys == PMM_INVALID_PHYS) {
		AuTextOut("[rpi5]: no memory below 1 GiB for the mailbox buffer \r\n");
		return;
	}
	mbox_phys = phys;
	mbox = (volatile uint32_t*)P2V(mbox_phys);
	memset((void*)mbox, 0, PAGE_SIZE);

	uint32_t value = 0;
	if (!AuRPIGetFirmwareValue(RPI_FW_TAG_GET_BOARD_REV, 0, &value)) {
		AuTextOut("[rpi5]: firmware mailbox not answering \r\n");
		return;
	}
	AuRPI5PrintBoard(value);
	if (AuRPIGetFirmwareValue(RPI_FW_TAG_GET_FIRMWARE_REV, 0, &value))
		AuTextOut("[rpi5]: firmware revision %x \r\n", value);
	AuTextOut("[rpi5]: board serial %x \r\n", AuRPIGetBoardSerial());
	AuTextOut("[rpi5]: arm clock %d MHz, core clock %d MHz \r\n",
			  AuRPIGetClockRate(RPI_FW_CLOCK_ARM) / 1000000,
			  AuRPIGetClockRate(RPI_FW_CLOCK_CORE) / 1000000);
	if (AuRPIGetFirmwareValue(RPI_FW_TAG_GET_TEMPERATURE, 0, &value))
		AuTextOut("[rpi5]: soc temperature %d C \r\n", value / 1000);
	AuTextOut("[rpi5]: rtc %d sec (unix) \r\n", AuRPI5GetRTCTime());
}

/**
 * @brief AuRPI5PostSchedulerInitialize -- board work once the console is
 * up: the PCIe bring-up ran before it, repeat where it ended up
 */
void AuRPI5PostSchedulerInitialize() {
	AuRPI5PCIeReport();
}

/**
 * @brief AuRPI5PowerOff -- PSCI SYSTEM_OFF through TF-A, does not return
 */
void AuRPI5PowerOff() {
	AuTextOut("[rpi5]: powering off \r\n");
	aa64_psci_call_smc(RPI5_PSCI_SYSTEM_OFF, 0, 0, 0);
	for (;;)
		__asm__ volatile("wfi");
}

/**
 * @brief AuRPI5Reboot -- PSCI SYSTEM_RESET through TF-A, does not return
 */
void AuRPI5Reboot() {
	AuTextOut("[rpi5]: restarting \r\n");
	aa64_psci_call_smc(RPI5_PSCI_SYSTEM_RESET, 0, 0, 0);
	for (;;)
		__asm__ volatile("wfi");
}

#endif
