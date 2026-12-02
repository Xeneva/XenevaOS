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

/*
 * NVMe controller bring-up, admin commands and the polled I/O path.
 *
 * Bring-up follows the order the specification (section 3.5.1) and Linux
 * (drivers/nvme/host/core.c nvme_enable_ctrl, pci.c) use:
 *   disable (CC.EN = 0) and wait for CSTS.RDY = 0 -- the firmware may have
 *   left the controller running with its own queues;
 *   program AQA/ASQ/ACQ; write CC without EN, then with EN; wait RDY = 1;
 *   identify, set the queue count, create the I/O CQ and then the SQ.
 *
 * Memory: queues and PRP lists live in uncached (AuMapMMIO) mappings and are
 * written with aligned 32/64 bit stores. Data buffers are ordinary cacheable
 * kernel memory: they are cleaned before a write and cleaned+invalidated
 * before and after a read.
 */

#include <aurora.h>
#include <aucon.h>
#include <Drivers/uart.h>
#include <audrv.h>
#include <pcie.h>
#include <string.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Hal/lowlevel.h>
#include "nvme.h"
#include "namespace.h"

static NVMeCtrl s_ctrl[NVME_MAX_CTRL];
static int s_ctrl_count;

/* A transport failure is permanent. While stopping, pending direct-DMA
 * requests still belong to the controller. */
enum { NVME_LIVE, NVME_STOPPING, NVME_DMA_STOPPED, NVME_DMA_UNCONFIRMED };

/* ---- low level helpers ---- */

static inline uint32_t rd32(NVMeCtrl* c, uint32_t reg) {
	return *(volatile uint32_t*)(c->mmio + reg);
}

static inline void wr32(NVMeCtrl* c, uint32_t reg, uint32_t v) {
	*(volatile uint32_t*)(c->mmio + reg) = v;
}

/* 64 bit registers as two 32 bit halves, low first: every controller
 * accepts that, not every interconnect passes a 64 bit MMIO access */
static inline uint64_t rd64(NVMeCtrl* c, uint32_t reg) {
	uint32_t lo = rd32(c, reg);
	uint32_t hi = rd32(c, reg + 4);
	return ((uint64_t)hi << 32) | lo;
}

static inline void wr64(NVMeCtrl* c, uint32_t reg, uint64_t v) {
	wr32(c, reg, (uint32_t)v);
	wr32(c, reg + 4, (uint32_t)(v >> 32));
}

#ifdef ARCH_X64
/* x86_64: DMA is cache coherent (no cache maintenance), the counter is the
 * TSC; its frequency comes from the kernel (get_cntfrq_el0) */
extern "C" uint64_t get_cntfrq_el0();
static inline void barrier_dsb(void) { __asm__ volatile("mfence" ::: "memory"); }
static inline void barrier_dmb(void) { __asm__ volatile("mfence" ::: "memory"); }
static inline void cpu_relax(void) { __asm__ volatile("pause" ::: "memory"); }

