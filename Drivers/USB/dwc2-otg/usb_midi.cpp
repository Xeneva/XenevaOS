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
#include <Drivers/uart.h>
#include <Drivers/midi.h>
#include <Fs/vfs.h>
#include <Fs/Dev/devfs.h>
#include <Cred/group.h>
#include <string.h>
#include "dwc2_hw.h"
#include "usb.h"
#include "usb_midi.h"
#include <aucon.h>

/*
 * USB MIDI 1.0 class driver. A MIDIStreaming bulk IN endpoint carries
 * 4-byte event packets: cable number and Code Index Number, then up to
 * three MIDI bytes (USB MIDI 1.0, chapter 4). Packets are decoded straight
 * into a lock-free ring that /dev/midi reads; nothing comes from the heap.
 */

#define MIDI_MAX_DEVICES	   4
#define MIDI_PKT_MAX		   512
/* xHCI: a poll only looks at a completion flag (the IN transfer is always
 * queued), so it costs nothing; DWC2: every poll is a real (split)
 * transaction on the shared channel */
#ifdef USB_HOST_XHCI
#define MIDI_POLL_MS		   4 /* 1 ms is free here, but stays at the profile that played clean */
#else
#define MIDI_POLL_MS		   4
#endif
#define MIDI_DRAIN_MAX		   4
#define MIDI_MAX_ERRORS		   50 /* in a row, then back off */
#define MIDI_BACKOFF_MS		   1000
#define MIDI_RING			   512 /* power of two */
#define USB_FEAT_ENDPOINT_HALT 0

typedef struct {
	usb_device_t* dev;
	uint8_t ep;
	uint8_t intr; /* interrupt endpoint, else bulk */
	uint16_t mps;
	uint32_t interval_ms;
	uint32_t errors;
	uint64_t next_poll_ms;
	char name[48]; /* product string, or "USB MIDI" */
	uint8_t pkt[MIDI_PKT_MAX];
} midi_dev_t;

static midi_dev_t midi_devs[MIDI_MAX_DEVICES];
static int midi_num = 0;
/* single producer (the poll thread), readers serialized by the BKL */
static AuMidiEvent midi_ring[MIDI_RING];
static volatile uint32_t midi_head;
static volatile uint32_t midi_tail;
static volatile uint32_t midi_dropped;
static AuVFSNode midi_node;

/* MIDI bytes carried per Code Index Number; 0 for SysEx and reserved */
static const uint8_t midi_cin_len[16] = {0, 0, 2, 3, 0, 1, 0, 0, 3, 3, 3, 3, 2, 2, 3, 1};

static inline void midi_barrier() {
	__asm__ volatile("dmb ish" ::: "memory");
}

static void midi_push(uint8_t port, const uint8_t* m, uint8_t len, uint32_t now) {
	uint32_t head = midi_head;
	if (head - midi_tail >= MIDI_RING) {
		midi_dropped++;
		return;
	}
	AuMidiEvent* e = &midi_ring[head & (MIDI_RING - 1)];
	e->time_ms = now;
	e->port = port;
	e->status = m[0];
	e->data1 = len > 1 ? m[1] : 0;
	e->data2 = len > 2 ? m[2] : 0;
	midi_barrier();
	midi_head = head + 1;
}

static void midi_decode(int index, const uint8_t* p, int len, uint32_t now) {
	for (int i = 0; i + 4 <= len; i += 4) {
		uint8_t n = midi_cin_len[p[i] & 0xF];
		uint8_t status = p[i + 1];
		/* CIN 5 can also end a SysEx; 0xFE is the active sensing beat */
		if (!n || !(status & 0x80) || status == 0xF0 || status == 0xF7 || status == 0xFE)
			continue;
		midi_push((uint8_t)((index << 4) | (p[i] >> 4)), &p[i + 1], n, now);
	}
}

static size_t midi_read(AuVFSNode* fs, AuVFSNode* file, uint64_t* buffer, uint32_t length) {
	(void)fs;
	(void)file;
	if (!buffer)
		return 0;
	AuMidiEvent* out = (AuMidiEvent*)buffer;
	uint32_t tail = midi_tail;
	uint32_t n = midi_head - tail;
	midi_barrier();
	if (n > length / sizeof(AuMidiEvent))
		n = length / sizeof(AuMidiEvent);
	for (uint32_t i = 0; i < n; i++)
		out[i] = midi_ring[(tail + i) & (MIDI_RING - 1)];
	midi_barrier();
	midi_tail = tail + n;
	return n * sizeof(AuMidiEvent);
}

