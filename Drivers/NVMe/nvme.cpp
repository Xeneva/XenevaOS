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

static NVMeCtrl s_ctrl[NVME_MAX_CTRL];
static int s_ctrl_count;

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

static inline uint64_t ms_to_ticks(uint64_t ms) { return counter_freq() / 1000 * ms; }

void NVMeCacheClean(const void* p, uint64_t len) {
	(void)p;
	(void)len;
	barrier_dsb();
}

void NVMeCacheCleanInvalidate(const void* p, uint64_t len) {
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

static inline uint64_t ms_to_ticks(uint64_t ms) { return counter_freq() / 1000 * ms; }

static inline uint32_t dcache_line(void) {
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return 4u << ((ctr >> 16) & 0xF);
}

void NVMeCacheClean(const void* p, uint64_t len) {
	uint64_t line = dcache_line();
	uint64_t a = (uint64_t)p & ~(line - 1), end = (uint64_t)p + len;
	for (; a < end; a += line)
		__asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
	barrier_dsb();
}

void NVMeCacheCleanInvalidate(const void* p, uint64_t len) {
	uint64_t line = dcache_line();
	uint64_t a = (uint64_t)p & ~(line - 1), end = (uint64_t)p + len;
	for (; a < end; a += line)
		__asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
	barrier_dsb();
}
#endif

static inline uint64_t ctrl_lock(NVMeCtrl* c) { return AuAcquireSpinlockIrqSave(c->lock); }
static inline void ctrl_unlock(NVMeCtrl* c, uint64_t d) { AuReleaseSpinlockIrqRestore(c->lock, d); }

/* one uncached page for a queue, zeroed */
static bool alloc_queue_page(uint64_t* phys, void** virt) {
	uint64_t p = AuPmmngrAllocPage(AURORA_PAGE_DMA);
	if (p == PMM_INVALID_PHYS)
		return false;
	volatile uint64_t* v = (volatile uint64_t*)AuMapMMIO(p, 1);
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

/* next completion if its phase says it is new: cid in *cid, status (phase
 * bit stripped) in *status */
static bool cq_peek(NVMeQueue* q, uint16_t* cid, uint16_t* status, uint32_t* result) {
	volatile uint32_t* e = (volatile uint32_t*)&q->cq[q->cq_head];
	uint32_t dw3 = e[3];
	if ((dw3 >> 16 & 1) != q->phase)
		return false;
	barrier_dmb();
	*cid = (uint16_t)dw3;
	*status = (uint16_t)(dw3 >> 17);
	if (result)
		*result = e[0];
	if (++q->cq_head == q->depth) {
		q->cq_head = 0;
		q->phase ^= 1;
	}
	return true;
}

static inline void cq_ring(NVMeQueue* q) { *q->cq_db = q->cq_head; }

static bool wait_ready(NVMeCtrl* c, bool ready) {
	uint64_t deadline = counter_now() + ms_to_ticks(c->ready_timeout_ms);
	for (;;) {
		uint32_t csts = rd32(c, NVME_REG_CSTS);
		if (csts == 0xFFFFFFFF)
			return false;   /* device gone */
		if (((csts & NVME_CSTS_RDY) != 0) == ready)
			return true;
		if (counter_now() > deadline) {
			UARTDebugOut("[nvme%d]: not %s, CSTS=%x \r\n", (uint64_t)c->index,
				ready ? "ready" : "disabled", (uint64_t)csts);
			return false;
		}
		cpu_relax();
	}
}

/* ---- admin queue (bring-up only, one command at a time) ---- */

int NVMeAdminCommand(NVMeCtrl* c, NVMeSQE* cmd, uint32_t* result) {
	uint64_t d = ctrl_lock(c);
	uint16_t cid = c->admin_cid++;
	cmd->cdw0 = (cmd->cdw0 & 0xFFFF) | ((uint32_t)cid << 16);
	sq_push(&c->admin, cmd);
	sq_ring(&c->admin);

	uint64_t deadline = counter_now() + ms_to_ticks(NVME_IO_TIMEOUT_MS);
	int r = -1;
	for (;;) {
		uint16_t got, status;
		if (cq_peek(&c->admin, &got, &status, result)) {
			cq_ring(&c->admin);
			if (got != cid)
				continue;   /* stale entry from a timed out command */
			r = status ? -(int)status : 0;
			break;
		}
		if (counter_now() > deadline) {
			UARTDebugOut("[nvme%d]: admin opcode %x timed out \r\n", (uint64_t)c->index,
				(uint64_t)(cmd->cdw0 & 0xFF));
			c->dead = 1;
			break;
		}
		cpu_relax();
	}
	ctrl_unlock(c, d);
	if (r > 0 || r < -1)
		UARTDebugOut("[nvme%d]: admin opcode %x failed, status %x \r\n", (uint64_t)c->index,
			(uint64_t)(cmd->cdw0 & 0xFF), (uint64_t)(-r));
	return r;
}

static bool identify_controller(NVMeCtrl* c) {
	NVMeSQE cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_IDENTIFY;
	cmd.prp1 = c->scratch_phys;
	cmd.cdw10 = NVME_ID_CNS_CTRL;
	NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);
	if (NVMeAdminCommand(c, &cmd, NULL))
		return false;
	NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);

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
	if (mdts) {
		uint64_t lim = (uint64_t)NVME_PAGE_SIZE << NVME_CAP_MPSMIN(c->cap) << mdts;
		if (lim < c->max_xfer)
			c->max_xfer = (uint32_t)lim;
	}
	return true;
}

