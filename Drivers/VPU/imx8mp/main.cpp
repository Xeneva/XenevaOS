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

/** 
 * vpu.dll -- the i.MX8M Plus video decoders (Hantro G1 at 0x38300000,
 * G2 at 0x38310000), /dev/vpu.
 *
 * Bring-up (ROadmap):
 *   1. the kernel powered VPUMIX and both decoders (board code); without
 *      that their registers would hang the bus, so the power domains are
 *      asked first
 *   2. identification (the ID registers), the G1's interrupt (GIC SPI 7)
 *   3. the G1 decodes a built-in 64x64 H.264 clip (High profile, CABAC,
 *      8x8 transform; I, P, B, P) and every picture is compared with
 *      ffmpeg's decode of it: VPU_CAP_H264 only when all match
 *
 * Buffers: physically contiguous (no IOMMU), at least two pages (a single
 * page allocation is one the process teardown would free as its own),
 * mapped write-back into the caller's address space at its mmap cursor
 * and named by a handle. They go with VPU_IOC_FREE, when the process
 * closes its last /dev/vpu descriptor, or -- when it died without
 * closing -- once the process is gone.
 */

#include <aurora.h>
#include <Drivers/uart.h>
#include <Drivers/res.h>
#include <Drivers/core.h>
#include <Cred/group.h>
#include <Fs/vfs.h>
#include <Fs/Dev/devfs.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <Hal/hal.h>
#include <Hal/AA64/gic.h>
#include <Hal/sched.h>
#include <Sync/spinlock.h>
#include <Strings/export_imx8mp.h>
#include <process.h>
#include <string.h>
#include <bordoisila_io.h>
#include "vpu.h"
#include "g1_test_stream.h"

vpu_dev_t vpu;
static uint32_t caps;
static AuVFSNode dev_node;

#define USER_LIMIT	0x0000800000000000ULL
#define DMA_LIMIT	0xFFFFFFFFULL /* the decoders address 32 bits */
#define VPU_BUFFERS 160

typedef struct {
	uint32_t handle; /* 0: free */
	int pid;
	uint64_t root; /* the owner's translation table (physical) */
	uint64_t phys;
	uint32_t pages;
	uint64_t uva;
} vbuf_t;

static vbuf_t bufs[VPU_BUFFERS];
static uint32_t generation;
static volatile uint32_t busy;

uint64_t vpu_now_us() {
	return bordoisila_now_us();
}

static uint64_t dcache_line() {
	uint64_t ctr;
	__asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
	return 4ULL << ((ctr >> 16) & 0xF);
}