static int midi_ioctl(AuVFSNode* file, int code, void* arg) {
	(void)file;
	if (code != AU_MIDI_IOCODE_GET_STATS || !arg)
		return -1;
	AuMidiStats* st = (AuMidiStats*)arg;
	st->devices = (uint32_t)midi_num;
	st->pending = midi_head - midi_tail;
	st->dropped = midi_dropped;
	return 0;
}

/**
 * @brief usb_midi_publish -- create /dev/midi, even with no device so
 * applications can open it and check AuMidiStats.devices
 */
void usb_midi_publish() {
	AuVFSNode* dev = AuVFSFind((char*)"/dev");
	if (!dev) {
		UARTDebugOut("[usb-midi]: no /dev, MIDI input unavailable \r\n");
		AuTextOut("[usb-midi]: no /dev, MIDI input unavailable \r\n");
		return;
	}
	memset(&midi_node, 0, sizeof(midi_node));
	memcpy(midi_node.filename, "midi", 5);
	midi_node.flags = FS_FLAG_DEVICE;
	midi_node.mode = 0660;
	/* readable by applications (ordinary users): devfs checks the group */
	midi_node.gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD);
	midi_node.device = dev;
	midi_node.read = midi_read;
	midi_node.iocontrol = midi_ioctl;
	AuDevFSAddFile(dev, (char*)"/midi", &midi_node);
	UARTDebugOut("[usb-midi]: /dev/midi ready, %d device(s) \r\n", midi_num);
	AuTextOut("[usb-midi]: /dev/midi ready, %d device(s) \r\n", midi_num);
}

/**
 * @brief usb_midi_attach -- set a MIDIStreaming bulk IN endpoint up
 */
void usb_midi_attach(usb_device_t* dev, usb_interface_desc_t* intf, usb_endpoint_desc_t* ep) {
	AuTextOut("ATTACHING USB Midi \r\n");
	if (midi_num >= MIDI_MAX_DEVICES)
		return;
	midi_dev_t* m = &midi_devs[midi_num];
	memset(m, 0, sizeof(midi_dev_t));
	m->dev = dev;
	m->ep = ep->bEndpointAddress & 0xF;
	m->mps = ep->wMaxPacketSize & 0x7FF;
	if (m->mps < 4 || m->mps > MIDI_PKT_MAX)
		m->mps = 64;
	m->intr = (ep->bmAttributes & 3) == DWC2_EP_INTR;
	m->interval_ms = MIDI_POLL_MS;
	if (m->intr) {
		/* frames at full/low speed, 2^(n-1) microframes at high speed */
		uint32_t ms = ep->bInterval;
		if (dev->speed == DWC2_SPEED_HIGH)
			ms = (ep->bInterval >= 1 && ep->bInterval <= 16) ? (1u << (ep->bInterval - 1)) / 8 : 1;
		if (ms > m->interval_ms)
			m->interval_ms = ms > 32 ? 32 : ms;
	}
	dev->toggle_in[m->ep] = DWC2_PID_DATA0;
	/* the interface's own string first, else the product's */
	if (usb_get_string(dev, intf->iInterface, m->name, sizeof(m->name)) <= 0 &&
		usb_get_string(dev, dev->desc.iProduct, m->name, sizeof(m->name)) <= 0)
		memcpy(m->name, "USB MIDI", 9);
	UARTDebugOut("[usb-midi]: device %d: \"%s\" (%x:%x) \r\n",
				 dev->address,
				 m->name,
				 dev->desc.idVendor,
				 dev->desc.idProduct);
	AuTextOut("[usb-midi]: device %d: \"%s\" (%x:%x) \r\n",
			  dev->address,
			  m->name,
			  dev->desc.idVendor,
			  dev->desc.idProduct);
	UARTDebugOut("[usb-midi]: device %d: MIDI in, interface %d, ep %d (%s), %d byte packets \r\n",
				 dev->address,
				 intf->bInterfaceNumber,
				 m->ep,
				 m->intr ? "interrupt" : "bulk",
				 m->mps);
	AuTextOut("[usb-midi]: device %d: MIDI in, interface %d, ep %d (%s), %d byte packets \r\n",
			  dev->address,
			  intf->bInterfaceNumber,
			  m->ep,
			  m->intr ? "interrupt" : "bulk",
			  m->mps);
	midi_num++;
}

