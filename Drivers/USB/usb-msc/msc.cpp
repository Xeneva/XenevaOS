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

#include <aurora.h>
#include <aucon.h>
#include <Drivers/uart.h>
#include <Fs/vdisk.h>
#include <string.h>
#include "msc.h"

/*
 * USB mass storage, Bulk-Only Transport (USB MSC BOT 1.0) with the SCSI
 * transparent command set: every command is a 31-byte Command Block Wrapper
 * on the bulk OUT endpoint, an optional data stage, and a 13-byte Command
 * Status Wrapper on bulk IN.
 *
 * At attach: TEST UNIT READY until the medium is ready (a disk spins up, a
 * card reader finds its card), INQUIRY, READ CAPACITY (16 when the disk
 * has more than 2^32 blocks), then the MBR. Each partition is a vdisk, the
 * way rpisd.dll registers an SD card's, with absolute LBAs. Enumeration at
 * boot runs before the kernel opens the LLM weight stores, so a store on a
 * USB disk (the Pi 5's boot drive) is found.
 *
 * Commands are synchronous on the caller's thread; one at a time per
 * device. Writes are compiled in only with USB_MSC_WRITE: the disk is
 * usually the one the system booted from.
 *
 * Earlier version: Drivers/USB/msc (x64, the AuUSBDeviceStruc interface).
 */

#define MSC_MAX_DEVICES 4
#define MSC_MAX_PARTS	4
#define MSC_CBW_SIG		0x43425355u /* "USBC" */
#define MSC_CSW_SIG		0x53425355u /* "USBS" */
#define MSC_CMD_MS		5000
/* a flash stick answers in milliseconds; a stage that takes longer than
 * this is lost, and every second waited is a second the program reading
 * the disk (the desktop, at boot) stands still */
#define MSC_DATA_MS		8000
#define MSC_READY_MS	15000 /* a disk spinning up, a reader finding its card */
#define MSC_RETRIES		3

/* SCSI operation codes */
#define SCSI_TEST_UNIT_READY 0x00
#define SCSI_REQUEST_SENSE	 0x03
#define SCSI_INQUIRY		 0x12
#define SCSI_READ_CAPACITY10 0x25
#define SCSI_READ10			 0x28
#define SCSI_WRITE10		 0x2A
#define SCSI_READ16			 0x88
#define SCSI_WRITE16		 0x8A
#define SCSI_SERVICE_IN16	 0x9E
#define SCSI_SA_READ_CAP16	 0x10

#pragma pack(push, 1)
typedef struct {
	uint32_t sig;
	uint32_t tag;
	uint32_t data_len;
	uint8_t flags; /* 0x80: data to the host */
	uint8_t lun;
	uint8_t cb_len;
	uint8_t cb[16];
} msc_cbw_t;

typedef struct {
	uint32_t sig;
	uint32_t tag;
	uint32_t residue;
	uint8_t status; /* 0 passed, 1 failed, 2 phase error */
} msc_csw_t;
#pragma pack(pop)

struct msc_dev;

typedef struct {
	struct msc_dev* m;
	uint64_t start;
	uint64_t blocks;
	AuVDisk* vd;
} msc_part_t;

typedef struct msc_dev {
	int used;
	usb_device_t* dev;
	uint8_t iface;
	uint8_t ep_in;
	uint8_t ep_out;
	uint32_t tag;
	uint32_t block;
	uint64_t blocks;
	volatile int lock;
	volatile uint8_t gone;
	uint8_t failed_runs; /* block transfers in a row that failed every retry */
	int index;
	char name[28]; /* vendor and product */
	msc_part_t parts[MSC_MAX_PARTS];
	int nparts;
} msc_dev_t;

static msc_dev_t msc_devs[MSC_MAX_DEVICES];
static int msc_next_index;

