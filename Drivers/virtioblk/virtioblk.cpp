/**
* @file virtioblk.cpp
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

#include <aurora.h>
#include <aucon.h>
#include "virtioblk.h"
#include <audrv.h>
#include <pcie.h>
#include <Drivers/virtio.h>
#include <Mm/vmmngr.h>
#include <Hal/lowlevel.h>
#include <Hal/percpu.h>
#include <Hal/sched_common.h>
#include <Drivers/uart.h>
#include <limits.h>

/* DMA is coherent on x86 and QEMU virt. Other ARM boards need cache
 * maintenance around the cacheable request and data buffers. */
#if defined(ARCH_ARM64) && !defined(__TARGET_BOARD_QEMU_VIRT__)
#define VIRTIO_CACHE_CLEAN(addr, len) aa64_dc_cvac_range((void*)(addr), (len))
#define VIRTIO_CACHE_INVALIDATE(addr, len) aa64_dc_ivac_range((void*)(addr), (len))
#else
#define VIRTIO_CACHE_CLEAN(addr, len) ((void)0)
#define VIRTIO_CACHE_INVALIDATE(addr, len) ((void)0)
#endif
#include <Mm/pmmngr.h>
#include <Mm/kmalloc.h>
#include <Fs/vdisk.h>
#include <string.h>
#include <stdio.h>

#define VIRTIO_F_VERSION_1 (1ull << 32)

#define VIRTBLK_SECTOR_BYTES 512U
#define VIRTBLK_MAX_QUEUE 256U
static_assert(INT_MAX < UINT32_MAX, "used length must hold the payload plus status");

struct VirtioBLKBuffer {
	uint64_t Addr;
	uint32_t Length;
	uint16_t Flags;
	uint16_t Next;
};

struct VirtioBLKAvail {
	uint16_t flags;
	volatile uint16_t index;
	uint16_t ring[VIRTBLK_MAX_QUEUE];
	uint16_t int_index;
};

struct VirtioBLKRing {
	uint32_t index;
	uint32_t length;
};

struct VirtioBLKUsed {
	uint16_t flags;
	volatile uint16_t index;
	struct VirtioBLKRing ring[VIRTBLK_MAX_QUEUE];
	uint16_t int_index;
};

struct VirtioBLKQueue {
	struct VirtioBLKBuffer buffers[VIRTBLK_MAX_QUEUE];
	struct VirtioBLKAvail available;
	struct VirtioBLKUsed used;
};
static_assert(sizeof(VirtioBLKQueue) <= 2 * PAGE_SIZE, "queue allocation too small");


/** static internal usable variables (per-device instance: the driver binds
 * every virtio-blk PCI function, i.e. both the ESP drive and the persistent
 * data drive, so singletons would make the second device clobber the first.
 * disk->data points at the owning instance --axiss */
struct VirtblkInst {
	bool in_use;
	bool busy;
	bool failed;
	bool dmaQuarantined;
	bool readOnly;
	bool writeback;
	volatile uint16_t* notify;
	VirtioCommonCfg* cfg;
	volatile VirtioBLKQueue* requestQ;
	uint16_t requestQ_sz;
	void* reqVirt;
	uint64_t reqPhys;
	uint16_t lastReq;
	uint16_t nextHead;
};

#define VIRTBLK_MAX_INST 4
static VirtblkInst s_inst[VIRTBLK_MAX_INST];


/* Orders normal memory, the device-mapped ring and the PCI doorbell, and
 * completes cache maintenance on noncoherent boards. */
static inline void virtioblk_dma_barrier() {
#if defined(ARCH_ARM64)
	__asm__ volatile("dsb sy" ::: "memory");
#else
	au_smp_mb(); /* mfence on x86_64 */
#endif
}

static bool virtioblk_reset(VirtioCommonCfg* cfg) {
	cfg->DeviceStatus = 0;
	virtioblk_dma_barrier();
	for (uint32_t spins = 0; spins < 10000000U; spins++) {
		if (cfg->DeviceStatus == 0)
			return true;
	}
	return false;
}


/**
 * @brief virtioblk_feature_negotiate -- check available
 * features of host device and enable only those
 * supported by the driver
 * @param cfg -- pointer to virtio common config
 * @param negotiated -- feature mask proposed to the device
 */