void usb_midi_screen_dump() {
	while (midi_tail != midi_head) {
		AuMidiEvent* e = &midi_ring[midi_tail & (MIDI_RING - 1)];
		const char* name = (e->port >> 4) < midi_num ? midi_devs[e->port >> 4].name : "?";
		AuTextOut("[usb-midi]: %s: status %x data %d %d \r\n",
				  (char*)name,
				  e->status,
				  e->data1,
				  e->data2);
		midi_barrier();
		midi_tail++;
	}
}

int usb_midi_count() {
	return midi_num;
}

void usb_midi_detach(usb_device_t* dev) {
	bool gone = false;
	for (int i = 0; i < midi_num;) {
		if (midi_devs[i].dev != dev) {
			i++;
			continue;
		}
		UARTDebugOut("[usb-midi]: port %d unplugged \r\n", i);
		AuTextOut("[usb-midi]: port %d unplugged \r\n", i);
		midi_devs[i] = midi_devs[--midi_num];
		gone = true;
	}
	if (!gone)
		return;
	/* notes held on the device would never get their note off */
	uint8_t off[3] = {AU_MIDI_CONTROL_CHANGE, 123, 0};
	for (uint8_t ch = 0; ch < 16; ch++) {
		off[0] = (uint8_t)(AU_MIDI_CONTROL_CHANGE | ch);
		midi_push(0, off, 3, (uint32_t)(dwc2_now_us() / 1000));
	}
}

static void midi_clear_halt(midi_dev_t* m) {
	usb_control_msg(m->dev,
					USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_ENDPOINT,
					USB_REQ_CLEAR_FEATURE,
					USB_FEAT_ENDPOINT_HALT,
					(uint16_t)(m->ep | USB_DIR_IN),
					NULL,
					0);
	m->dev->toggle_in[m->ep] = DWC2_PID_DATA0;
}

uint64_t usb_midi_poll(uint64_t now_ms) {
	uint64_t next = now_ms + 1000;
	for (int i = 0; i < midi_num; i++) {
		midi_dev_t* m = &midi_devs[i];
		if (now_ms >= m->next_poll_ms) {
			m->next_poll_ms = now_ms + m->interval_ms;
			/* a full packet means more may be queued behind it */
			for (int k = 0; k < MIDI_DRAIN_MAX; k++) {
				int ret = m->intr ? usb_interrupt_in(m->dev, m->ep, m->mps, m->pkt, m->mps)
								  : usb_bulk_in(m->dev, m->ep, m->mps, m->pkt, m->mps);
				if (ret >= 0) {
					/* a NAK is a healthy idle endpoint: only errors in a row
					 * count, so stray split transaction errors never add up */
					m->errors = 0;
					if (ret > 0)
						midi_decode(i, m->pkt, ret, (uint32_t)now_ms);
					if (ret == m->mps)
						continue;
				} else {
					if (ret == USB_ESTALL)
						midi_clear_halt(m);
					if (++m->errors >= MIDI_MAX_ERRORS) {
						/* never give the port up for good: rest, clear any
						 * halt, try again */
						UARTDebugOut(
							"[usb-midi]: port %d: %d errors in a row (%d), retrying in %d ms \r\n",
							i,
							m->errors,
							ret,
							MIDI_BACKOFF_MS);
						AuTextOut(
							"[usb-midi]: port %d: %d errors in a row (%d), retrying in %d ms \r\n",
							i,
							m->errors,
							ret,
							MIDI_BACKOFF_MS);
						m->errors = 0;
						m->next_poll_ms = now_ms + MIDI_BACKOFF_MS;
						midi_clear_halt(m);
					}
				}
				break;
			}
		}
		if (m->next_poll_ms < next)
			next = m->next_poll_ms;
	}
	return next;
}