static int create_io_queues(NVMeCtrl* c) {
	NVMeSQE cmd;
	uint32_t res = 0;

	/* one submission and one completion queue (0's based counts) */
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_SET_FEATURES;
	cmd.cdw10 = NVME_FEAT_NUM_QUEUES;
	cmd.cdw11 = 0;
	if (NVMeAdminCommand(c, &cmd, &res))
		return -1;

	uint16_t depth = NVME_IO_DEPTH;
	if (depth > NVME_CAP_MQES(c->cap) + 1)
		depth = (uint16_t)(NVME_CAP_MQES(c->cap) + 1);

	uint64_t sq_phys, cq_phys;
	void *sq, *cq;
	if (!alloc_queue_page(&sq_phys, &sq) || !alloc_queue_page(&cq_phys, &cq))
		return -1;
	queue_init(c, &c->io, 1, depth, sq_phys, sq, cq_phys, cq);

	/* completion queue first: physically contiguous, polled (IEN = 0) */
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_CREATE_CQ;
	cmd.prp1 = cq_phys;
	cmd.cdw10 = ((uint32_t)(depth - 1) << 16) | 1;
	cmd.cdw11 = 1;
	if (NVMeAdminCommand(c, &cmd, NULL))
		return -1;

	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_CREATE_SQ;
	cmd.prp1 = sq_phys;
	cmd.cdw10 = ((uint32_t)(depth - 1) << 16) | 1;
	cmd.cdw11 = (1u << 16) | 1;   /* CQ 1, physically contiguous */
	if (NVMeAdminCommand(c, &cmd, NULL))
		return -1;

	/* PRP list room for every command slot */
	uint32_t pages = (NVME_IO_SLOTS * NVME_PRP_SLOT_BYTES + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
	uint64_t prp_phys = AuPmmngrAllocPages(pages, 1, 0, AURORA_PAGE_DMA);
	if (prp_phys == PMM_INVALID_PHYS)
		return -1;
	uint8_t* prp = (uint8_t*)AuMapMMIO(prp_phys, pages);
	for (uint32_t i = 0; i < NVME_IO_SLOTS; i++) {
		c->slots[i].busy = 0;
		c->slots[i].prp_list = (volatile uint64_t*)(prp + i * NVME_PRP_SLOT_BYTES);
		c->slots[i].prp_phys = prp_phys + (uint64_t)i * NVME_PRP_SLOT_BYTES;
	}
	return 0;
}

static int controller_init(NVMeCtrl* c, AuDriver* drv) {
	uint64_t device = drv->device;
	int bus = drv->bus, dev = drv->dev, func = drv->func;

	/* memory space + bus master on, legacy INTx off: completions are polled */
	uint32_t command = AuPCIERead(device, PCI_COMMAND, bus, dev, func);
	command |= (1u << 1) | (1u << 2) | (1u << 10);
	AuPCIEWrite(device, PCI_COMMAND, command, bus, dev, func);

	uint32_t bar0 = AuPCIERead(device, PCI_BAR0, bus, dev, func);
	uint64_t base = bar0 & ~0xFULL;
	if (((bar0 >> 1) & 3) == 2)   /* 64 bit memory BAR */
		base |= (uint64_t)AuPCIERead(device, PCI_BAR1, bus, dev, func) << 32;
	if (!base) {
		UARTDebugOut("[nvme%d]: BAR0 not assigned \r\n", (uint64_t)c->index);
		return -1;
	}

	/* registers + the doorbells of queues 0 and 1 */
	c->mmio = (uint64_t)AuMapMMIO(base, 2);
	c->cap = rd64(c, NVME_REG_CAP);
	c->dstrd = NVME_CAP_DSTRD(c->cap);
	if (NVME_REG_DBS + 4u * (4u << c->dstrd) > 2 * NVME_PAGE_SIZE)
		c->mmio = (uint64_t)AuMapMMIO(base, (NVME_REG_DBS + 4u * (4u << c->dstrd) + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE);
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
	uint64_t asq_phys, acq_phys;
	void *asq, *acq;
	if (!c->lock || !alloc_queue_page(&asq_phys, &asq) || !alloc_queue_page(&acq_phys, &acq))
		return -1;
	queue_init(c, &c->admin, 0, NVME_ADMIN_DEPTH, asq_phys, asq, acq_phys, acq);

	c->scratch_phys = AuPmmngrAllocPage(AURORA_PAGE_DMA);
	if (c->scratch_phys == PMM_INVALID_PHYS)
		return -1;
	c->scratch = (uint8_t*)P2V(c->scratch_phys);

	wr32(c, NVME_REG_INTMS, 0xFFFFFFFF);
	wr32(c, NVME_REG_AQA, ((uint32_t)(NVME_ADMIN_DEPTH - 1) << 16) | (NVME_ADMIN_DEPTH - 1));
	wr64(c, NVME_REG_ASQ, asq_phys);
	wr64(c, NVME_REG_ACQ, acq_phys);

	cc = NVME_CC_CSS_NVM | NVME_CC_MPS(12) | NVME_CC_AMS_RR | NVME_CC_SHN_NONE |
		NVME_CC_IOSQES | NVME_CC_IOCQES;
	wr32(c, NVME_REG_CC, cc);
	wr32(c, NVME_REG_CC, cc | NVME_CC_EN);
	if (!wait_ready(c, true))
		return -1;
	if (rd32(c, NVME_REG_CSTS) & NVME_CSTS_CFS) {
		UARTDebugOut("[nvme%d]: controller fatal status after enable \r\n", (uint64_t)c->index);
		return -1;
	}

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
	uint16_t cid, status;
	bool any = false;
	while (cq_peek(&c->io, &cid, &status, NULL)) {
		any = true;
		if (cid >= NVME_IO_SLOTS || !c->slots[cid].busy)
			continue;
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

int NVMeSubmitIO(NVMeNamespace* ns, int write, uint64_t lba, uint32_t count, uint8_t* buf, uint32_t* tag) {
	NVMeCtrl* c = ns->ctrl;
	if (c->dead || !count || lba + count > ns->blocks || lba + count < lba)
		return -1;
	uint64_t len = (uint64_t)count << ns->lba_shift;
	uint32_t pieces = (uint32_t)((len + c->max_xfer - 1) / c->max_xfer);
	if (pieces > NVME_IO_SLOTS)
		return -1;

	/* the device must see what the CPU wrote, and the CPU must not later
	 * write back stale lines over what the device wrote */
	if (write)
		NVMeCacheClean(buf, len);
	else
		NVMeCacheCleanInvalidate(buf, len);

	uint64_t d = ctrl_lock(c);
	reap_locked(c);
	int ri = -1;
	for (int i = 0; i < NVME_MAX_REQS; i++)
		if (!c->reqs[i].busy) {
			ri = i;
			break;
		}
	uint32_t free_slots = 0;
	for (int i = 0; i < NVME_IO_SLOTS; i++)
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
	if (r->pending) {
		bool expired = counter_now() - r->start > ms_to_ticks(NVME_IO_TIMEOUT_MS);
		if (expired) {
			/* no abort support: the slots stay claimed, so the queue can
			 * never reuse a CID the device may still complete */
			c->dead = 1;
			r->busy = 0;
		}
		ctrl_unlock(c, d);
		if (expired) {
			UARTDebugOut("[nvme%d]: I/O timed out, controller disabled \r\n", (uint64_t)c->index);
			return -1;
		}
		return 0;
	}
	int status = r->status;
	uint8_t* buf = r->buf;
	uint64_t len = r->len;
	uint8_t write = r->write;
	r->busy = 0;
	ctrl_unlock(c, d);

	/* drop lines speculatively fetched while the device was writing */
	if (!write)
		NVMeCacheCleanInvalidate(buf, len);
	if (status) {
		UARTDebugOut("[nvme%d]: I/O failed, status %x \r\n", (uint64_t)c->index, (uint64_t)status);
		return -1;
	}
	return 1;
}

/* synchronous read/write in pieces the queue can always take */
int NVMeSyncIO(NVMeNamespace* ns, int write, uint64_t lba, uint32_t count, uint8_t* buf) {
	NVMeCtrl* c = ns->ctrl;
	uint32_t seg = (c->max_xfer >> ns->lba_shift) * 4;
	uint32_t done = 0;
	while (done < count) {
		uint32_t n = count - done < seg ? count - done : seg;
		uint32_t tag;
		int r;
		uint64_t deadline = counter_now() + ms_to_ticks(NVME_IO_TIMEOUT_MS);
		while ((r = NVMeSubmitIO(ns, write, lba + done, n, buf + ((uint64_t)done << ns->lba_shift), &tag)) == VDISK_IO_BUSY) {
			/* someone else's requests hold the queue: let them drain */
			if (counter_now() > deadline)
				return -1;
			uint64_t d = ctrl_lock(c);
			reap_locked(c);
			ctrl_unlock(c, d);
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
	if (c->dead)
		return -1;
	/* a flush is a request with one command and no data */
	uint64_t d = ctrl_lock(c);
	reap_locked(c);
	int ri = -1, si = -1;
	for (int i = 0; i < NVME_MAX_REQS && ri < 0; i++)
		if (!c->reqs[i].busy)
			ri = i;
	for (int i = 0; i < NVME_IO_SLOTS && si < 0; i++)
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
	/* hand the controllers back disabled */
	for (int i = 0; i < s_ctrl_count; i++)
		if (s_ctrl[i].mmio)
			wr32(&s_ctrl[i], NVME_REG_CC, rd32(&s_ctrl[i], NVME_REG_CC) & ~NVME_CC_EN);
	return 0;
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
		c->dead = 1;
		return -1;
	}
	s_ctrl_count++;
	NVMeScanNamespaces(c);
	return 0;
}