static bool virtioblk_feature_negotiate(VirtioCommonCfg* cfg, uint64_t& negotiated) {
	cfg->DevFeatureSelect = 0;
	isb_flush();
	dsb_ish();
	uint32_t features_lo = cfg->DevFeature;
	cfg->DevFeatureSelect = 1;
	isb_flush();
	dsb_ish();
	uint32_t feature_hi = cfg->DevFeature;
	uint64_t features = ((uint64_t)feature_hi << 32) | features_lo;

	if (!(features & VIRTIO_F_VERSION_1))
		return false;
	negotiated = VIRTIO_F_VERSION_1 | (features & (VIRTIO_BLK_F_RO | VIRTIO_BLK_F_FLUSH));
	/* Do not accept a configurable cache unless we can flush it. */
	if (negotiated & VIRTIO_BLK_F_FLUSH)
		negotiated |= features & VIRTIO_BLK_F_CONFIG_WCE;

	cfg->GuestFeatureSelect = 0;
	cfg->GuestFeature = negotiated & UINT32_MAX;
	isb_flush();
	dsb_ish();

	cfg->GuestFeatureSelect = 1;
	cfg->GuestFeature = (negotiated >> 32) & UINT32_MAX;
	isb_flush();
	dsb_ish();
	UARTDebugOut("[virtio-blk]: features negotiation done \r\n");
	return true;
}


/* AuMapMMIO takes a page base; retain the offset within the mapping. */
static volatile uint8_t* virtioblk_map_mmio(uint64_t phys, size_t length) {
	const size_t offset = phys & (PAGE_SIZE - 1);
	auto* page = (volatile uint8_t*)AuMapMMIO(phys - offset,
		(offset + length + PAGE_SIZE - 1) / PAGE_SIZE);
	return page ? page + offset : NULL;
}

static bool virtioblk_read_config(VirtblkInst* inst, volatile uint8_t* config,
								 uint64_t features, uint64_t& sectors) {
	auto* capacity = (volatile uint32_t*)config;
	uint8_t writeback = (features & VIRTIO_BLK_F_FLUSH) != 0;
	/* PCI exposes capacity as two 32-bit reads. Retry if config changes
	 * between them. CONFIG_WCE (if negotiated) overrides the FLUSH default. */
	for (unsigned attempt = 0; attempt < 16; ++attempt) {
		const uint8_t generation = inst->cfg->ConfigGeneration;
		virtioblk_dma_barrier();
		const uint32_t lo = capacity[0];
		const uint32_t hi = capacity[1];
		if (features & VIRTIO_BLK_F_CONFIG_WCE)
			writeback = config[OFFSETOF(struct virtioblk_dev_config, writeback)];
		virtioblk_dma_barrier();
		if (generation != inst->cfg->ConfigGeneration)
			continue;
		if (writeback > 1)
			return false;
		sectors = ((uint64_t)hi << 32) | lo;
		inst->writeback = writeback != 0;
		return true;
	}
	return false;
}


/**
 * @brief virtioblk_alloc_requestQ -- allocate requestQ
 * of virtio
 */
