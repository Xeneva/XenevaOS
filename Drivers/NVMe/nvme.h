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

#ifndef __NVME_H__
#define __NVME_H__

/*
 * NVMe host driver for AArch64 (PCIe, NVM command set).
 *
 * Polled operation: completion queues are created without interrupts and
 * reaped by whoever waits on them, so I/O never needs an IRQ on the core
 * that issued it (the LLM loader runs on an isolated core). One admin
 * queue pair plus one I/O queue pair per controller; several commands may
 * be in flight on the I/O queue at once.
 *
 * Register and structure layouts follow the NVM Express Base
 * Specification 2.0 (cross-checked with Linux include/linux/nvme.h).
 */

#include <stdint.h>
#include <aurora.h>
#include <Fs/vdisk.h>
#include <Sync/spinlock.h>

/* ---- controller registers (BAR0) ---- */
#define NVME_REG_CAP    0x00   /* capabilities, 64 bit */
#define NVME_REG_VS     0x08   /* version */
#define NVME_REG_INTMS  0x0C   /* interrupt mask set */
#define NVME_REG_INTMC  0x10   /* interrupt mask clear */
#define NVME_REG_CC     0x14   /* controller configuration */
#define NVME_REG_CSTS   0x1C   /* controller status */
#define NVME_REG_AQA    0x24   /* admin queue attributes */
#define NVME_REG_ASQ    0x28   /* admin submission queue base, 64 bit */
#define NVME_REG_ACQ    0x30   /* admin completion queue base, 64 bit */
#define NVME_REG_DBS    0x1000 /* doorbells */

#define NVME_CAP_MQES(c)    ((uint32_t)((c) & 0xFFFF))        /* max queue entries - 1 */
#define NVME_CAP_TO(c)      ((uint32_t)(((c) >> 24) & 0xFF))  /* ready timeout, 500 ms units */
#define NVME_CAP_DSTRD(c)   ((uint32_t)(((c) >> 32) & 0xF))   /* doorbell stride, 4 << n bytes */
#define NVME_CAP_CSS_NVM(c) ((((c) >> 37) & 1) != 0)
#define NVME_CAP_MPSMIN(c)  ((uint32_t)(((c) >> 48) & 0xF))

#define NVME_CC_EN          (1u << 0)
#define NVME_CC_CSS_NVM     (0u << 4)
#define NVME_CC_MPS(shift)  ((uint32_t)((shift) - 12) << 7)
#define NVME_CC_AMS_RR      (0u << 11)
#define NVME_CC_SHN_NONE    (0u << 14)
#define NVME_CC_IOSQES      (6u << 16)   /* 64 byte submission entries */
#define NVME_CC_IOCQES      (4u << 20)   /* 16 byte completion entries */

#define NVME_CSTS_RDY       (1u << 0)
#define NVME_CSTS_CFS       (1u << 1)

/* ---- commands ---- */
enum {
	NVME_ADMIN_DELETE_SQ = 0x00,
	NVME_ADMIN_CREATE_SQ = 0x01,
	NVME_ADMIN_DELETE_CQ = 0x04,
	NVME_ADMIN_CREATE_CQ = 0x05,
	NVME_ADMIN_IDENTIFY = 0x06,
	NVME_ADMIN_SET_FEATURES = 0x09,
};

enum {
	NVME_CMD_FLUSH = 0x00,
	NVME_CMD_WRITE = 0x01,
	NVME_CMD_READ = 0x02,
};

#define NVME_ID_CNS_NS          0x00
#define NVME_ID_CNS_CTRL        0x01
#define NVME_ID_CNS_NS_ACTIVE   0x02
#define NVME_FEAT_NUM_QUEUES    0x07

/* submission queue entry (64 bytes) */
typedef struct _nvme_sqe_ {
	uint32_t cdw0;      /* opcode [7:0], fuse [9:8], psdt [15:14], cid [31:16] */
	uint32_t nsid;
	uint32_t cdw2;
	uint32_t cdw3;
	uint64_t mptr;
	uint64_t prp1;
	uint64_t prp2;
	uint32_t cdw10;
	uint32_t cdw11;
	uint32_t cdw12;
	uint32_t cdw13;
	uint32_t cdw14;
	uint32_t cdw15;
} NVMeSQE;

/* completion queue entry (16 bytes) */
typedef struct _nvme_cqe_ {
	uint32_t result;
	uint32_t rsvd;
	uint32_t sq_info;       /* SQ head [15:0], SQID [31:16] */
	uint32_t status_cid;    /* CID [15:0], phase [16], status [31:17] */
} NVMeCQE;