static inline uint64_t counter_now(void) {
	uint32_t lo, hi;
	__asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

static inline uint64_t counter_freq(void) { return get_cntfrq_el0(); }

static void NVMeCacheClean(const void* p, uint64_t len) {
	(void)p;
	(void)len;
	barrier_dsb();
}

static void NVMeCacheCleanInvalidate(const void* p, uint64_t len) {
	(void)p;
	(void)len;
	barrier_dsb();
}
#else
static inline void barrier_dsb(void) { __asm__ volatile("dsb sy" ::: "memory"); }
static inline void barrier_dmb(void) { __asm__ volatile("dmb sy" ::: "memory"); }
static inline void cpu_relax(void) { __asm__ volatile("yield" ::: "memory"); }

static inline uint64_t counter_now(void) {
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

static inline uint64_t counter_freq(void) {
	uint64_t v;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static inline uint32_t dcache_line(void) {
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return 4u << ((ctr >> 16) & 0xF);
}

static void NVMeCacheClean(const void* p, uint64_t len) {
	uint64_t line = dcache_line();
	uint64_t addr = (uint64_t)p;
	uint64_t a = addr & ~(line - 1);
	for (uint64_t off = 0, span = len + (addr - a); off < span; off += line)
		__asm__ volatile("dc cvac, %0" ::"r"(a + off) : "memory");
	barrier_dsb();
}

static void NVMeCacheCleanInvalidate(const void* p, uint64_t len) {
	uint64_t line = dcache_line();
	uint64_t addr = (uint64_t)p;
	uint64_t a = addr & ~(line - 1);
	for (uint64_t off = 0, span = len + (addr - a); off < span; off += line)
		__asm__ volatile("dc civac, %0" ::"r"(a + off) : "memory");
	barrier_dsb();
}
#endif

static inline uint64_t ms_to_ticks(uint64_t ms) { return counter_freq() / 1000 * ms; }

static inline uint64_t ctrl_lock(NVMeCtrl* c) { return AuAcquireSpinlockIrqSave(c->lock); }
static inline void ctrl_unlock(NVMeCtrl* c, uint64_t d) { AuReleaseSpinlockIrqRestore(c->lock, d); }

/* one uncached page for a queue, zeroed */
static bool alloc_queue_page(uint64_t* phys, void** virt) {
	uint64_t p = AuPmmngrAllocPage(AURORA_PAGE_DMA);
	if (p == PMM_INVALID_PHYS)
		return false;
	volatile uint64_t* v = (volatile uint64_t*)AuMapMMIO(p, 1);
	if (!v) {
		AuPmmngrReleasePage(p);
		return false;
	}
	for (uint32_t i = 0; i < NVME_PAGE_SIZE / 8; i++)
		v[i] = 0;
	*phys = p;
	*virt = (void*)v;
	return true;
}

static void queue_init(NVMeCtrl* c, NVMeQueue* q, uint16_t qid, uint16_t depth,
	uint64_t sq_phys, void* sq, uint64_t cq_phys, void* cq) {
	q->qid = qid;
	q->depth = depth;
	q->sq_phys = sq_phys;
	q->cq_phys = cq_phys;
	q->sq = (volatile NVMeSQE*)sq;
	q->cq = (volatile NVMeCQE*)cq;
	q->sq_db = (volatile uint32_t*)(c->mmio + NVME_REG_DBS + (2u * qid) * (4u << c->dstrd));
	q->cq_db = (volatile uint32_t*)(c->mmio + NVME_REG_DBS + (2u * qid + 1) * (4u << c->dstrd));
	q->sq_tail = 0;
	q->cq_head = 0;
	q->phase = 1;
}

static bool alloc_queue_pair(NVMeCtrl* c, NVMeQueue* q, uint16_t qid, uint16_t depth) {
	uint64_t sq_phys, cq_phys;
	void *sq, *cq;
	if (!alloc_queue_page(&sq_phys, &sq))
		return false;
	if (!alloc_queue_page(&cq_phys, &cq)) {
		AuPmmngrReleasePage(sq_phys);
		return false;
	}
	queue_init(c, q, qid, depth, sq_phys, sq, cq_phys, cq);
	return true;
}

/* copy a command into the SQ with aligned 32 bit stores (Device memory) */
static void sq_push(NVMeQueue* q, const NVMeSQE* cmd) {
	volatile uint32_t* d = (volatile uint32_t*)&q->sq[q->sq_tail];
	const uint32_t* s = (const uint32_t*)cmd;
	for (int i = 0; i < 16; i++)
		d[i] = s[i];
	if (++q->sq_tail == q->depth)
		q->sq_tail = 0;
}

static inline void sq_ring(NVMeQueue* q) {
	barrier_dsb();
	*q->sq_db = q->sq_tail;
}

/* Sample phase and CID in one Device-memory load. Do not advance the CQ
 * until the caller validates SQID and ownership of the CID. */
static bool cq_peek(NVMeQueue* q, uint16_t* sqid, uint16_t* cid, uint16_t* status) {
	const volatile NVMeCQE* e = &q->cq[q->cq_head];
	uint32_t dw3 = e->status_cid;
	if (((dw3 >> 16) & 1) != q->phase)
		return false;
	barrier_dmb();
	*sqid = (uint16_t)(e->sq_info >> 16);
	*cid = (uint16_t)dw3;
	*status = (uint16_t)(dw3 >> 17);
	return true;
}

static void cq_advance(NVMeQueue* q) {
	if (++q->cq_head == q->depth) {
		q->cq_head = 0;
		q->phase ^= 1;
	}
}

static inline void cq_ring(NVMeQueue* q) { *q->cq_db = q->cq_head; }

static bool wait_ready(NVMeCtrl* c, bool ready) {
	uint64_t start = counter_now();
	uint64_t timeout = ms_to_ticks(c->ready_timeout_ms);
	for (;;) {
		uint32_t csts = rd32(c, NVME_REG_CSTS);
		if (csts == UINT32_MAX || (ready && (csts & NVME_CSTS_CFS)))
			return false;   /* device gone or failed to enable */
		if (((csts & NVME_CSTS_RDY) != 0) == ready)
			return true;
		if (counter_now() - start >= timeout) {
			UARTDebugOut("[nvme%d]: not %s, CSTS=%x \r\n", (uint64_t)c->index,
				ready ? "ready" : "disabled", (uint64_t)csts);
			return false;
		}
		cpu_relax();
	}
}

static bool controller_ready(NVMeCtrl* c) {
	return (rd32(c, NVME_REG_CSTS) & (NVME_CSTS_RDY | NVME_CSTS_CFS)) == NVME_CSTS_RDY;
}

/* Lock held. Start disabling without a long IRQ-disabled wait. */
static void stop_locked(NVMeCtrl* c) {
	if (c->dead)
		return;
	c->dead = NVME_STOPPING;
	c->stop_started = counter_now();
	uint32_t cc = rd32(c, NVME_REG_CC);
	if (cc != UINT32_MAX && (cc & NVME_CC_EN))
		wr32(c, NVME_REG_CC, cc & ~NVME_CC_EN);
}

static void check_stopped_locked(NVMeCtrl* c) {
	if (c->dead != NVME_STOPPING)
		return;
	uint32_t csts = rd32(c, NVME_REG_CSTS);
	if (csts != UINT32_MAX && !(csts & NVME_CSTS_RDY)) {
		barrier_dsb();
		c->dead = NVME_DMA_STOPPED;
	} else if (counter_now() - c->stop_started >= ms_to_ticks(c->ready_timeout_ms)) {
		c->dead = NVME_DMA_UNCONFIRMED;
		UARTDebugOut("[nvme%d]: disable not acknowledged; DMA stop unconfirmed \r\n",
			(uint64_t)c->index);
	}
}

/* ---- admin queue (bring-up only, one command at a time) ---- */

static int admin_locked(NVMeCtrl* c, NVMeSQE* cmd) {
	if (c->dead)
		return -1;
	uint16_t sqid, got, status;
	if (!controller_ready(c) || cq_peek(&c->admin, &sqid, &got, &status)) {
		stop_locked(c);
		return -1;
	}
	uint16_t cid = c->admin_cid++;
	cmd->cdw0 = (cmd->cdw0 & 0xFFFF) | ((uint32_t)cid << 16);
	sq_push(&c->admin, cmd);
	sq_ring(&c->admin);

	uint64_t start = counter_now();
	uint64_t timeout = ms_to_ticks(NVME_IO_TIMEOUT_MS);
	for (;;) {
		if (cq_peek(&c->admin, &sqid, &got, &status)) {
			if (sqid != c->admin.qid || got != cid) {
				UARTDebugOut("[nvme%d]: unexpected admin CQE SQID %d CID %d \r\n",
					(uint64_t)c->index, (uint64_t)sqid, (uint64_t)got);
				stop_locked(c);
				return -1;
			}
			cq_advance(&c->admin);
			cq_ring(&c->admin);
			if (status)
				UARTDebugOut("[nvme%d]: admin opcode %x failed, status %x \r\n",
					(uint64_t)c->index, (uint64_t)(cmd->cdw0 & 0xFF), (uint64_t)status);
			return status;
		}
		if (!controller_ready(c) || counter_now() - start >= timeout) {
			UARTDebugOut("[nvme%d]: admin opcode %x timed out or controller offline \r\n",
				(uint64_t)c->index, (uint64_t)(cmd->cdw0 & 0xFF));
			stop_locked(c);
			return -1;
		}
		cpu_relax();
	}
}

static int admin_command(NVMeCtrl* c, NVMeSQE* cmd) {
	uint64_t d = ctrl_lock(c);
	int r = admin_locked(c, cmd);
	ctrl_unlock(c, d);
	return r;
}

int NVMeIdentify(NVMeCtrl* c, uint32_t cns, uint32_t nsid) {
	uint64_t d = ctrl_lock(c);
	if (c->dead) {
		ctrl_unlock(c, d);
		return -1;
	}
	NVMeSQE cmd = {};
	cmd.cdw0 = NVME_ADMIN_IDENTIFY;
	cmd.nsid = nsid;
	cmd.prp1 = c->scratch_phys;
	cmd.cdw10 = cns;
	memset(c->scratch, 0, NVME_PAGE_SIZE);
	NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);
	int r = admin_locked(c, &cmd);
	if (!r)
		NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);
	ctrl_unlock(c, d);
	return r;
}

static bool identify_controller(NVMeCtrl* c) {
	if (NVMeIdentify(c, NVME_ID_CNS_CTRL, 0))
		return false;

	const uint8_t* id = c->scratch;
	/* ASCII, space padded: trim the padding */
	for (int i = 0; i < 40; i++) c->model[i] = (char)id[NVME_IDC_MN + i];
	for (int i = 0; i < 20; i++) c->serial[i] = (char)id[NVME_IDC_SN + i];
	for (int i = 39; i >= 0 && (c->model[i] == ' ' || !c->model[i]); i--) c->model[i] = 0;
	for (int i = 19; i >= 0 && (c->serial[i] == ' ' || !c->serial[i]); i--) c->serial[i] = 0;
	c->nn = *(const uint32_t*)(id + NVME_IDC_NN);

	/* MDTS is in units of the minimum page size, 0 = no limit */
	uint8_t mdts = id[NVME_IDC_MDTS];
	c->max_xfer = NVME_MAX_XFER;
	/* MDTS >= 5 is at least our 128 KiB limit (4 KiB minimum pages). */
	if (mdts && mdts < 5) {
		uint64_t lim = (uint64_t)NVME_PAGE_SIZE << mdts;
		if (lim < c->max_xfer)
			c->max_xfer = (uint32_t)lim;
	}
	return true;
}

static int create_io_queues(NVMeCtrl* c) {
	NVMeSQE cmd;

	/* one submission and one completion queue (0's based counts) */
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_SET_FEATURES;
	cmd.cdw10 = NVME_FEAT_NUM_QUEUES;
	cmd.cdw11 = 0;
	if (admin_command(c, &cmd))
		return -1;

	uint16_t depth = NVME_IO_DEPTH;
	if (depth > NVME_CAP_MQES(c->cap) + 1)
		depth = (uint16_t)(NVME_CAP_MQES(c->cap) + 1);

	if (!alloc_queue_pair(c, &c->io, 1, depth))
		return -1;

	/* completion queue first: physically contiguous, polled (IEN = 0) */
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_CREATE_CQ;
	cmd.prp1 = c->io.cq_phys;
	cmd.cdw10 = ((uint32_t)(depth - 1) << 16) | 1;
	cmd.cdw11 = 1;
	int rc = admin_command(c, &cmd);
	if (rc) {
		AuPmmngrReleasePage(c->io.sq_phys);   /* never published */
		if (rc > 0)
			AuPmmngrReleasePage(c->io.cq_phys);
		return -1;
	}

	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_CREATE_SQ;
	cmd.prp1 = c->io.sq_phys;
	cmd.cdw10 = ((uint32_t)(depth - 1) << 16) | 1;
	cmd.cdw11 = (1u << 16) | 1;   /* CQ 1, physically contiguous */
	rc = admin_command(c, &cmd);
	if (rc) {
		/* The CQ is already live. Only a matched error lets us release the SQ. */
		if (rc > 0)
			AuPmmngrReleasePage(c->io.sq_phys);
		return -1;
	}

	/* PRP list room for every command slot */
	uint32_t slots = depth - 1;
	uint32_t pages = (slots * NVME_PRP_SLOT_BYTES + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
	uint64_t prp_phys = AuPmmngrAllocPages(pages, 1, 0, AURORA_PAGE_DMA);
	if (prp_phys == PMM_INVALID_PHYS)
		return -1;
	uint8_t* prp = (uint8_t*)AuMapMMIO(prp_phys, pages);
	if (!prp) {
		AuPmmngrReleasePages(prp_phys);
		return -1;
	}
	for (uint32_t i = 0; i < slots; i++) {
		c->slots[i].prp_list = (volatile uint64_t*)(prp + i * NVME_PRP_SLOT_BYTES);
		c->slots[i].prp_phys = prp_phys + (uint64_t)i * NVME_PRP_SLOT_BYTES;
	}
	return 0;
}

static int controller_init(NVMeCtrl* c, AuDriver* drv) {
	if (!ms_to_ticks(1))
		return -1;
	uint64_t device = drv->device;
	int bus = drv->bus, dev = drv->dev, func = drv->func;

	/* Allow MMIO with INTx masked. Do not start bus mastering before
	 * publishing the admin rings (firmware may already have enabled it). */
	uint32_t command = AuPCIERead(device, PCI_COMMAND, bus, dev, func) & 0xFFFF;
	command |= (1u << 1) | (1u << 10);

	uint32_t bar0 = AuPCIERead(device, PCI_BAR0, bus, dev, func);
	uint32_t bar_type = (bar0 >> 1) & 3u;
	if (bar0 == UINT32_MAX || (bar0 & 1u) || bar_type == 1u || bar_type == 3u)
		return -1;
	uint64_t base = bar0 & ~0xFULL;
	if (bar_type == 2)   /* 64 bit memory BAR */
		base |= (uint64_t)AuPCIERead(device, PCI_BAR1, bus, dev, func) << 32;
	if (!base) {
		UARTDebugOut("[nvme%d]: BAR0 not assigned \r\n", (uint64_t)c->index);
		return -1;
	}
	AuPCIEWrite(device, PCI_COMMAND, command, bus, dev, func);

	/* registers + the doorbells of queues 0 and 1 */
	c->mmio = (uint64_t)AuMapMMIO(base, 2);
	if (!c->mmio)
		return -1;
	c->cap = rd64(c, NVME_REG_CAP);
	if (c->cap == UINT64_MAX || NVME_CAP_MQES(c->cap) == 0)
		return -1;
	c->dstrd = NVME_CAP_DSTRD(c->cap);
	if (NVME_REG_DBS + 4u * (4u << c->dstrd) > 2 * NVME_PAGE_SIZE)
		c->mmio = (uint64_t)AuMapMMIO(base, (NVME_REG_DBS + 4u * (4u << c->dstrd) + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE);
	if (!c->mmio)
		return -1;
	c->ready_timeout_ms = (NVME_CAP_TO(c->cap) ? NVME_CAP_TO(c->cap) : 1) * 500;

	uint32_t vs = rd32(c, NVME_REG_VS);
	UARTDebugOut("[nvme%d]: controller at %x, NVMe %d.%d, MQES %d, DSTRD %d, timeout %d ms \r\n",
		(uint64_t)c->index, base, (uint64_t)(vs >> 16), (uint64_t)((vs >> 8) & 0xFF),
		(uint64_t)(NVME_CAP_MQES(c->cap) + 1), (uint64_t)c->dstrd, (uint64_t)c->ready_timeout_ms);

	if (!NVME_CAP_CSS_NVM(c->cap) || NVME_CAP_MPSMIN(c->cap) != 0) {
		UARTDebugOut("[nvme%d]: needs the NVM command set and 4 KiB pages \r\n", (uint64_t)c->index);
		return -1;
	}

	/* disable: the firmware may have left it running on its own queues */
	uint32_t cc = rd32(c, NVME_REG_CC);
	if (cc & NVME_CC_EN)
		wr32(c, NVME_REG_CC, cc & ~NVME_CC_EN);
	if (!wait_ready(c, false))
		return -1;

	c->lock = AuCreateSpinlock(false);
	uint32_t max_depth = NVME_CAP_MQES(c->cap) + 1;
	uint16_t admin_depth = max_depth < NVME_ADMIN_DEPTH ? (uint16_t)max_depth : NVME_ADMIN_DEPTH;
	if (!c->lock)
		return -1;
	c->scratch_phys = AuPmmngrAllocPage(AURORA_PAGE_DMA);
	if (c->scratch_phys == PMM_INVALID_PHYS) {
		AuDeleteSpinlock(c->lock);
		return -1;
	}
	if (!alloc_queue_pair(c, &c->admin, 0, admin_depth)) {
		AuPmmngrReleasePage(c->scratch_phys);
		AuDeleteSpinlock(c->lock);
		return -1;
	}
	c->scratch = (uint8_t*)P2V(c->scratch_phys);

	barrier_dsb();   /* rings must be initialized before enabling the controller */
	wr32(c, NVME_REG_INTMS, 0xFFFFFFFF);
	wr32(c, NVME_REG_AQA, ((uint32_t)(admin_depth - 1) << 16) | (admin_depth - 1));
	wr64(c, NVME_REG_ASQ, c->admin.sq_phys);
	wr64(c, NVME_REG_ACQ, c->admin.cq_phys);
	AuPCIEWrite(device, PCI_COMMAND, command | (1u << 2), bus, dev, func);
	barrier_dsb();

	cc = NVME_CC_CSS_NVM | NVME_CC_MPS(12) | NVME_CC_AMS_RR | NVME_CC_SHN_NONE |
		NVME_CC_IOSQES | NVME_CC_IOCQES;
	wr32(c, NVME_REG_CC, cc);
	wr32(c, NVME_REG_CC, cc | NVME_CC_EN);
	if (!wait_ready(c, true))
		return -1;

	if (!identify_controller(c))
		return -1;
	UARTDebugOut("[nvme%d]: %s (serial %s), %d namespaces, max transfer %d KiB \r\n",
		(uint64_t)c->index, c->model, c->serial, (uint64_t)c->nn, (uint64_t)(c->max_xfer >> 10));

	if (create_io_queues(c))
		return -1;
	return 0;
}

/* ---- I/O path ---- */

/* PRP entries for [va, va + len): prp1 may start mid-page, every further
 * entry is a whole page. More than two pages go through the slot's list */
static void build_prps(NVMeCmdSlot* slot, uint8_t* va, uint32_t len, NVMeSQE* cmd) {
	uint64_t first = V2P((uint64_t)va);
	uint32_t in_first = NVME_PAGE_SIZE - (uint32_t)(first & (NVME_PAGE_SIZE - 1));
	cmd->prp1 = first;
	cmd->prp2 = 0;
	if (len <= in_first)
		return;
	uint8_t* next = va + in_first;
	uint32_t rest = len - in_first;
	uint32_t pages = (rest + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
	if (pages == 1) {
		cmd->prp2 = V2P((uint64_t)next);
		return;
	}
	for (uint32_t i = 0; i < pages; i++)
		slot->prp_list[i] = V2P((uint64_t)(next + (uint64_t)i * NVME_PAGE_SIZE));
	cmd->prp2 = slot->prp_phys;
}

/* lock held: reap every new completion on the I/O queue */
static void reap_locked(NVMeCtrl* c) {
	if (c->dead)
		return;
	if (!controller_ready(c)) {
		stop_locked(c);
		return;
	}
	uint16_t sqid, cid, status;
	bool any = false;
	while (cq_peek(&c->io, &sqid, &cid, &status)) {
		if (sqid != c->io.qid || cid >= c->io.depth - 1 || !c->slots[cid].busy) {
			UARTDebugOut("[nvme%d]: unexpected I/O CQE SQID %d CID %d \r\n",
				(uint64_t)c->index, (uint64_t)sqid, (uint64_t)cid);
			stop_locked(c);
			return;
		}
		cq_advance(&c->io);
		any = true;
		NVMeCmdSlot* s = &c->slots[cid];
		NVMeRequest* r = &c->reqs[s->req];
		s->busy = 0;
		if (r->pending)
			r->pending--;
		if (status && !r->status)
			r->status = status;
	}
	if (any)
		cq_ring(&c->io);
}

/* Validate the entire transfer before a synchronous call can do any I/O.
 * The caller supplies direct-mapped kernel memory, not physical addresses. */
static uint64_t io_length(NVMeNamespace* ns, uint64_t lba, uint32_t count, const uint8_t* buf) {
	if (!ns || !buf || !count || lba >= ns->blocks || count > ns->blocks - lba)
		return 0;
	uint64_t addr = (uint64_t)buf;
	uint64_t len = (uint64_t)count << ns->lba_shift;
	/* PRP1 needs Dword alignment; validate the inclusive end without wrapping. */
	if ((addr & 3u) || len - 1 > UINT64_MAX - addr)
		return 0;
	return len;
}

int NVMeSubmitIO(NVMeNamespace* ns, int write, uint64_t lba, uint32_t count, uint8_t* buf, uint32_t* tag) {
	uint64_t len = io_length(ns, lba, count, buf);
	if (!len || !tag)
		return -1;
	NVMeCtrl* c = ns->ctrl;
	uint32_t pieces = (uint32_t)((len + c->max_xfer - 1) / c->max_xfer);
	const uint32_t slots = c->io.depth - 1;  /* leave one SQ entry empty */
	if (pieces > slots)
		return -1;

	/* the device must see what the CPU wrote, and the CPU must not later
	 * write back stale lines over what the device wrote */
	if (write)
		NVMeCacheClean(buf, len);
	else
		NVMeCacheCleanInvalidate(buf, len);

	uint64_t d = ctrl_lock(c);
	reap_locked(c);
	if (c->dead) {
		ctrl_unlock(c, d);
		return -1;
	}
	int ri = -1;
	for (int i = 0; i < NVME_MAX_REQS; i++)
		if (!c->reqs[i].busy) {
			ri = i;
			break;
		}
	uint32_t free_slots = 0;
	for (uint32_t i = 0; i < slots; i++)
		if (!c->slots[i].busy)
			free_slots++;
	if (ri < 0 || free_slots < pieces) {
		ctrl_unlock(c, d);
		return VDISK_IO_BUSY;
	}

	NVMeRequest* r = &c->reqs[ri];
	r->busy = 1;
	r->write = (uint8_t)write;
	r->pending = (uint16_t)pieces;
	r->status = 0;
	r->buf = buf;
	r->len = len;
	r->start = counter_now();

	uint32_t blocks_per = c->max_xfer >> ns->lba_shift;
	uint32_t si = 0;
	for (uint32_t p = 0; p < pieces; p++) {
		while (c->slots[si].busy)
			si++;
		NVMeCmdSlot* s = &c->slots[si];
		s->busy = 1;
		s->req = (uint8_t)ri;

		uint32_t n = count - p * blocks_per;
		if (n > blocks_per)
			n = blocks_per;
		uint64_t slba = lba + (uint64_t)p * blocks_per;
		NVMeSQE cmd;
		memset(&cmd, 0, sizeof(cmd));
		cmd.cdw0 = (write ? NVME_CMD_WRITE : NVME_CMD_READ) | ((uint32_t)si << 16);
		cmd.nsid = ns->nsid;
		build_prps(s, buf + ((uint64_t)p * blocks_per << ns->lba_shift), n << ns->lba_shift, &cmd);
		cmd.cdw10 = (uint32_t)slba;
		cmd.cdw11 = (uint32_t)(slba >> 32);
		cmd.cdw12 = n - 1;
		sq_push(&c->io, &cmd);
		si++;
	}
	sq_ring(&c->io);
	ctrl_unlock(c, d);
	*tag = (uint32_t)ri;
	return 0;
}

int NVMePollIO(NVMeCtrl* c, uint32_t tag) {
	if (tag >= NVME_MAX_REQS)
		return -1;
	uint64_t d = ctrl_lock(c);
	NVMeRequest* r = &c->reqs[tag];
	if (!r->busy) {
		ctrl_unlock(c, d);
		return -1;
	}
	reap_locked(c);
	if (r->pending && !c->dead && counter_now() - r->start >= ms_to_ticks(NVME_IO_TIMEOUT_MS)) {
		UARTDebugOut("[nvme%d]: I/O timed out; disabling controller \r\n", (uint64_t)c->index);
		stop_locked(c);
	}
	check_stopped_locked(c);
	if (r->pending && (c->dead == NVME_LIVE || c->dead == NVME_STOPPING)) {
		ctrl_unlock(c, d);
		return 0;
	}
	/* A reset aborts unmatched commands. Never recycle their command slots
	 * or perform post-DMA cache maintenance if shutdown was unconfirmed. */
	int status = r->pending ? -1 : r->status;
	bool invalidate = !r->write && (!r->pending || c->dead == NVME_DMA_STOPPED);
	uint8_t* buf = r->buf;
	uint64_t len = r->len;
	r->busy = 0;
	ctrl_unlock(c, d);

	/* drop lines speculatively fetched while the device was writing */
	if (invalidate)
		NVMeCacheCleanInvalidate(buf, len);
	if (status) {
		if (status > 0)
			UARTDebugOut("[nvme%d]: I/O failed, status %x \r\n", (uint64_t)c->index, (uint64_t)status);
		return -1;
	}
	return 1;
}

/* synchronous read/write in pieces the queue can always take */
int NVMeSyncIO(NVMeNamespace* ns, int write, uint64_t lba, uint32_t count, uint8_t* buf) {
	uint64_t len = io_length(ns, lba, count, buf);
	if (!len || len > INT32_MAX)
		return -1;
	NVMeCtrl* c = ns->ctrl;
	uint32_t slots = c->io.depth - 1;
	uint32_t seg = (c->max_xfer >> ns->lba_shift) * (slots < 4 ? slots : 4);
	uint32_t done = 0;
	while (done < count) {
		uint32_t n = count - done < seg ? count - done : seg;
		uint32_t tag;
		int r;
		uint64_t start = counter_now();
		uint64_t timeout = ms_to_ticks(NVME_IO_TIMEOUT_MS);
		while ((r = NVMeSubmitIO(ns, write, lba + done, n, buf + ((uint64_t)done << ns->lba_shift), &tag)) == VDISK_IO_BUSY) {
			/* someone else's requests hold the queue: let them drain */
			if (counter_now() - start >= timeout)
				return -1;
			cpu_relax();
		}
		if (r < 0)
			return -1;
		while ((r = NVMePollIO(c, tag)) == 0)
			cpu_relax();
		if (r < 0)
			return -1;
		done += n;
	}
	return 0;
}

int NVMeFlush(NVMeNamespace* ns) {
	NVMeCtrl* c = ns->ctrl;
	/* a flush is a request with one command and no data */
	uint64_t d = ctrl_lock(c);
	reap_locked(c);
	if (c->dead) {
		ctrl_unlock(c, d);
		return -1;
	}
	int ri = -1, si = -1;
	for (int i = 0; i < NVME_MAX_REQS && ri < 0; i++)
		if (!c->reqs[i].busy)
			ri = i;
	for (int i = 0; i < c->io.depth - 1 && si < 0; i++)
		if (!c->slots[i].busy)
			si = i;
	if (ri < 0 || si < 0) {
		ctrl_unlock(c, d);
		return -1;
	}
	NVMeRequest* r = &c->reqs[ri];
	memset(r, 0, sizeof(*r));
	r->busy = 1;
	r->write = 1;
	r->pending = 1;
	r->start = counter_now();
	c->slots[si].busy = 1;
	c->slots[si].req = (uint8_t)ri;
	NVMeSQE cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_CMD_FLUSH | ((uint32_t)si << 16);
	cmd.nsid = ns->nsid;
	sq_push(&c->io, &cmd);
	sq_ring(&c->io);
	ctrl_unlock(c, d);
	int rr;
	while ((rr = NVMePollIO(c, (uint32_t)ri)) == 0)
		cpu_relax();
	return rr < 0 ? -1 : 0;
}

/* ---- driver entry ---- */

AU_EXTERN AU_EXPORT int AuDriverUnload() {
	/* The shutdown path also invokes this hook. Start disabling the
	 * controllers without releasing any rings or registered callbacks. */
	for (int i = 0; i < s_ctrl_count; i++) {
		NVMeCtrl* c = &s_ctrl[i];
		uint64_t d = ctrl_lock(c);
		stop_locked(c);
		ctrl_unlock(c, d);
	}
	/* Vdisks still reference this image; there is no unregister/teardown path. */
	return -1;
}

AU_EXTERN AU_EXPORT int AuDriverMain(AuDriver* drv) {
	if (s_ctrl_count >= NVME_MAX_CTRL) {
		UARTDebugOut("[nvme]: controller limit reached, device ignored \r\n");
		return 0;
	}
	NVMeCtrl* c = &s_ctrl[s_ctrl_count];
	memset(c, 0, sizeof(*c));
	c->index = s_ctrl_count;

	if (controller_init(c, drv)) {
		UARTDebugOut("[nvme%d]: initialisation failed \r\n", (uint64_t)c->index);
		return -1;
	}
	s_ctrl_count++;
	NVMeScanNamespaces(c);
	return 0;
}