static bool virtioblk_alloc_requestQ(VirtblkInst* inst, uint64_t notifyBase,
								   uint32_t notifyLength, uint32_t notifyMultiplier) {
	VirtioCommonCfg* cfg = inst->cfg;
	cfg->QueueSelect = 0;
	virtioblk_dma_barrier();

	/* Queue 0 is never reconfigured after this. Map only its 16-bit
	 * doorbell, inside the notification capability, without narrowing
	 * the offset calculation or assuming it lies in the first page. */
	const uint64_t notifyOffset = (uint64_t)cfg->QueueNotifyOff * notifyMultiplier;
	if (notifyLength < sizeof(uint16_t) || notifyOffset > notifyLength - sizeof(uint16_t) ||
		((notifyBase + notifyOffset) & 1))
		return false;
	inst->notify = (volatile uint16_t*)virtioblk_map_mmio(notifyBase + notifyOffset,
														 sizeof(uint16_t));
	if (!inst->notify)
		return false;

	/* A split queue size is a power of two; this also keeps slot selection
	 * continuous when the 16-bit avail and used counters wrap. */
	uint16_t queueSz = cfg->QueueSize;
	if (queueSz > VIRTBLK_MAX_QUEUE)
		queueSz = VIRTBLK_MAX_QUEUE;
	if (queueSz < 4 || (queueSz & (queueSz - 1)))
		return false;
	uint64_t queuePhys = AuPmmngrAllocPages(2, 1, 0, AURORA_PAGE_DMA);
	if (!queuePhys || queuePhys == PMM_INVALID_PHYS)
		return false;
	volatile uint32_t* ring = (volatile uint32_t*)AuMapMMIO(queuePhys, 2);
	if (!ring) {
		AuPmmngrReleasePages(queuePhys);
		return false;
	}
	/* Initialize through the same device mapping used for all ring access. */
	for (size_t i = 0; i < 2 * PAGE_SIZE / sizeof(*ring); i++)
		ring[i] = 0;
	virtioblk_dma_barrier();
	inst->requestQ_sz = queueSz;
	inst->nextHead = 1;
	inst->requestQ = (volatile VirtioBLKQueue*)ring;
	inst->requestQ->available.flags = VIRTQ_AVAIL_F_NO_INTERRUPT;

	cfg->QueueSize = queueSz;
	cfg->QueueDesc = queuePhys;
	cfg->QueueAvail = queuePhys + OFFSETOF(struct VirtioBLKQueue, available);
	cfg->QueueUsed = queuePhys + OFFSETOF(struct VirtioBLKQueue, used);
	cfg->MSix = VIRTIO_MSI_NO_VECTOR;
	cfg->QueueMSixVector = VIRTIO_MSI_NO_VECTOR;
	virtioblk_dma_barrier();
	cfg->QueueEnable = 1;
	virtioblk_dma_barrier();
	return true;
}

/* Stop submitting once queue state is suspect. In-flight DMA memory
 * is quarantined on this path; teardown must check reset acknowledgement
 * before freeing any DMA memory that may have been submitted. */
static bool virtioblk_quiesce(VirtblkInst* inst) {
	inst->failed = true;
	if (virtioblk_reset(inst->cfg))
		return true;
	inst->dmaQuarantined = true;
	UARTDebugOut("[virtio-blk]: reset not acknowledged; DMA memory quarantined\r\n");
	return false;
}

/* Bound polling by elapsed time, rather than by MMIO/cache costs. */
static inline uint64_t virtioblk_counter() {
#if defined(ARCH_ARM64)
	uint64_t value;
	__asm__ volatile("mrs %0, cntpct_el0" : "=r"(value));
	return value;
#else
	return au_read_counter();
#endif
}

static uint64_t virtioblk_timeout_ticks() {
#if defined(ARCH_ARM64)
	const uint64_t freq = au_counter_freq();
	return freq ? freq * 10ULL : 100000000ULL;
#else
	const uint64_t freq = get_cntfrq_el0(); /* calibrated TSC frequency */
	return (freq ? freq : 2000000000ULL) * 10ULL;
#endif
}