static_assert(sizeof(NVMeSQE) == 64, "NVMe SQE layout");
static_assert(sizeof(NVMeCQE) == 16, "NVMe CQE layout");

/* identify controller / namespace offsets used here */
#define NVME_IDC_SN       4      /* serial number, 20 ASCII bytes */
#define NVME_IDC_MN       24     /* model number, 40 ASCII bytes */
#define NVME_IDC_MDTS     77     /* max data transfer, 2^n min pages */
#define NVME_IDC_NN       516    /* number of namespaces */
#define NVME_IDNS_NSZE    0      /* namespace size in blocks, 64 bit */
#define NVME_IDNS_NCAP    8      /* namespace capacity in blocks, 64 bit */
#define NVME_IDNS_NLBAF   25     /* highest supported LBA format index */
#define NVME_IDNS_FLBAS   26     /* formatted LBA size index */
#define NVME_IDNS_DPS     29     /* enabled protection information type */
#define NVME_IDNS_LBAF    128    /* LBA format table, 32 bit entries */

/* ---- driver limits ---- */
#define NVME_MAX_CTRL       2
#define NVME_MAX_NS         4
#define NVME_ADMIN_DEPTH    32
#define NVME_IO_DEPTH       64
#define NVME_IO_SLOTS       (NVME_IO_DEPTH - 1)   /* commands in flight */
#define NVME_MAX_REQS       16                     /* SubmitRead requests in flight */
#define NVME_MAX_XFER       (128u * 1024u)         /* per command, MDTS may lower it */
#define NVME_PRP_SLOT_BYTES 512                    /* PRP list room per command */
#define NVME_IO_TIMEOUT_MS  5000
#define NVME_PAGE_SIZE      4096u

typedef struct _nvme_queue_ {
	uint16_t qid;
	uint16_t depth;
	volatile NVMeSQE* sq;   /* uncached mapping */
	volatile NVMeCQE* cq;   /* uncached mapping */
	uint64_t sq_phys;
	uint64_t cq_phys;
	volatile uint32_t* sq_db;
	volatile uint32_t* cq_db;
	uint16_t sq_tail;
	uint16_t cq_head;
	uint8_t phase;
} NVMeQueue;

/* one command in flight on the I/O queue; cid == slot index */
typedef struct _nvme_cmd_slot_ {
	uint8_t busy;
	uint8_t req;
	volatile uint64_t* prp_list;
	uint64_t prp_phys;
} NVMeCmdSlot;

/* one read/write request: may span several commands (MDTS split) */
typedef struct _nvme_request_ {
	uint8_t busy;
	uint8_t write;
	uint16_t pending;    /* commands not completed yet */
	int status;          /* 0, or the first failing completion status */
	uint8_t* buf;
	uint64_t len;
	uint64_t start;      /* counter ticks at submit, for the timeout */
} NVMeRequest;

struct _nvme_ctrl_;

typedef struct _nvme_ns_ {
	struct _nvme_ctrl_* ctrl;
	uint32_t nsid;
	uint32_t lba_shift;
	uint64_t blocks;
	AuVDisk* vdisk;
} NVMeNamespace;

typedef struct _nvme_ctrl_ {
	int index;
	uint64_t mmio;
	uint64_t cap;
	uint32_t dstrd;
	uint32_t ready_timeout_ms;
	uint32_t max_xfer;
	uint32_t nn;
	uint8_t dead;
	uint64_t stop_started;   /* counter ticks when CC.EN was cleared */
	char model[41];
	char serial[21];
	NVMeQueue admin;
	NVMeQueue io;
	uint16_t admin_cid;
	NVMeCmdSlot slots[NVME_IO_SLOTS];
	NVMeRequest reqs[NVME_MAX_REQS];
	Spinlock* lock;
	uint8_t* scratch;        /* one page for identify data (cacheable) */
	uint64_t scratch_phys;
	NVMeNamespace ns[NVME_MAX_NS];
	int ns_count;
} NVMeCtrl;

/* nvme.cpp */
/* Identify into c->scratch: 0 on success, positive NVMe status on a
 * matched command error, negative if the controller cannot be used. */
extern int NVMeIdentify(NVMeCtrl* c, uint32_t cns, uint32_t nsid);
extern int NVMeSubmitIO(NVMeNamespace* ns, int write, uint64_t lba, uint32_t count,
	uint8_t* buf, uint32_t* tag);
extern int NVMePollIO(NVMeCtrl* c, uint32_t tag);
extern int NVMeSyncIO(NVMeNamespace* ns, int write, uint64_t lba, uint32_t count, uint8_t* buf);
extern int NVMeFlush(NVMeNamespace* ns);

#endif