static void cache_op(uint64_t phys, size_t bytes, bool invalidate) {
	uint64_t line = dcache_line();
	uint64_t a = P2V(phys) & ~(line - 1);
	uint64_t end = P2V(phys) + bytes;
	if (invalidate)
		for (; a < end; a += line)
			__asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
	else
		for (; a < end; a += line)
			__asm__ volatile("dc cvac, %0" ::"r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

void vpu_cache_clean(uint64_t phys, size_t bytes) {
	cache_op(phys, bytes, false);
}

void vpu_cache_flush(uint64_t phys, size_t bytes) {
	cache_op(phys, bytes, true);
}

/**
 * g1_irq_handler -- interrupt handler for the
 * entire driver
 */
static void g1_irq_handler(int intid) {
	(void)intid;
	uint32_t st = __read(G1_INTERRUPT);
	if (!(st & G1_INT_IRQ))
		return;
	__write(G1_INTERRUPT, 0); /* drops the line */
	__atomic_store_n(&vpu.irq_status, st, __ATOMIC_RELEASE);
	vpu.irq_count++;

	/** Pollers might be waiting, wake them up */
	if (vpu.waiting) {
		AuThread* t = AuThreadFindByIDSleepList(vpu.waiter_id);
		if (t)
			AuThreadWakePoller(t);
	}
}

/* one decoder at a time, whoever asks */
static bool lock_take() {
	uint64_t t0 = vpu_now_us();
	while (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) {
		if (vpu_now_us() - t0 > 2000000)
			return false;
		AuSchedYieldMs(1);
	}
	return true;
}

static void lock_drop() {
	__atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
}

/* ---- buffers ---- */

static uint64_t proc_root(AuProcess* p) {
	return V2P((uint64_t)p->cr3) & 0x0000FFFFFFFFF000ULL;
}

static uint64_t current_root() {
	uint64_t ttbr0;
	__asm__ volatile("mrs %0, ttbr0_el1" : "=r"(ttbr0));
	return ttbr0 & 0x0000FFFFFFFFF000ULL;
}

static void tlb_flush() {
	__asm__ volatile("dsb ishst\n tlbi vmalle1is\n dsb ish\n isb" ::: "memory");
}

/* take the pages out of the owner's address space (it is the current one) */
static void buf_unmap(vbuf_t* b) {
	for (uint32_t i = 0; i < b->pages; i++) {
		AuVPage* pg = AuVmmngrGetPage(
			b->uva + (uint64_t)i * PAGE_SIZE, VIRT_GETPAGE_ONLY_RET, VIRT_GETPAGE_ONLY_RET);
		if (!pg)
			continue;
		pg->bits.page = 0;
		pg->bits.present = 0;
	}
	tlb_flush();
}

static void buf_release(vbuf_t* b, bool unmap) {
	if (unmap)
		buf_unmap(b);
	AuPmmngrReleasePages(b->phys);
	memset(b, 0, sizeof(*b));
}

/* buffers of processes that died without closing /dev/vpu: their address
 * spaces are gone, so only the pages remain to be freed */
static void reap_orphans() {
	for (int i = 0; i < VPU_BUFFERS; i++)
		if (bufs[i].handle && bufs[i].pid >= 0 && !AuProcessFindPID(bufs[i].pid))
			buf_release(&bufs[i], false);
}

static vbuf_t* buf_of(uint32_t handle, AuProcess* p) {
	int slot = (int)(handle & 0xFF) - 1;
	if (slot < 0 || slot >= VPU_BUFFERS || !handle || bufs[slot].handle != handle ||
		bufs[slot].pid != p->proc_id)
		return NULL;
	return &bufs[slot];
}

/* a contiguous buffer, zeroed; uva 0: kernel use only */
static vbuf_t* buf_alloc(uint64_t bytes, AuProcess* p) {
	if (!bytes || bytes > 64ULL * 1024 * 1024)
		return NULL;
	int slot = -1;
	for (int i = 0; i < VPU_BUFFERS && slot < 0; i++)
		if (!bufs[i].handle)
			slot = i;
	if (slot < 0)
		return NULL;
	uint32_t pages = (uint32_t)((bytes + PAGE_SIZE - 1) / PAGE_SIZE);
	if (pages < 2)
		pages = 2;
	uint64_t phys = AuPmmngrAllocPages(pages, 1, DMA_LIMIT, AURORA_PAGE_NORMAL);
	if (!phys || phys == PMM_INVALID_PHYS)
		return NULL;
	memset((void*)P2V(phys), 0, (size_t)pages * PAGE_SIZE);
	vpu_cache_flush(phys, (size_t)pages * PAGE_SIZE);
	vbuf_t* b = &bufs[slot];
	b->phys = phys;
	b->pages = pages;
	b->pid = -1;
	b->uva = 0;
	if (p) {
		uint64_t len = (uint64_t)pages * PAGE_SIZE;
		uint64_t daif = AuAcquireSpinlockIrqSave(p->mmap_lock);
		uint64_t va = p->mmap_next;
		p->mmap_next += len;
		p->proc_mmap_len += len;
		AuReleaseSpinlockIrqRestore(p->mmap_lock, daif);
		for (uint32_t i = 0; i < pages; i++)
			AuMapPage(phys + (uint64_t)i * PAGE_SIZE,
					  va + (uint64_t)i * PAGE_SIZE,
					  (uint8_t)(PTE_NORMAL_MEM | PTE_AP_RW_USER));
		__asm__ volatile("dsb ish\n isb" ::: "memory");
		b->uva = va;
		b->pid = p->proc_id;
		b->root = proc_root(p);
	}
	generation = (generation + 1) & 0xFFFFFF;
	b->handle = (generation << 8) | (uint32_t)(slot + 1);
	return b;
}

static uint64_t buf_bytes(const vbuf_t* b) {
	return (uint64_t)b->pages * PAGE_SIZE;
}

/* ---- decoding for a process ---- */

/* every page of [va, va + len) present in the caller */
static bool user_range(uint64_t va, uint64_t len) {
	if (!len || va >= USER_LIMIT || len > USER_LIMIT - va)
		return false;
	for (uint64_t a = va & ~(uint64_t)PAGE_MASK; a < va + len; a += PAGE_SIZE) {
		AuVPage* pg = AuVmmngrGetPage(a, VIRT_GETPAGE_ONLY_RET, VIRT_GETPAGE_ONLY_RET);
		if (!pg || !pg->bits.present)
			return false;
	}
	return true;
}

static vpu_h264_frame_t req;

static int ioctl_h264(AuProcess* p, uint64_t ptr, uint32_t* status) {
	*status = 0;
	if (!(caps & VPU_CAP_H264) || !user_range(ptr, sizeof(vpu_h264_frame_t)))
		return -1;
	memcpy(&req, (void*)ptr, sizeof(req));
	if (!g1_h264_valid(&req))
		return -1;
	uint64_t frame_bytes = VPU_H264_FRAME_BYTES(req.mb_width, req.mb_height);
	vbuf_t* s = buf_of(req.stream, p);
	vbuf_t* o = buf_of(req.output, p);
	if (!s || !o || (req.stream_offset & 7) || !req.stream_bytes ||
		(uint64_t)req.stream_offset + req.stream_bytes > buf_bytes(s) || buf_bytes(o) < frame_bytes)
		return -1;
	uint64_t refs[VPU_H264_DPB];
	for (int i = 0; i < VPU_H264_DPB; i++) {
		refs[i] = 0;
		if (!(req.dpb[i].flags & VPU_DPB_REF))
			continue;
		vbuf_t* r = buf_of(req.dpb[i].buffer, p);
		if (!r || buf_bytes(r) < frame_bytes)
			return -1;
		refs[i] = r->phys;
	}
	if (!lock_take())
		return -1;
	vpu_cache_clean(s->phys + req.stream_offset, req.stream_bytes);
	vpu_cache_flush(o->phys, frame_bytes);
	uint32_t st = g1_h264_decode(&req, s->phys + req.stream_offset, o->phys, refs);
	vpu_cache_flush(o->phys, frame_bytes);
	lock_drop();
	*status = st;
	return (st & VPU_G1_RDY) ? 0 : -1;
}

/**
 * Xeneva still lacks random ioctl generator, so still using
 * fixed number based ioctls
 */
static int vpu_ioctl(AuVFSNode* node, int code, void* arg) {
	(void)node;
	AuFileIOControl* io = (AuFileIOControl*)arg;
	if (!io)
		return -1;
	AuProcess* p = AuProcessCurrent();
	reap_orphans();
	switch (code) {
	case VPU_IOC_INFO:
		io->uint_1 = caps;
		io->ulong_1 = (uint64_t)vpu.g1_id | ((uint64_t)vpu.g2_id << 32);
		return 0;
	case VPU_IOC_ALLOC: {
		if (!p || !(caps & VPU_CAP_G1))
			return -1;
		vbuf_t* b = buf_alloc(io->ulong_1, p);
		if (!b)
			return -1;
		io->ulong_2 = b->uva;
		io->uint_2 = b->handle;
		return 0;
	}
	case VPU_IOC_FREE: {
		if (!p)
			return -1;
		vbuf_t* b = buf_of(io->uint_1, p);
		if (!b || b->root != current_root())
			return -1;
		if (!lock_take())
			return -1;
		buf_release(b, true);
		lock_drop();
		return 0;
	}
	case VPU_IOC_H264: {
		if (!p)
			return -1;
		uint32_t st = 0;
		int r = ioctl_h264(p, io->ulong_1, &st);
		io->uint_2 = st;
		return r;
	}
	}
	return -1;
}

/* the process closed its last /dev/vpu descriptor: its buffers go (it is
 * the current process, its fd slot already cleared) */
static int vpu_close(AuVFSNode* node, AuVFSNode* file) {
	(void)node;
	(void)file;
	AuProcess* p = AuProcessCurrent();
	if (!p || !p->cr3)
		return 0;
	for (int i = 0; i < FILE_DESC_PER_PROCESS; i++)
		if (p->fds[i] == &dev_node)
			return 0;
	bool own_space = proc_root(p) == current_root();
	if (!lock_take())
		return 0;
	int n = 0;
	for (int i = 0; i < VPU_BUFFERS; i++)
		if (bufs[i].handle && bufs[i].pid == p->proc_id) {
			buf_release(&bufs[i], own_space);
			n++;
		}
	lock_drop();
	if (n)
		UARTDebugOut("[vpu]: %d buffers of %s freed \r\n", n, p->name);
	return 0;
}

static size_t vpu_read(AuVFSNode* fs, AuVFSNode* file, uint64_t* buf, uint32_t len) {
	(void)fs;
	(void)file;
	(void)buf;
	(void)len;
	return 0;
}

static size_t vpu_write(AuVFSNode* fs, AuVFSNode* file, uint64_t* buf, uint32_t len) {
	(void)fs;
	(void)file;
	(void)buf;
	(void)len;
	return 0;
}

static void vpu_publish() {
	AuVFSNode* devfs = AuVFSFind((char*)"/dev");
	if (!devfs)
		return;
	memset(&dev_node, 0, sizeof(dev_node));
	strcpy(dev_node.filename, "vpu");
	dev_node.flags = FS_FLAG_DEVICE;
	dev_node.device = devfs;
	dev_node.read = vpu_read;
	dev_node.write = vpu_write;
	dev_node.iocontrol = vpu_ioctl;
	dev_node.close = vpu_close;
	dev_node.mode = 0666;
	dev_node.gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD);
	AuDevFSAddFile(devfs, (char*)"/", &dev_node);
}

/* ---- self test ---- */

static uint32_t fnv1a(const uint8_t* p, size_t n) {
	uint32_t h = 2166136261u;
	for (size_t i = 0; i < n; i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

#define TEST_FRAME_BUFFERS 4

static bool g1_selftest() {
	vbuf_t* st = buf_alloc(G1_TEST_STREAM_BYTES, NULL);
	vbuf_t* fb[TEST_FRAME_BUFFERS];
	for (int i = 0; i < TEST_FRAME_BUFFERS; i++)
		fb[i] = buf_alloc(VPU_H264_FRAME_BYTES(4, 4), NULL);
	bool ok = st != NULL;
	for (int i = 0; i < TEST_FRAME_BUFFERS; i++)
		ok = ok && fb[i];
	if (!ok) {
		UARTDebugOut("[vpu]: no memory for the self test \r\n");
		return false;
	}
	memcpy((void*)P2V(st->phys), (void*)g1_test_stream, G1_TEST_STREAM_BYTES);
	vpu_cache_clean(st->phys, G1_TEST_STREAM_BYTES);
	int good = 0;
	for (int k = 0; k < G1_TEST_PICTURES; k++) {
		vpu_h264_frame_t f;
		memcpy(&f, (void*)g1_test_frames[k], sizeof(f));
		uint64_t refs[VPU_H264_DPB];
		for (int i = 0; i < VPU_H264_DPB; i++)
			refs[i] = f.dpb[i].buffer && f.dpb[i].buffer <= TEST_FRAME_BUFFERS
						  ? fb[f.dpb[i].buffer - 1]->phys
						  : 0;
		if (f.output >= TEST_FRAME_BUFFERS || !g1_h264_valid(&f)) {
			UARTDebugOut("[vpu]: self test picture %d malformed \r\n", k);
			break;
		}
		uint64_t out = fb[f.output]->phys;
		vpu_cache_flush(out, VPU_H264_FRAME_BYTES(4, 4));
		uint32_t status = g1_h264_decode(&f, st->phys + f.stream_offset, out, refs);
		vpu_cache_flush(out, VPU_H264_FRAME_BYTES(4, 4));
		const uint8_t* px = (const uint8_t*)P2V(out);
		uint32_t h = fnv1a(px, 64 * 64 + 64 * 32);
		bool match = (status & VPU_G1_RDY) && h == g1_test_hash[k];
		UARTDebugOut("[vpu]: self test picture %d (%s): status %x, %s (Y[0..3] %x %x %x %x) \r\n",
					 k,
					 k == 0 ? "I" : (f.nal_ref_idc ? "P" : "B"),
					 (uint64_t)status,
					 match ? "exact" : "DIFFERENT",
					 (uint64_t)px[0],
					 (uint64_t)px[1],
					 (uint64_t)px[2],
					 (uint64_t)px[3]);
		if (!match)
			break;
		good++;
	}
	buf_release(st, false);
	for (int i = 0; i < TEST_FRAME_BUFFERS; i++)
		buf_release(fb[i], false);
	return good == G1_TEST_PICTURES;
}

/* ---- bring-up ---- */

static bool domain_on(const char* name) {
	BordoisilaDriverResource* r = BordoisilaGetDriverResource(name, BORDOISILA_DRIVER_RES_POWER);
	return r && r->is_running;
}

AU_EXTERN AU_EXPORT int AuDriverMain(void* drv) {
	(void)drv;
	caps = 0;
	memset(&vpu, 0, sizeof(vpu));
	memset(bufs, 0, sizeof(bufs));
	if (!domain_on(IMX8MP_POWER_VPUMIX_NAME)) {
		UARTDebugOut("[vpu]: VPUMIX has no power (kernel board code), no VPU \r\n");
		return 1;
	}
	bool g1_on = domain_on(IMX8MP_POWER_VPU_G1_NAME);
	bool g2_on = domain_on(IMX8MP_POWER_VPU_G2_NAME);
	if (g1_on) {
		vpu.g1 = (volatile uint8_t*)AuMapMMIO(G1_PHYS, VPU_REG_PAGES);
		vpu.g1_id = vpu.g1 ? *(volatile uint32_t*)(vpu.g1 + G1_ID) : 0;
		if (vpu.g1_id && vpu.g1_id != 0xFFFFFFFF)
			caps |= VPU_CAP_G1;
	}
	if (g2_on) {
		vpu.g2 = (volatile uint8_t*)AuMapMMIO(G2_PHYS, VPU_REG_PAGES);
		vpu.g2_id = vpu.g2 ? *(volatile uint32_t*)(vpu.g2 + 0) : 0;
		if (vpu.g2_id && vpu.g2_id != 0xFFFFFFFF)
			caps |= VPU_CAP_G2;
	}
	UARTDebugOut("[vpu]: G1 %s (id %x), G2 %s (id %x) \r\n",
				 g1_on ? "powered" : "off",
				 (uint64_t)vpu.g1_id,
				 g2_on ? "powered" : "off",
				 (uint64_t)vpu.g2_id);
	if (!(caps & VPU_CAP_G1)) {
		vpu_publish();
		return 0;
	}

	g1_reset();
	__write(G1_INTERRUPT, 0);
	GICRegisterSPIHandler((void*)&g1_irq_handler, G1_INTID);
	GICEnableSPIIRQ(G1_INTID);
	vpu.irq_live = true;

	vbuf_t* qt = buf_alloc(4096, NULL);
	if (qt) {
		vpu.qtable_phys = qt->phys;
		vpu.qtable = (uint8_t*)P2V(qt->phys);
	}
	if (g1_h264_init()) {
		uint32_t irqs = vpu.irq_count;
		if (g1_selftest())
			caps |= VPU_CAP_H264;
		if (vpu.irq_count != irqs)
			caps |= VPU_CAP_IRQ;
		else
			UARTDebugOut("[vpu]: no G1 interrupt seen during the self test (polling) \r\n");
	}
	vpu_publish();
	UARTDebugOut("[vpu]: ready: %s%s%s \r\n",
				 (caps & VPU_CAP_H264) ? "H.264 on the G1" : "G1 does not decode yet",
				 (caps & VPU_CAP_IRQ) ? ", interrupt driven" : "",
				 (caps & VPU_CAP_G2) ? ", G2 identified" : "");
	return 0;
}