/* Submit with the per-device request lock held. FLUSH has no data buffer. */
static bool virtioblk_submit(VirtblkInst* inst, uint32_t type, uint64_t lba,
							uint64_t phys, uint32_t bytes) {
	const bool hasData = type != VIRTIO_BLK_T_FLUSH;
	const bool read = type == VIRTIO_BLK_OP_IN;
	volatile VirtioBLKQueue* q = inst->requestQ;
	const uint16_t size = inst->requestQ_sz;
	const uint16_t previous = inst->lastReq;
	if (q->used.index != previous) {
		UARTDebugOut("[virtio-blk]: unexpected used-ring advance before submission\r\n");
		virtioblk_quiesce(inst);
		return false;
	}
	const uint16_t expected = (uint16_t)(previous + 1);
	const uint16_t usedSlot = previous % size;
	/* Never accept a zero-initialized ID or the previous ID in the slot:
	 * the head cycles through 1, 2, 3, while slot reuse is a power of two
	 * requests apart. Keep the head separate from the wrapping index. */
	const uint16_t head = inst->nextHead;
	const uint16_t nextHead = head == 3 ? 1 : head + 1;
	const uint16_t tail = 0;
	const uint64_t statusOffset = sizeof(virtio_blk_req_header_t);
	auto* hdr = (virtio_blk_req_header_t*)inst->reqVirt;
	auto* status = (volatile uint8_t*)((uint8_t*)inst->reqVirt + statusOffset);

	hdr->type = type;
	hdr->reserved = 0;
	hdr->sector = lba;
	*status = 0xFF;
	VIRTIO_CACHE_CLEAN(inst->reqVirt, statusOffset + 1);
	if (hasData) {
		if (read)
			VIRTIO_CACHE_INVALIDATE((void*)P2V(phys), bytes);
		else
			VIRTIO_CACHE_CLEAN((void*)P2V(phys), bytes);
	}
	virtioblk_dma_barrier();

	q->buffers[head].Addr = inst->reqPhys;
	q->buffers[head].Length = sizeof(*hdr);
	q->buffers[head].Flags = VIRTQ_DESC_F_NEXT;
	q->buffers[head].Next = hasData ? nextHead : tail;
	if (hasData) {
		q->buffers[nextHead].Addr = phys;
		q->buffers[nextHead].Length = bytes;
		q->buffers[nextHead].Flags = VIRTQ_DESC_F_NEXT | (read ? VIRTQ_DESC_F_WRITE : 0);
		q->buffers[nextHead].Next = tail;
	}
	q->buffers[tail].Addr = inst->reqPhys + statusOffset;
	q->buffers[tail].Length = 1;
	q->buffers[tail].Flags = VIRTQ_DESC_F_WRITE;
	q->buffers[tail].Next = 0;

	const uint16_t avail = q->available.index;
	q->available.ring[avail % size] = head;
	virtioblk_dma_barrier();
	q->available.index = (uint16_t)(avail + 1);
	virtioblk_dma_barrier();
	*inst->notify = 0; /* Queue index; notification data was not negotiated. */
	virtioblk_dma_barrier();

	const uint64_t started = virtioblk_counter();
	const uint64_t timeout = virtioblk_timeout_ticks();
	uint16_t used;
	while ((used = q->used.index) == previous) {
		if (virtioblk_counter() - started >= timeout) {
			/* Completion may have arrived after the first index read,
			 * including while this thread was preempted. */
			virtioblk_dma_barrier();
			used = q->used.index;
			if (used != previous)
				break;
			UARTDebugOut("[virtio-blk]: request timed out\r\n");
			virtioblk_quiesce(inst);
			return false;
		}
#if defined(ARCH_X64)
		au_cpu_relax();
#endif
	}

	/* Observe the element and DMA data only after observing the index. */
	virtioblk_dma_barrier();
	const uint32_t id = q->used.ring[usedSlot].index;
	const uint32_t length = q->used.ring[usedSlot].length;
	const uint32_t writable = read ? bytes + 1U : 1U;
	if (used != expected || q->used.index != expected || id != head ||
		length > writable) {
		UARTDebugOut("[virtio-blk]: malformed used-ring completion\r\n");
		virtioblk_quiesce(inst);
		return false;
	}
	inst->lastReq = expected;
	inst->nextHead = nextHead;
	/* The ring returned our chain, but a short used length does not
	 * cover the trailing status byte. Reclaim it without trusting or
	 * copying any response data. */
	if (length < writable)
		return false;
	VIRTIO_CACHE_INVALIDATE(inst->reqVirt, statusOffset + 1);
	virtioblk_dma_barrier();
	const uint8_t result = *status;
	if (result > VIRTIO_BLK_S_UNSUPP) {
		UARTDebugOut("[virtio-blk]: invalid response status\r\n");
		virtioblk_quiesce(inst);
		return false;
	}
	if (result != VIRTIO_BLK_S_OK)
		return false;
	if (read) {
		VIRTIO_CACHE_INVALIDATE((void*)P2V(phys), bytes);
		virtioblk_dma_barrier();
	}
	return true;
}

/* The queue has one in-flight request. If the timer preempts its owner,
 * a contender must schedule away (dropping the BKL), not spin waiting
 * for the owner. Boot probing takes the same uncontended fast path. */
static bool virtioblk_enter(VirtblkInst* inst) {
	while (__atomic_test_and_set(&inst->busy, __ATOMIC_ACQUIRE)) {
		/* Don't let a tick intervene between enqueuing on the sleep
		 * list and switching. The cooperative return leaves IRQs masked. */
#if defined(ARCH_ARM64)
		uint64_t daif;
		__asm__ volatile("mrs %0, daif\n\tmsr daifset, #2" : "=r"(daif) :: "memory");
#else
		const uint64_t rflags = x64_read_rflags();
		mask_irqs();
#endif
		AuPerCPU* cpu = AuGetPerCPU();
		AuThread* thread = cpu ? cpu->currentThread : NULL;
		const bool canSleep = thread && thread != cpu->idleThread;
		if (canSleep) {
			AuSleepThread(thread, 1);
			AuForceScheduler();
		}
#if defined(ARCH_ARM64)
		__asm__ volatile("msr daif, %0" :: "r"(daif) : "memory");
#else
		if (rflags & X86_RFLAGS_IF)
			enable_irqs();
#endif
		if (!canSleep)
			return false;
	}
	return true;
}