static inline uint32_t be32(const uint8_t* p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline uint64_t be64(const uint8_t* p) {
	return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

static inline void put_be32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void msc_lock(msc_dev_t* m) {
	while (__atomic_exchange_n(&m->lock, 1, __ATOMIC_ACQUIRE))
		dwc2_delay_ms(1);
}

static void msc_unlock(msc_dev_t* m) {
	__atomic_store_n(&m->lock, 0, __ATOMIC_RELEASE);
}

/* ---- Bulk-Only Transport ---- */

static void msc_clear_halt(msc_dev_t* m, uint8_t ep) {
	usb_control_msg(m->dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_ENDPOINT, USB_REQ_CLEAR_FEATURE, 0, ep,
					NULL, 0);
}

/* BOT 5.3.4: Bulk-Only Mass Storage Reset, then both endpoints' halts */
static void msc_reset_recovery(msc_dev_t* m) {
	UARTDebugOut("[usb-msc]: usb%d: reset recovery \r\n", m->index);
	usb_control_msg(m->dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, 0xFF, 0, m->iface, NULL, 0);
	msc_clear_halt(m, m->ep_in);
	msc_clear_halt(m, m->ep_out);
}

/*
 * One command. Returns the CSW status (0 passed, 1 failed: ask REQUEST
 * SENSE) or a negative transport error; *moved gets the data stage bytes
 */
static int msc_command(msc_dev_t* m, const uint8_t* cb, uint8_t cb_len, bool in, void* data, uint32_t len,
					   uint32_t* moved) {
	if (moved)
		*moved = 0;
	if (m->gone)
		return USB_ENODEV;
	msc_cbw_t cbw;
	memset(&cbw, 0, sizeof(cbw));
	cbw.sig = MSC_CBW_SIG;
	cbw.tag = ++m->tag;
	cbw.data_len = len;
	cbw.flags = (len && in) ? 0x80 : 0x00;
	cbw.lun = 0;
	cbw.cb_len = cb_len;
	memcpy(cbw.cb, cb, cb_len);
	int r = usb_bulk_xfer(m->dev, m->ep_out, &cbw, sizeof(cbw), MSC_CMD_MS);
	if (r != (int)sizeof(cbw)) {
		UARTDebugOut("[usb-msc]: usb%d: command %x not sent (%d) \r\n", m->index, cb[0], r);
		if (r == USB_ESTALL)
			msc_clear_halt(m, m->ep_out);
		msc_reset_recovery(m);
		return r < 0 ? r : USB_EIO;
	}

	if (len) {
		r = usb_bulk_xfer(m->dev, in ? m->ep_in : m->ep_out, data, len, MSC_DATA_MS);
		if (r == USB_ESTALL) {
			/* BOT 6.7: the device ends the data stage early, the CSW follows */
			msc_clear_halt(m, in ? m->ep_in : m->ep_out);
		} else if (r < 0) {
			UARTDebugOut("[usb-msc]: usb%d: command %x (%d bytes) data stage failed (%d) \r\n",
						 m->index, cb[0], len, r);
			msc_reset_recovery(m);
			return r;
		} else {
			/* a device that will not do a read may send its CSW where the
			 * data belongs, short, instead of stalling: that was the CSW,
			 * there is no other one to wait for */
			msc_csw_t* early = (msc_csw_t*)data;
			if (in && (uint32_t)r == sizeof(msc_csw_t) && len != sizeof(msc_csw_t) &&
				early->sig == MSC_CSW_SIG && early->tag == cbw.tag) {
				UARTDebugOut("[usb-msc]: usb%d: command %x (%d bytes) skipped the data stage, status %d, "
							 "residue %d \r\n",
							 m->index, cb[0], len, early->status, early->residue);
				if (early->status == 1)
					return 1; /* refused: REQUEST SENSE says why */
				/* a phase error, or "passed" although the data never
				 * arrived (lost on the way, endpoints out of step) */
				msc_reset_recovery(m);
				return USB_EIO;
			}
			if (moved)
				*moved = (uint32_t)r;
		}
	}

	msc_csw_t csw;
	for (int t = 0; t < 2; t++) {
		memset(&csw, 0, sizeof(csw));
		r = usb_bulk_xfer(m->dev, m->ep_in, &csw, sizeof(csw), MSC_DATA_MS);
		if (r != USB_ESTALL)
			break;
		msc_clear_halt(m, m->ep_in); /* BOT 6.7.2: one more try for the CSW */
	}
	if (r != (int)sizeof(csw) || csw.sig != MSC_CSW_SIG || csw.tag != cbw.tag || csw.status > 1) {
		UARTDebugOut("[usb-msc]: usb%d: command %x (%d bytes, %d moved): bad status (%d, status %d) \r\n",
					 m->index, cb[0], len, moved ? *moved : 0, r, csw.status);
		if (r == (int)sizeof(csw))
			UARTDebugOut("[usb-msc]: usb%d:   CSW sig %x tag %x (sent %x) residue %d \r\n", m->index,
						 csw.sig, csw.tag, cbw.tag, csw.residue);
		msc_reset_recovery(m);
		return r < 0 ? r : USB_EIO;
	}
	return csw.status;
}

/* sense key, additional sense code and qualifier of the last failure */
static void msc_sense(msc_dev_t* m, uint8_t* key, uint8_t* asc, uint8_t* ascq) {
	uint8_t cb[6] = {SCSI_REQUEST_SENSE, 0, 0, 0, 18, 0};
	uint8_t s[18];
	memset(s, 0, sizeof(s));
	uint32_t got = 0;
	*key = *asc = *ascq = 0xFF;
	if (msc_command(m, cb, 6, true, s, sizeof(s), &got) == 0 && got >= 14) {
		*key = s[2] & 0xF;
		*asc = s[12];
		*ascq = s[13];
	}
}

/* ---- block transfers ---- */

/* its disks go offline, as on an unplug: whatever reads them gets an error
 * at once instead of waiting out every retry */
static void msc_offline(msc_dev_t* m) {
	m->gone = 1;
	for (int p = 0; p < m->nparts; p++)
		if (m->parts[p].vd)
			AuVDiskSetOnline(m->parts[p].vd, 0);
}

static int msc_rw_once(msc_dev_t* m, uint64_t lba, uint32_t count, uint8_t* buf, bool write);

static int msc_rw(msc_dev_t* m, uint64_t lba, uint32_t count, uint8_t* buf, bool write) {
	int r = msc_rw_once(m, lba, count, buf, write);
	if (r == 0) {
		m->failed_runs = 0;
		return 0;
	}
	/* one transfer that failed every retry is enough: a stick in that
	 * state does not come back by itself, and every further access would
	 * stall its caller (the desktop, Files) for the full timeouts */
	if (!m->gone && ++m->failed_runs >= 1) {
		msc_offline(m);
		UARTDebugOut("[usb-msc]: usb%d stopped answering: its disks are offline, unplug and plug it "
					 "back in \r\n",
					 m->index);
	}
	return r;
}

static int msc_rw_once(msc_dev_t* m, uint64_t lba, uint32_t count, uint8_t* buf, bool write) {
	uint32_t per = USB_BULK_MAX / m->block;
	while (count) {
		uint32_t n = count > per ? per : count;
		uint32_t len = n * m->block;
		uint8_t cb[16];
		uint8_t cb_len;
		memset(cb, 0, sizeof(cb));
		if (lba + n > 0xFFFFFFFFull) {
			cb[0] = write ? SCSI_WRITE16 : SCSI_READ16;
			put_be32(cb + 2, (uint32_t)(lba >> 32));
			put_be32(cb + 6, (uint32_t)lba);
			put_be32(cb + 10, n);
			cb_len = 16;
		} else {
			cb[0] = write ? SCSI_WRITE10 : SCSI_READ10;
			put_be32(cb + 2, (uint32_t)lba);
			cb[7] = (uint8_t)(n >> 8);
			cb[8] = (uint8_t)n;
			cb_len = 10;
		}
		int r = -1;
		uint32_t moved = 0;
		for (int t = 0; t < MSC_RETRIES; t++) {
			r = msc_command(m, cb, cb_len, !write, buf, len, &moved);
			if (r == 0 && moved == len)
				break;
			UARTDebugOut("[usb-msc]: usb%d: %s of %d blocks at %d: attempt %d failed (%d, %d bytes) \r\n",
						 m->index, write ? "write" : "read", n, (uint64_t)lba, t + 1, r, moved);
			if (r == USB_ENODEV)
				return -1;
			/* a stage that timed out: the stick has stopped answering,
			 * retrying only adds the same wait again */
			if (r == USB_ETIME)
				return -1;
			if (r == 1) {
				uint8_t key, asc, ascq;
				msc_sense(m, &key, &asc, &ascq);
				UARTDebugOut("[usb-msc]: usb%d: %s at %d failed, sense %x/%x/%x \r\n", m->index,
							 write ? "write" : "read", (uint64_t)lba, key, asc, ascq);
			}
			r = -1;
		}
		if (r != 0)
			return -1;
		lba += n;
		buf += len;
		count -= n;
	}
	return 0;
}

static msc_part_t* msc_part_of(AuVDisk* disk, uint64_t lba, uint32_t count) {
	msc_part_t* p = (msc_part_t*)disk->data;
	if (!p || !p->m || p->m->gone || !count || lba < p->start || lba + count > p->start + p->blocks)
		return NULL;
	return p;
}

static int msc_vd_read(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	msc_part_t* p = msc_part_of(disk, lba, count);
	if (!p)
		return -1;
	msc_lock(p->m);
	int r = msc_rw(p->m, lba, count, (uint8_t*)buffer, false);
	msc_unlock(p->m);
	return r ? -1 : (int)(count * p->m->block);
}

#ifdef USB_MSC_WRITE
static int msc_vd_write(AuVDisk* disk, uint64_t lba, uint32_t count, uint64_t* buffer) {
	msc_part_t* p = msc_part_of(disk, lba, count);
	if (!p)
		return -1;
	msc_lock(p->m);
	int r = msc_rw(p->m, lba, count, (uint8_t*)buffer, true);
	msc_unlock(p->m);
	return r ? -1 : (int)(count * p->m->block);
}
#endif

/* ---- bring-up ---- */

static bool msc_wait_ready(msc_dev_t* m) {
	uint64_t start = dwc2_now_us();
	uint8_t cb[6] = {SCSI_TEST_UNIT_READY, 0, 0, 0, 0, 0};
	uint8_t key = 0, asc = 0, ascq = 0;
	for (;;) {
		int r = msc_command(m, cb, 6, false, NULL, 0, NULL);
		if (r == 0)
			return true;
		if (r == 1)
			msc_sense(m, &key, &asc, &ascq); /* also clears a unit attention */
		if (dwc2_now_us() - start > MSC_READY_MS * 1000ull) {
			UARTDebugOut("[usb-msc]: usb%d: not ready (sense %x/%x/%x) \r\n", m->index, key, asc, ascq);
			return false;
		}
		dwc2_delay_ms(100);
	}
}

static void msc_copy_trim(char* dst, const uint8_t* src, int n) {
	int len = 0;
	for (int i = 0; i < n; i++) {
		char c = (char)src[i];
		dst[len++] = (c >= ' ' && c < 0x7F) ? c : ' ';
	}
	while (len && dst[len - 1] == ' ')
		len--;
	dst[len] = 0;
}

static bool msc_identify(msc_dev_t* m) {
	uint8_t inq[36];
	uint8_t cb[16];
	uint32_t got = 0;
	memset(inq, 0, sizeof(inq));
	memset(cb, 0, sizeof(cb));
	cb[0] = SCSI_INQUIRY;
	cb[4] = sizeof(inq);
	if (msc_command(m, cb, 6, true, inq, sizeof(inq), &got) != 0 || got < 32) {
		UARTDebugOut("[usb-msc]: usb%d: INQUIRY failed \r\n", m->index);
		return false;
	}
	if ((inq[0] & 0x1F) != 0x00 && (inq[0] & 0x1F) != 0x0E) {
		UARTDebugOut("[usb-msc]: usb%d: not a disk (SCSI type %x) \r\n", m->index, inq[0] & 0x1F);
		return false;
	}
	char vendor[9], product[17];
	msc_copy_trim(vendor, inq + 8, 8);
	msc_copy_trim(product, inq + 16, 16);
	strcpy(m->name, vendor);
	if (vendor[0] && product[0])
		strcpy(m->name + strlen(m->name), " ");
	strcpy(m->name + strlen(m->name), product);

	if (!msc_wait_ready(m))
		return false;

	uint8_t cap[32];
	memset(cb, 0, sizeof(cb));
	memset(cap, 0, sizeof(cap));
	cb[0] = SCSI_READ_CAPACITY10;
	int r = -1;
	for (int t = 0; t < MSC_RETRIES && r != 0; t++) {
		r = msc_command(m, cb, 10, true, cap, 8, &got);
		if (r == 1) {
			uint8_t key, asc, ascq;
			msc_sense(m, &key, &asc, &ascq);
		}
	}
	if (r != 0 || got < 8)
		return false;
	uint64_t last = be32(cap);
	m->block = be32(cap + 4);
	if (last == 0xFFFFFFFFull) {
		memset(cb, 0, sizeof(cb));
		cb[0] = SCSI_SERVICE_IN16;
		cb[1] = SCSI_SA_READ_CAP16;
		put_be32(cb + 10, sizeof(cap));
		if (msc_command(m, cb, 16, true, cap, sizeof(cap), &got) != 0 || got < 12)
			return false;
		last = be64(cap);
		m->block = be32(cap + 8);
	}
	if (m->block < 512 || m->block > 4096 || (m->block & (m->block - 1))) {
		UARTDebugOut("[usb-msc]: usb%d: block size %d not supported \r\n", m->index, m->block);
		return false;
	}
	m->blocks = last + 1;
	return true;
}

static void msc_register(msc_dev_t* m, int part, uint64_t start, uint64_t blocks) {
	msc_part_t* p = &m->parts[m->nparts++];
	p->m = m;
	p->start = start;
	p->blocks = blocks;
	AuVDisk* d = AuCreateVDisk();
	if (!d)
		return;
	p->vd = d;
	/* usbNpM, or usbN for a disk without partitions */
	strcpy(d->diskname, "usb0");
	d->diskname[3] = (char)('0' + m->index % 10);
	if (part > 0) {
		d->diskname[4] = 'p';
		d->diskname[5] = (char)('0' + part);
		d->diskname[6] = 0;
	}
	int n = 0;
	for (; m->name[n] && n < (int)sizeof(d->serialNumber) - 1; n++)
		d->serialNumber[n] = m->name[n];
	d->serialNumber[n] = 0;
	d->data = p;
	d->max_blocks = blocks;
	d->blockSize = m->block;
	d->startingLBA = start;
	d->currentLBA = start;
	d->num_partition = 1;
	d->Read = msc_vd_read;
#ifdef USB_MSC_WRITE
	d->Write = msc_vd_write;
#endif
	AuVDiskCreateStorageFile(d->diskPath);
	AuTextOut("[usb-msc]: %s: lba %d, %d MiB \r\n", d->diskname, start, (blocks * m->block) >> 20);
	AuVDiskRegister(d);
}

/* one vdisk per MBR partition; a disk without an MBR (or GPT) is one vdisk */
static void msc_scan_partitions(msc_dev_t* m) {
	static uint8_t sec[4096];
	int found = 0;
	if (msc_rw(m, 0, 1, sec, false) == 0 && sec[510] == 0x55 && sec[511] == 0xAA) {
		for (int i = 0; i < 4 && m->nparts < MSC_MAX_PARTS; i++) {
			uint8_t* e = sec + 446 + i * 16;
			uint8_t type = e[4];
			uint64_t start = e[8] | (e[9] << 8) | (e[10] << 16) | ((uint64_t)e[11] << 24);
			uint64_t count = e[12] | (e[13] << 8) | (e[14] << 16) | ((uint64_t)e[15] << 24);
			if (!type || type == 0x05 || type == 0x0F || type == 0x85 || type == 0xEE || !count)
				continue;
			if (start + count > m->blocks) {
				UARTDebugOut("[usb-msc]: usb%d: partition %d runs past the disk, skipped \r\n", m->index, i + 1);
				continue;
			}
			msc_register(m, i + 1, start, count);
			found++;
		}
	}
	if (!found)
		msc_register(m, 0, 0, m->blocks);
}

int usb_msc_probe(usb_device_t* dev, const uint8_t* cfg, uint16_t total) {
	const usb_interface_desc_t* intf = NULL;
	const usb_endpoint_desc_t* ep_in = NULL;
	const usb_endpoint_desc_t* ep_out = NULL;
	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		uint8_t type = cfg[off + 1];
		if (len < 2 || off + len > total)
			break;
		if (type == USB_DT_INTERFACE && len >= sizeof(usb_interface_desc_t)) {
			if (intf && ep_in && ep_out)
				break; /* the first Bulk-Only interface is complete */
			const usb_interface_desc_t* i = (const usb_interface_desc_t*)&cfg[off];
			intf = (i->bAlternateSetting == 0 && i->bInterfaceClass == USB_CLASS_MASS_STORAGE &&
					i->bInterfaceSubClass == MSC_SUBCLASS_SCSI && i->bInterfaceProtocol == MSC_PROTOCOL_BULK_ONLY)
					   ? i
					   : NULL;
			ep_in = ep_out = NULL;
		} else if (type == USB_DT_ENDPOINT && intf && len >= sizeof(usb_endpoint_desc_t)) {
			const usb_endpoint_desc_t* e = (const usb_endpoint_desc_t*)&cfg[off];
			if ((e->bmAttributes & 3) == 2) {
				if ((e->bEndpointAddress & USB_DIR_IN) && !ep_in)
					ep_in = e;
				else if (!(e->bEndpointAddress & USB_DIR_IN) && !ep_out)
					ep_out = e;
			}
		}
		off += len;
	}
	if (!intf || !ep_in || !ep_out)
		return 0;

	msc_dev_t* m = NULL;
	for (int i = 0; i < MSC_MAX_DEVICES && !m; i++)
		if (!msc_devs[i].used)
			m = &msc_devs[i];
	if (!m) {
		AuTextOut("[usb-msc]: too many disks, device %d ignored \r\n", dev->address);
		return 0;
	}
	memset(m, 0, sizeof(*m));
	m->used = 1;
	m->dev = dev;
	m->iface = intf->bInterfaceNumber;
	m->ep_in = ep_in->bEndpointAddress;
	m->ep_out = ep_out->bEndpointAddress;
	m->index = msc_next_index++;
	if (usb_bulk_configure(dev, ep_in) != USB_OK || usb_bulk_configure(dev, ep_out) != USB_OK) {
		AuTextOut("[usb-msc]: usb%d: bulk endpoints not configured \r\n", m->index);
		m->used = 0;
		return 0;
	}
	UARTDebugOut("[usb-msc]: usb%d: interface %d, bulk in %x (%d), out %x (%d) \r\n", m->index, m->iface, m->ep_in,
				 ep_in->wMaxPacketSize & 0x7FF, m->ep_out, ep_out->wMaxPacketSize & 0x7FF);
	msc_lock(m);
	bool ok = msc_identify(m);
	msc_unlock(m);
	if (!ok) {
		AuTextOut("[usb-msc]: usb%d: no usable medium \r\n", m->index);
		m->used = 0;
		return 0;
	}
	AuTextOut("[usb-msc]: usb%d: %s, %d MiB, %d-byte blocks \r\n", m->index, m->name,
			  (m->blocks * m->block) >> 20, m->block);
	msc_scan_partitions(m);
	return 1;
}

void usb_msc_detach(usb_device_t* dev) {
	for (int i = 0; i < MSC_MAX_DEVICES; i++) {
		msc_dev_t* m = &msc_devs[i];
		if (!m->used || m->dev != dev)
			continue;
		m->gone = 1;
		/* the file systems on it detach, unflushed: there is nothing to flush to */
		for (int p = 0; p < m->nparts; p++)
			if (m->parts[p].vd)
				AuVDiskSetOnline(m->parts[p].vd, 0);
		AuTextOut("[usb-msc]: usb%d unplugged: its disks are offline \r\n", m->index);
		/* the slot stays used: offline vdisks still point at it */
	}
}
