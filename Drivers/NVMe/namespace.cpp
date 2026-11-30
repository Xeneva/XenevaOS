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
 * Namespace discovery and the vdisk interface. Each active namespace with a
 * 512 B .. 4 KiB data block and no interleaved metadata becomes a vdisk with
 * synchronous Read/Write/Flush plus the asynchronous SubmitRead/PollIO pair.
 */

#include <aurora.h>
#include <aucon.h>
#include <Drivers/uart.h>
#include <string.h>
#include <stdio.h>
#include <Fs/vdisk.h>
#include "nvme.h"
#include "namespace.h"

/* ---- vdisk callbacks: count is in blocks, return bytes (> 0) on success ---- */

static int ns_read(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	NVMeNamespace* ns = (NVMeNamespace*)disk->data;
	if (!ns || NVMeSyncIO(ns, 0, lba, count, (uint8_t*)buffer))
		return -1;
	return (int)((uint64_t)count << ns->lba_shift);
}

static int ns_write(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	NVMeNamespace* ns = (NVMeNamespace*)disk->data;
	if (!ns || NVMeSyncIO(ns, 1, lba, count, (uint8_t*)buffer))
		return -1;
	return (int)((uint64_t)count << ns->lba_shift);
}

static int ns_flush(AuVDisk* disk) {
	NVMeNamespace* ns = (NVMeNamespace*)disk->data;
	return ns ? NVMeFlush(ns) : -1;
}

static int ns_submit_read(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer, uint32_t* tag) {
	NVMeNamespace* ns = (NVMeNamespace*)disk->data;
	return ns ? NVMeSubmitIO(ns, 0, lba, count, (uint8_t*)buffer, tag) : -1;
}

static int ns_poll(AuVDisk* disk, uint32_t tag) {
	NVMeNamespace* ns = (NVMeNamespace*)disk->data;
	return ns ? NVMePollIO(ns->ctrl, tag) : -1;
}

/* ---- discovery ---- */

static int identify_ns(NVMeCtrl* c, uint32_t nsid, uint64_t* blocks, uint32_t* lba_shift) {
	NVMeSQE cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_IDENTIFY;
	cmd.nsid = nsid;
	cmd.prp1 = c->scratch_phys;
	cmd.cdw10 = NVME_ID_CNS_NS;
	NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);
	if (NVMeAdminCommand(c, &cmd, NULL))
		return -1;
	NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);

	const uint8_t* id = c->scratch;
	uint64_t nsze = *(const uint64_t*)(id + NVME_IDNS_NSZE);
	uint8_t flbas = id[NVME_IDNS_FLBAS];
	/* format index: bits 3:0, plus bits 6:5 as the high part (NVMe 2.0) */
	uint32_t fmt = (flbas & 0xF) | ((uint32_t)((flbas >> 5) & 3) << 4);
	if (fmt >= 64 || NVME_IDNS_LBAF + 4 * fmt + 4 > NVME_PAGE_SIZE)
		return -1;
	uint32_t lbaf = *(const uint32_t*)(id + NVME_IDNS_LBAF + 4 * fmt);
	uint32_t ms = lbaf & 0xFFFF;
	uint32_t lbads = (lbaf >> 16) & 0xFF;
	if (!nsze)
		return -1;
	if (lbads < 9 || lbads > 12 || ms) {
		UARTDebugOut("[nvme%d]: namespace %d: unsupported format (block 2^%d, metadata %d) \r\n",
			(uint64_t)c->index, (uint64_t)nsid, (uint64_t)lbads, (uint64_t)ms);
		return -1;
	}
	*blocks = nsze;
	*lba_shift = lbads;
	return 0;
}

static void register_ns(NVMeCtrl* c, NVMeNamespace* ns) {
	AuVDisk* d = AuCreateVDisk();
	if (!d)
		return;
	/* "nvme<controller>n<namespace>", as on Linux */
	strcpy(d->diskname, "nvme");
	sztoa((size_t)c->index, d->diskname + strlen(d->diskname), 10);
	strcpy(d->diskname + strlen(d->diskname), "n");
	sztoa((size_t)ns->nsid, d->diskname + strlen(d->diskname), 10);
	/* serialNumber has no room for a terminator past 19 characters */
	for (int i = 0; i < 19 && c->serial[i]; i++)
		d->serialNumber[i] = c->serial[i];
	d->data = ns;
	d->max_blocks = ns->blocks;
	d->blockSize = 1ULL << ns->lba_shift;
	d->Read = ns_read;
	d->Write = ns_write;
	d->Flush = ns_flush;
	d->SubmitRead = ns_submit_read;
	d->PollIO = ns_poll;
	ns->vdisk = d;
	AuVDiskCreateStorageFile(d->diskPath);
	AuVDiskRegister(d);
	UARTDebugOut("[nvme%d]: %s: %d MiB, %d byte blocks at %s \r\n", (uint64_t)c->index, d->diskname,
		(ns->blocks << ns->lba_shift) >> 20, (uint64_t)(1u << ns->lba_shift), d->diskPath);
}

int NVMeScanNamespaces(NVMeCtrl* c) {
	/* the active namespace list: ascending ids, zero terminated */
	NVMeSQE cmd;
	memset(&cmd, 0, sizeof(cmd));
	cmd.cdw0 = NVME_ADMIN_IDENTIFY;
	cmd.prp1 = c->scratch_phys;
	cmd.cdw10 = NVME_ID_CNS_NS_ACTIVE;
	NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);
	if (NVMeAdminCommand(c, &cmd, NULL))
		return -1;
	NVMeCacheCleanInvalidate(c->scratch, NVME_PAGE_SIZE);

	uint32_t ids[NVME_MAX_NS];
	int n = 0;
	const uint32_t* list = (const uint32_t*)c->scratch;
	for (int i = 0; i < 1024 && list[i] && n < NVME_MAX_NS; i++)
		ids[n++] = list[i];

	for (int i = 0; i < n; i++) {
		NVMeNamespace* ns = &c->ns[c->ns_count];
		if (identify_ns(c, ids[i], &ns->blocks, &ns->lba_shift))
			continue;
		ns->ctrl = c;
		ns->nsid = ids[i];
		c->ns_count++;
		register_ns(c, ns);
	}
	if (!c->ns_count)
		UARTDebugOut("[nvme%d]: no usable namespace \r\n", (uint64_t)c->index);
	return c->ns_count;
}