static void virtioblk_leave(VirtblkInst* inst) {
	__atomic_clear(&inst->busy, __ATOMIC_RELEASE);
}

static int virtblk_io(AuVDisk* disk, uint64_t lba, uint32_t count,
					  uint64_t* buffer, bool write) {
	if (!disk || !buffer || !count || count > INT_MAX / VIRTBLK_SECTOR_BYTES ||
		lba >= disk->max_blocks || count > disk->max_blocks - lba)
		return 0;
	VirtblkInst* inst = (VirtblkInst*)disk->data;
	if (!inst || !inst->in_use || (write && inst->readOnly) || !virtioblk_enter(inst))
		return 0;
	if (inst->failed) {
		virtioblk_leave(inst);
		return 0;
	}

	const uint32_t bytes = count * VIRTBLK_SECTOR_BYTES;
	const uint32_t type = write ? VIRTIO_BLK_OP_OUT : VIRTIO_BLK_OP_IN;
#if defined(ARCH_ARM64)
	uint64_t phys = AuPmmngrPinDmaStage(buffer, bytes);
	if (phys != PMM_INVALID_PHYS) {
		const bool ok = virtioblk_submit(inst, type, lba, phys, bytes);
		if (!inst->dmaQuarantined)
			AuPmmngrUnpinDmaStage(phys);
		virtioblk_leave(inst);
		return ok ? (int)bytes : 0;
	}
#endif

	/* Other callers and targets use a private, contiguous DMA allocation. */
	const uint32_t pages = (bytes + PAGE_SIZE - 1U) / PAGE_SIZE;
	const uint64_t bouncePhys = AuPmmngrAllocPages(pages, 1, 0, AURORA_PAGE_DMA);
	if (!bouncePhys || bouncePhys == PMM_INVALID_PHYS) {
		virtioblk_leave(inst);
		return 0;
	}
	void* bounce = (void*)P2V(bouncePhys);
	if (write)
		memcpy(bounce, buffer, bytes);

	const bool ok = virtioblk_submit(inst, type, lba, bouncePhys, bytes);
	const bool quarantine = inst->dmaQuarantined;
	virtioblk_leave(inst);

	if (ok && !write)
		memcpy(buffer, bounce, bytes);
	if (!quarantine)
		AuPmmngrReleasePages(bouncePhys);
	return ok ? (int)bytes : 0;
}

int virtblk_read_vdisk(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	return virtblk_io(disk, lba, count, buffer, false);
}

int virtblk_write_vdisk(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	return virtblk_io(disk, lba, count, buffer, true);
}

static int virtblk_flush_vdisk(AuVDisk* disk) {
	VirtblkInst* inst = disk ? (VirtblkInst*)disk->data : NULL;
	if (!inst || !inst->in_use || !virtioblk_enter(inst))
		return -1;
	const bool ok = !inst->failed && (!inst->writeback ||
		virtioblk_submit(inst, VIRTIO_BLK_T_FLUSH, 0, 0, 0));
	virtioblk_leave(inst);
	return ok ? 0 : -1;
}


/*
* AuDriverUnload -- deattach the driver from
* aurora system
*/
AU_EXTERN AU_EXPORT int AuDriverUnload() {
	/* Registered vdisks still hold callbacks into this driver. */
	for (int i = 0; i < VIRTBLK_MAX_INST; i++) {
		if (s_inst[i].in_use)
			return -1;
	}
	return 0;
}


/*
* AuDriverMain -- Main entry for virtio-blk device
*/
AU_EXTERN AU_EXPORT int AuDriverMain(AuDriver * drv) {
	int bus = drv->bus;
	int dev = drv->dev;
	int func = drv->func;
	uint64_t device = drv->device;

	/* one instance per PCI function: the ESP drive and the persistent
	 * data drive each get here once --axiss */
	VirtblkInst* inst = NULL;
	int instIdx = -1;
	for (int i = 0; i < VIRTBLK_MAX_INST; i++) {
		if (!s_inst[i].in_use) {
			inst = &s_inst[i];
			instIdx = i;
			break;
		}
	}
	if (!inst) {
		AuTextOut("[virtio-blk]: no free instance, device ignored \r\n");
		return 0;
	}
	memset(inst, 0, sizeof(VirtblkInst));
	inst->in_use = true;

	AuTextOut("[virtio-blk]: initializing instance %d \r\n", instIdx);
	/* This driver binds the QEMU-style modern transport in BAR 4. */
	size_t barSize = 0;
	const uint64_t bar = AuPCIEReadBAR(device, bus, dev, func, 4, &barSize);
	if (!bar || !barSize || barSize - 1 > UINT64_MAX - bar)
		return -1;

	uint16_t command = AuPCIERead(device, PCI_COMMAND, bus, dev, func);
	/* Poll exclusively: enable PCI decoding and bus mastering, but not INTx. */
	command |= 0x407;
	AuPCIEWrite(device, PCI_COMMAND, command, bus, dev, func);
	isb_flush();
	dsb_ish();

	volatile virtio_pci_cap* commonCap = NULL;
	volatile virtio_pci_cap* deviceCap = NULL;
	volatile virtio_notifier_cap* notifyCap = NULL;
	uint8_t cap_ptr = AuPCIERead(device, PCI_CAPABILITIES_PTR, bus, dev, func);
	for (unsigned count = 0; cap_ptr && count < 48; ++count) {
		if (cap_ptr < 0x40 || cap_ptr > 0xFC || (cap_ptr & 3))
			break;
		auto* cap = (volatile virtio_pci_cap*)(device + cap_ptr);
		if (cap->cap_vndr == VIRTIO_PCI_CAP_VENDOR_ID &&
			cap->cap_len >= sizeof(*cap) && cap_ptr + cap->cap_len <= 0x100 &&
			cap->bar == 4 && cap->offset < barSize && cap->length <= barSize - cap->offset) {
			if (!commonCap && cap->cfg_type == VIRTIO_PCI_CAP_COMMON_CFG)
				commonCap = cap;
			if (!deviceCap && cap->cfg_type == VIRTIO_PCI_CAP_DEVICE_CFG)
				deviceCap = cap;
			if (!notifyCap && cap->cfg_type == VIRTIO_PCI_CAP_NOTIFY_CFG &&
				cap->cap_len >= sizeof(*notifyCap))
				notifyCap = (volatile virtio_notifier_cap*)cap;
		}
		cap_ptr = cap->cap_next;
	}
	if (!commonCap || commonCap->length < sizeof(VirtioCommonCfg) ||
		!deviceCap || !notifyCap)
		return -1;
	const uint64_t commonPhys = bar + commonCap->offset;
	if (commonPhys & (alignof(VirtioCommonCfg) - 1))
		return -1;
	auto* cfg = (VirtioCommonCfg*)virtioblk_map_mmio(commonPhys, sizeof(VirtioCommonCfg));
	if (!cfg)
		return -1;
	inst->cfg = cfg;

	/** reset the virtio block device **/
	if (!virtioblk_reset(cfg))
		return -1;
	cfg->DeviceStatus = VIRTIO_STATUS_ACKNOWLEDGE;
	virtioblk_dma_barrier();
	cfg->DeviceStatus |= VIRTIO_STATUS_DRIVER;
	virtioblk_dma_barrier();
	uint64_t features;
	if (!virtioblk_feature_negotiate(cfg, features)) {
		cfg->DeviceStatus |= VIRTIO_STATUS_FAILED;
		return -1;
	}
	cfg->DeviceStatus |= VIRTIO_STATUS_FEATURES_OK;
	virtioblk_dma_barrier();
	if (!(cfg->DeviceStatus & VIRTIO_STATUS_FEATURES_OK)) {
		cfg->DeviceStatus |= VIRTIO_STATUS_FAILED;
		return -1;
	}
	inst->readOnly = (features & VIRTIO_BLK_F_RO) != 0;
	const uint64_t configPhys = bar + deviceCap->offset;
	const size_t configLength = (features & VIRTIO_BLK_F_CONFIG_WCE)
		? OFFSETOF(struct virtioblk_dev_config, writeback) + 1 : sizeof(uint64_t);
	volatile uint8_t* config = NULL;
	if (deviceCap->length >= configLength && (configPhys & 3) == 0)
		config = virtioblk_map_mmio(configPhys, configLength);
	uint64_t total_sect;
	if (!config || !virtioblk_read_config(inst, config, features, total_sect)) {
		UARTDebugOut("[virtio-blk]: invalid or unstable device configuration\r\n");
		cfg->DeviceStatus |= VIRTIO_STATUS_FAILED;
		return -1;
	}
	const uint64_t size_mb = total_sect / (1024 * 1024 / VIRTBLK_SECTOR_BYTES);
	const uint64_t size_gb = total_sect / (1024 * 1024 * 1024 / VIRTBLK_SECTOR_BYTES);

	inst->reqPhys = AuPmmngrAllocPage(AURORA_PAGE_DMA);
	if (!inst->reqPhys || inst->reqPhys == PMM_INVALID_PHYS) {
		cfg->DeviceStatus |= VIRTIO_STATUS_FAILED;
		return -1;
	}
	inst->reqVirt = (void*)P2V(inst->reqPhys);
	if (!virtioblk_alloc_requestQ(inst, bar + notifyCap->cap.offset,
								  notifyCap->cap.length, notifyCap->notifer_mult_base)) {
		AuPmmngrReleasePage(inst->reqPhys);
		cfg->DeviceStatus |= VIRTIO_STATUS_FAILED;
		return -1;
	}
	cfg->DeviceStatus |= VIRTIO_STATUS_DRIVER_OK;
	virtioblk_dma_barrier();

	/** whenever new storage device detected, three kernel objects
	 * are needed to create :
	 *  (1) --- VDisk info for read write access
	 *  (2) --- Device file at /dev for ioctl and raw read write 
	 *          without partition overhead, write it to anywhere
	 *  (3) --- File System node after registering partitions
	 */

	AuVDisk* disk = AuCreateVDisk();
	if (!disk) {
		virtioblk_quiesce(inst);
		return -1;
	}
	strcpy(disk->diskname, "virtio-blk");
	{
		int off = strlen(disk->diskname);
		sztoa(instIdx, disk->diskname + off, 10);
	}
	disk->data = inst;
	disk->Read = virtblk_read_vdisk; 
	disk->Write = virtblk_write_vdisk;
	if (!inst->readOnly && (features & VIRTIO_BLK_F_FLUSH))
		disk->Flush = virtblk_flush_vdisk;
	disk->max_blocks = total_sect;
	disk->blockSize = VIRTBLK_SECTOR_BYTES;
	disk->currentLBA = 0;

	AuVDiskCreateStorageFile(disk->diskPath);
	//** now open the disk file and add read write ioctl to it

	if (AuVDiskRegister(disk) != 0) {
		/* Registration may have submitted probe reads before failing.
		 * Keep the request page if the device has not stopped DMA. */
		if (virtioblk_quiesce(inst))
			AuPmmngrReleasePage(inst->reqPhys);
		kfree(disk);
		return -1;
	}

	/* Stable guest path: a FAT32 disk labelled XENEVADATA (see
	 * build_and_run_qemu.sh mkfs) is the persistent data disk and is
	 * renamed to /data. Anything else (e.g. the ESP boot drive, which
	 * also binds here) keeps its auto-assigned letter mount. --axiss */
	if (disk->fsys) {
		uint64_t sectPhys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
		if (sectPhys && sectPhys != PMM_INVALID_PHYS) {
			uint8_t* sect = (uint8_t*)P2V(sectPhys);
			memset(sect, 0, 512);
			if (disk->Read(disk, 0, 1, (uint64_t*)sect) > 0 &&
				memcmp(sect + 0x47, "XENEVADATA ", 11) == 0) {
				strcpy(disk->fsys->filename, "data");
			}
			AuPmmngrReleasePage(sectPhys);
		}
		AuTextOut("[virtio-blk-%d]: mounted at /%s \r\n", instIdx, disk->fsys->filename);
		UARTDebugOut("[virtio-blk-%d]: mounted at /%s \r\n", instIdx, disk->fsys->filename);
	}

	AuTextOut("[virtio-blk-%d]: initialized with max %d MB and %d GB \r\n", instIdx, size_mb, size_gb);
	AuTextOut("[virtio-blk-%d]: diskpath : %s \r\n", instIdx, disk->diskPath);

	return 0;
}
