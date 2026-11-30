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
#include <Fs/Dev/devinput.h>
#include <Hal/sched.h>
#include <Sync/bkl.h>
#include <Mm/vmmngr.h>
#include <aucon.h>
#include <timer.h>
#include <string.h>
#include "dwc2_hw.h"
#include "usb.h"
#include "usb_hid.h"
#include "usb_midi.h"
#ifdef USB_HOST_AUDIO
#include "../usb-audio/uac.h"
#endif

/*
 * USB HID mouse (HID 1.11).
 *
 * The report layout comes from the device's report descriptor (section
 * 6.2.2 and the HID Usage Tables): inside the Generic
 * Desktop / Mouse application collection, the variable Input fields with
 * usages Button 1..3, X, Y and Wheel give each value's bit offset, size and
 * signedness, plus the report ID that carries them. Many mice ignore
 * SET_PROTOCOL(boot) and keep sending that layout (often with a report ID
 * byte in front or 12/16-bit X/Y), so it is used whenever it parses.
 * Only if it does not is the boot report (buttons, int8 X, int8 Y, wheel)
 * assumed, after SET_PROTOCOL(boot).
 *
 * The interrupt endpoints are polled from a kernel thread at the
 * endpoint's bInterval. Driver entry runs before the scheduler, and
 * kernel threads only survive if created after AuSchedulerInitialize, so
 * a one-shot kernel timer creates the thread from the first ticks.
 */

#define HID_MAX_MICE	   4
#define HID_REPORT_MAX	   64
#define HID_REPORT_DESC_MAX 1024
#define HID_POLL_MIN_MS	   4
#define HID_POLL_MAX_MS	   32
#define HID_MAX_ERRORS	   50
#define HID_START_DELAY_MS 100
#define HID_LOG_RAW		   6

/* usages, page << 16 | id */
#define HID_USAGE_MOUSE	  0x00010002u
#define HID_USAGE_X		  0x00010030u
#define HID_USAGE_Y		  0x00010031u
#define HID_USAGE_WHEEL	  0x00010038u
#define HID_USAGE_BUTTON1 0x00090001u

typedef struct {
	uint16_t bit; /* offset in the report data, after the report ID */
	uint8_t size;
	uint8_t is_signed;
	uint8_t valid;
} hid_field_t;

typedef struct {
	uint8_t report_id; /* 0: the device uses no report IDs */
	hid_field_t button[3];
	hid_field_t x, y, wheel;
} hid_layout_t;

typedef struct {
	usb_device_t* dev;
	uint8_t ep;
	uint16_t mps;
	uint32_t interval_ms;
	uint64_t next_poll_ms;
	uint32_t errors;
	uint8_t last_buttons;
	uint8_t raw_logged;
	hid_layout_t layout;
	uint8_t report[HID_REPORT_MAX];
} hid_mouse_t;

static hid_mouse_t hid_mice[HID_MAX_MICE];
static int hid_num_mice;
static AuThread* volatile hid_thread;
static int32_t hid_x, hid_y;
static uint8_t hid_desc_buf[HID_REPORT_DESC_MAX];
static uint16_t hid_id_offset[256];

/*
 * hid_interval_ms -- bInterval in ms: frames for low/full speed, 2^(n-1)
 * microframes for high speed (USB 2.0 table 9-13)
 */
static uint32_t hid_interval_ms(uint8_t speed, uint8_t binterval) {
	uint32_t ms;
	if (speed == DWC2_SPEED_HIGH) {
		uint32_t exp = (binterval >= 1 && binterval <= 16) ? binterval - 1u : 3u;
		ms = (1u << exp) / 8;
	} else {
		ms = binterval;
	}
	if (ms < HID_POLL_MIN_MS)
		ms = HID_POLL_MIN_MS;
	if (ms > HID_POLL_MAX_MS)
		ms = HID_POLL_MAX_MS;
	return ms;
}

/* ------------------------------------------------------------------
 * report descriptor parser (HID 1.11 6.2.2)
 * ------------------------------------------------------------------ */

typedef struct {
	uint32_t usage_page;
	int32_t logical_min;
	uint32_t report_size;
	uint32_t report_count;
	uint8_t report_id;
} hid_globals_t;

#define HID_MAX_USAGES 32

/**
 * hid_parse_mouse -- find the mouse fields in a report descriptor
 * @return true if X and Y were found
 */
static bool hid_parse_mouse(const uint8_t* d, uint32_t len, hid_layout_t* out) {
	hid_globals_t g, stack[4];
	memset(&g, 0, sizeof(g));
	int sp = 0;
	uint32_t usages[HID_MAX_USAGES];
	int nusages = 0;
	uint32_t umin = 0, umax = 0;
	bool have_range = false;
	int depth = 0, mouse_depth = -1;
	bool id_locked = false;
	hid_layout_t cur;
	memset(&cur, 0, sizeof(cur));
	memset(hid_id_offset, 0, sizeof(hid_id_offset));

	uint32_t i = 0;
	while (i < len) {
		uint8_t prefix = d[i++];
		if (prefix == 0xFE) { /* long item: bDataSize, bLongItemTag, data */
			if (i + 1 >= len)
				break;
			i += 2u + d[i];
			continue;
		}
		uint32_t size = prefix & 3;
		if (size == 3)
			size = 4;
		if (i + size > len)
			break;
		uint32_t uval = 0;
		for (uint32_t k = 0; k < size; k++)
			uval |= (uint32_t)d[i + k] << (8 * k);
		int32_t sval = (int32_t)uval;
		if (size == 1)
			sval = (int8_t)uval;
		else if (size == 2)
			sval = (int16_t)uval;
		i += size;

		uint8_t type = (prefix >> 2) & 3;
		uint8_t tag = prefix >> 4;

		if (type == 1) { /* global */
			switch (tag) {
			case 0x0: g.usage_page = uval; break;
			case 0x1: g.logical_min = sval; break;
			case 0x7: g.report_size = uval; break;
			case 0x8: g.report_id = (uint8_t)uval; break;
			case 0x9: g.report_count = uval; break;
			case 0xA: if (sp < 4) stack[sp++] = g; break;
			case 0xB: if (sp > 0) g = stack[--sp]; break;
			}
		} else if (type == 2) { /* local */
			uint32_t usage = (size == 4) ? uval : ((g.usage_page << 16) | (uval & 0xFFFF));
			switch (tag) {
			case 0x0:
				if (nusages < HID_MAX_USAGES)
					usages[nusages++] = usage;
				break;
			case 0x1: umin = usage; break;
			case 0x2: umax = usage; have_range = true; break;
			}
		} else if (type == 0) { /* main */
			if (tag == 0xA) { /* collection */
				depth++;
				/* application collection (0x01) of usage Mouse */
				if (uval == 0x01 && mouse_depth < 0 && nusages > 0 && usages[0] == HID_USAGE_MOUSE)
					mouse_depth = depth;
			} else if (tag == 0xC) { /* end collection */
				if (depth == mouse_depth) {
					mouse_depth = -1;
					if (cur.x.valid && cur.y.valid)
						break;
				}
				if (depth > 0)
					depth--;
			} else if (tag == 0x8) { /* input */
				uint16_t* off = &hid_id_offset[g.report_id];
				bool constant = uval & 0x1;
				bool variable = uval & 0x2;
				if (!constant && variable && mouse_depth >= 0 &&
					(!id_locked || g.report_id == cur.report_id) && g.report_size &&
					g.report_size <= 32) {
					bool used = false;
					for (uint32_t n = 0; n < g.report_count; n++) {
						uint32_t usage;
						if (have_range) {
							usage = umin + n;
							if (usage > umax)
								break;
						} else if (nusages) {
							usage = usages[n < (uint32_t)nusages ? n : (uint32_t)nusages - 1];
						} else {
							break;
						}
						hid_field_t f;
						f.bit = (uint16_t)(*off + n * g.report_size);
						f.size = (uint8_t)g.report_size;
						f.is_signed = g.logical_min < 0;
						f.valid = 1;
						if (usage >= HID_USAGE_BUTTON1 && usage < HID_USAGE_BUTTON1 + 3) {
							cur.button[usage - HID_USAGE_BUTTON1] = f;
							used = true;
						} else if (usage == HID_USAGE_X) {
							cur.x = f;
							used = true;
						} else if (usage == HID_USAGE_Y) {
							cur.y = f;
							used = true;
						} else if (usage == HID_USAGE_WHEEL) {
							cur.wheel = f;
							used = true;
						}
					}
					if (used) {
						cur.report_id = g.report_id;
						id_locked = true;
					}
				}
				*off = (uint16_t)(*off + g.report_size * g.report_count);
			}
			/* local items only live until the next main item */
			nusages = 0;
			have_range = false;
			umin = umax = 0;
		}
	}

	if (!cur.x.valid || !cur.y.valid)
		return false;
	*out = cur;
	return true;
}

/* the HID 1.11 appendix B.2 boot mouse report */
static void hid_boot_layout(hid_layout_t* l) {
	memset(l, 0, sizeof(*l));
	for (int b = 0; b < 3; b++) {
		l->button[b].bit = (uint16_t)b;
		l->button[b].size = 1;
		l->button[b].valid = 1;
	}
	l->x.bit = 8;
	l->y.bit = 16;
	l->wheel.bit = 24;
	l->x.size = l->y.size = l->wheel.size = 8;
	l->x.is_signed = l->y.is_signed = l->wheel.is_signed = 1;
	l->x.valid = l->y.valid = l->wheel.valid = 1;
}

/* extract a little-endian bit field, sign extended when signed */
static int32_t hid_get(const uint8_t* data, int len, const hid_field_t* f) {
	if (!f->valid)
		return 0;
	uint32_t v = 0;
	for (uint32_t b = 0; b < f->size; b++) {
		uint32_t bit = f->bit + b;
		if ((int)(bit >> 3) >= len)
			return 0; /* not in this (short) report */
		if (data[bit >> 3] & (1u << (bit & 7)))
			v |= 1u << b;
	}
	if (f->is_signed && f->size < 32 && (v & (1u << (f->size - 1))))
		v |= ~0u << f->size;
	return (int32_t)v;
}

/* ------------------------------------------------------------------
 * boot keyboard (HID 1.11 appendix B.1): modifiers, reserved, 6 usages
 * ------------------------------------------------------------------ */

#define HID_MAX_KEYBOARDS	2
#define KBD_REPEAT_DELAY_MS 500
#define KBD_REPEAT_RATE_MS	33
#define KBD_LED_NUM			0x01
#define KBD_LED_CAPS		0x02
#define KBD_LED_SCROLL		0x04

typedef struct {
	usb_device_t* dev;
	uint8_t ep;
	uint8_t ifnum;
	uint16_t mps;
	uint32_t interval_ms;
	uint64_t next_poll_ms;
	uint32_t errors;
	uint8_t mods;
	uint8_t keys[6];
	uint8_t leds;
	uint8_t repeat; /* usage being auto-repeated, 0 for none */
	uint64_t repeat_ms;
	uint8_t report[HID_REPORT_MAX];
} hid_kbd_t;

static hid_kbd_t hid_kbds[HID_MAX_KEYBOARDS];
static int hid_num_kbds;

/* keyboard page usage -> PC set 1 make code (0xE0xx: extended), the codes
 * the console and the other keyboard drivers publish */
static const uint16_t kbd_set1[0x68] = {
	0, 0, 0, 0, 0x1e, 0x30, 0x2e, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26,
	0x32, 0x31, 0x18, 0x19, 0x10, 0x13, 0x1f, 0x14, 0x16, 0x2f, 0x11, 0x2d, 0x15, 0x2c, 0x02, 0x03,
	0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x1c, 0x01, 0x0e, 0x0f, 0x39, 0x0c, 0x0d, 0x1a,
	0x1b, 0x2b, 0x00, 0x27, 0x28, 0x29, 0x33, 0x34, 0x35, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40,
	0x41, 0x42, 0x43, 0x44, 0x57, 0x58, 0xe037, 0x46, 0xe11d, 0xe052, 0xe047, 0xe049, 0xe053, 0xe04f, 0xe051, 0xe04d,
	0xe04b, 0xe050, 0xe048, 0x45, 0xe035, 0x37, 0x4a, 0x4e, 0xe01c, 0x4f, 0x50, 0x51, 0x4b, 0x4c, 0x4d, 0x47,
	0x48, 0x49, 0x52, 0x53, 0x56, 0xe05d, 0xe05e, 0x00,
};

/* usages 0xE0..0xE7: LCtrl LShift LAlt LGui RCtrl RShift RAlt RGui */
static const uint16_t kbd_set1_mod[8] = {0x1d, 0x2a, 0x38, 0xe05b, 0xe01d, 0x36, 0xe038, 0xe05c};

static uint32_t kbd_code(uint8_t usage) {
	if (usage < sizeof(kbd_set1) / sizeof(kbd_set1[0]))
		return kbd_set1[usage];
	if (usage >= 0xE0 && usage <= 0xE7)
		return kbd_set1_mod[usage - 0xE0];
	return 0;
}

/* Key events reach the keyboard queues from a kernel timer callback: those
 * run under the BKL (taken without spinning, or deferred to its owner).
 * This thread must not spin for the BKL itself: on core 0 that masks the
 * tick, timekeeping and every device interrupt while another core holds it. */
#define KBD_EVQ 128 /* power of two */
static uint32_t kbd_evq[KBD_EVQ];
static uint32_t kbd_evq_w, kbd_evq_r, kbd_evq_armed;

static void kbd_evq_flush(void* param) {
	(void)param;
	__atomic_store_n(&kbd_evq_armed, 0, __ATOMIC_RELEASE);
	uint32_t r = kbd_evq_r;
	uint32_t w = __atomic_load_n(&kbd_evq_w, __ATOMIC_ACQUIRE);
	AuInputMessage msg;
	memset(&msg, 0, sizeof(msg));
	msg.type = AU_INPUT_KEYBOARD;
	for (; r != w; r++) {
		msg.code = kbd_evq[r & (KBD_EVQ - 1)];
		AuDevWriteKybrd(&msg);
	}
	__atomic_store_n(&kbd_evq_r, r, __ATOMIC_RELEASE);
}

static void kbd_emit(uint8_t usage, bool down) {
	uint32_t code = kbd_code(usage);
	if (!code)
		return;
	if (!down)
		code = (code & 0xE000u) | (code & 0xFFu) | 0x80u;
	uint32_t w = kbd_evq_w;
	if (w - __atomic_load_n(&kbd_evq_r, __ATOMIC_ACQUIRE) >= KBD_EVQ)
		return;
	kbd_evq[w & (KBD_EVQ - 1)] = code;
	__atomic_store_n(&kbd_evq_w, w + 1, __ATOMIC_RELEASE);
	/* one pending flush at a time; a flush that already ran sees this event
	 * or clears the flag first so this arms a new one */
	if (!__atomic_exchange_n(&kbd_evq_armed, 1, __ATOMIC_ACQ_REL) &&
		AuroraTimerStart(1, kbd_evq_flush, NULL, -1) < 0)
		__atomic_store_n(&kbd_evq_armed, 0, __ATOMIC_RELEASE);
}

static void kbd_set_leds(hid_kbd_t* k) {
	uint8_t leds = k->leds;
	usb_control_msg(k->dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, HID_REQ_SET_REPORT,
					0x0200, k->ifnum, &leds, 1);
}

static bool kbd_has(const uint8_t* keys, uint8_t usage) {
	for (int i = 0; i < 6; i++)
		if (keys[i] == usage)
			return true;
	return false;
}

static void hid_kbd_report(hid_kbd_t* k, int len, uint64_t now) {
	const uint8_t* r = k->report;
	if (len < 8 || r[2] == 0x01) /* short, or ErrorRollOver: state unknown */
		return;
	uint8_t mods = r[0];
	const uint8_t* keys = r + 2;
	uint8_t changed = mods ^ k->mods;
	for (int i = 0; i < 8; i++)
		if (changed & (1u << i))
			kbd_emit((uint8_t)(0xE0 + i), (mods & (1u << i)) != 0);
	for (int i = 0; i < 6; i++) {
		if (k->keys[i] > 3 && !kbd_has(keys, k->keys[i])) {
			kbd_emit(k->keys[i], false);
			if (k->keys[i] == k->repeat)
				k->repeat = 0;
		}
	}
	uint8_t leds = k->leds;
	for (int i = 0; i < 6; i++) {
		uint8_t u = keys[i];
		if (u <= 3 || kbd_has(k->keys, u))
			continue;
		kbd_emit(u, true);
		if (u == 0x39)
			leds ^= KBD_LED_CAPS;
		else if (u == 0x53)
			leds ^= KBD_LED_NUM;
		else if (u == 0x47)
			leds ^= KBD_LED_SCROLL;
		else {
			k->repeat = u;
			k->repeat_ms = now + KBD_REPEAT_DELAY_MS;
		}
	}
	k->mods = mods;
	memcpy(k->keys, keys, 6);
	if (leds != k->leds) {
		k->leds = leds;
		kbd_set_leds(k);
	}
}

static void hid_kbd_attach(usb_device_t* dev, usb_interface_desc_t* intf, usb_endpoint_desc_t* ep) {
	if (hid_num_kbds >= HID_MAX_KEYBOARDS)
		return;
	uint8_t ifnum = intf->bInterfaceNumber;
	int ret = usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
							  HID_REQ_SET_PROTOCOL, 0, ifnum, NULL, 0);
	if (ret < 0)
		UARTDebugOut("[usb-hid]: device %d: keyboard SET_PROTOCOL(boot) failed (%d) \r\n",
					 dev->address, ret);
	/* reports only on change: key repeat is done here */
	usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, HID_REQ_SET_IDLE, 0,
					ifnum, NULL, 0);

	hid_kbd_t* k = &hid_kbds[hid_num_kbds++];
	memset(k, 0, sizeof(hid_kbd_t));
	k->dev = dev;
	k->ep = ep->bEndpointAddress & 0xF;
	k->ifnum = ifnum;
	k->mps = ep->wMaxPacketSize & 0x7FF;
	if (k->mps < 8 || k->mps > HID_REPORT_MAX)
		k->mps = 8;
	k->interval_ms = hid_interval_ms(dev->speed, ep->bInterval);
	dev->toggle_in[k->ep] = DWC2_PID_DATA0;
	kbd_set_leds(k);
	UARTDebugOut("[usb-hid]: device %d: keyboard, ep %d, %d bytes every %d ms \r\n", dev->address,
				 k->ep, k->mps, k->interval_ms);
}

static void hid_kbd_release_all(hid_kbd_t* k) {
	for (int i = 0; i < 6; i++)
		if (k->keys[i] > 3)
			kbd_emit(k->keys[i], false);
	for (int i = 0; i < 8; i++)
		if (k->mods & (1u << i))
			kbd_emit((uint8_t)(0xE0 + i), false);
	k->repeat = 0;
}

/* poll due keyboards and run key repeat, returns the next wake time */
static uint64_t hid_kbd_poll(uint64_t now, uint64_t next) {
	for (int i = 0; i < hid_num_kbds; i++) {
		hid_kbd_t* k = &hid_kbds[i];
		if (k->errors >= HID_MAX_ERRORS)
			continue;
		if (now >= k->next_poll_ms) {
			k->next_poll_ms = now + k->interval_ms;
			int ret = usb_interrupt_in(k->dev, k->ep, k->mps, k->report, k->mps);
			if (ret > 0) {
				k->errors = 0;
				hid_kbd_report(k, ret, now);
			} else if (ret < 0 && ++k->errors == HID_MAX_ERRORS) {
				UARTDebugOut("[usb-hid]: keyboard %d: giving up after errors (%d) \r\n",
							 k->dev->address, ret);
				k->repeat = 0;
			}
		}
		if (k->repeat && now >= k->repeat_ms) {
			kbd_emit(k->repeat, true);
			k->repeat_ms = now + KBD_REPEAT_RATE_MS;
		}
		if (k->next_poll_ms < next)
			next = k->next_poll_ms;
		if (k->repeat && k->repeat_ms < next)
			next = k->repeat_ms;
	}
	return next;
}

/* ------------------------------------------------------------------ */

/**
 * @brief usb_hid_attach -- set a mouse or a keyboard up
 */
void usb_hid_attach(usb_device_t* dev, usb_interface_desc_t* intf, usb_endpoint_desc_t* ep,
					uint16_t report_len) {
	uint8_t ifnum = intf->bInterfaceNumber;
	bool boot = intf->bInterfaceSubClass == HID_SUBCLASS_BOOT;
	/* some keyboards report the keyboard protocol without the boot subclass */
	if (intf->bInterfaceProtocol == HID_PROTOCOL_KEYBOARD) {
		hid_kbd_attach(dev, intf, ep);
		return;
	}
	if (hid_num_mice >= HID_MAX_MICE)
		return;

	hid_layout_t layout;
	bool parsed = false;
	if (report_len && report_len <= HID_REPORT_DESC_MAX) {
		int got = usb_control_msg(dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_INTERFACE,
								  USB_REQ_GET_DESCRIPTOR, USB_DT_REPORT << 8, ifnum, hid_desc_buf,
								  report_len);
		if (got > 0)
			parsed = hid_parse_mouse(hid_desc_buf, (uint32_t)got, &layout);
		else
			UARTDebugOut("[usb-hid]: device %d: no report descriptor (%d) \r\n", dev->address,
						 got);
	}

	if (parsed) {
		/* keep (or put) the device in report protocol: the layout above
		 * describes that protocol */
		if (boot)
			usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
							HID_REQ_SET_PROTOCOL, 1, ifnum, NULL, 0);
	} else if (boot && intf->bInterfaceProtocol == HID_PROTOCOL_MOUSE) {
		int ret = usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE,
								  HID_REQ_SET_PROTOCOL, 0, ifnum, NULL, 0);
		if (ret < 0)
			UARTDebugOut("[usb-hid]: device %d: SET_PROTOCOL(boot) failed (%d) \r\n",
						 dev->address, ret);
		hid_boot_layout(&layout);
	} else {
		return; /* not a mouse */
	}
	/* report only on change; some mice STALL SET_IDLE, which is harmless */
	usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_CLASS | USB_RECIP_INTERFACE, HID_REQ_SET_IDLE, 0,
					ifnum, NULL, 0);

	hid_mouse_t* m = &hid_mice[hid_num_mice++];
	memset(m, 0, sizeof(hid_mouse_t));
	m->dev = dev;
	m->ep = ep->bEndpointAddress & 0xF;
	m->mps = ep->wMaxPacketSize & 0x7FF;
	if (m->mps == 0 || m->mps > HID_REPORT_MAX)
		m->mps = 8;
	m->interval_ms = hid_interval_ms(dev->speed, ep->bInterval);
	m->layout = layout;
	dev->toggle_in[m->ep] = DWC2_PID_DATA0;
	UARTDebugOut("[usb-hid]: device %d: mouse, %s layout, ep %d, %d bytes every %d ms \r\n",
				 dev->address, parsed ? "report descriptor" : "boot", m->ep, m->mps,
				 m->interval_ms);
	/* UARTDebugOut takes at most 7 arguments after the format */
	UARTDebugOut("[usb-hid]:   report id %d, buttons @%d, x @%d/%d, y @%d/%d \r\n",
				 (int)layout.report_id, (int)layout.button[0].bit, (int)layout.x.bit,
				 (int)layout.x.size, (int)layout.y.bit, (int)layout.y.size);
	UARTDebugOut("[usb-hid]:   wheel @%d/%d \r\n", layout.wheel.valid ? (int)layout.wheel.bit : 0,
				 layout.wheel.valid ? (int)layout.wheel.size : 0);
}

static void hid_mouse_report(hid_mouse_t* m, int len) {
	const uint8_t* data = m->report;
	if (m->raw_logged < HID_LOG_RAW) {
		m->raw_logged++;
		UARTDebugOut("[usb-hid]: raw report (%d):", len);
		for (int i = 0; i < len && i < 12; i++)
			UARTDebugOut(" %x", data[i]);
		UARTDebugOut(" \r\n");
	}
	if (m->layout.report_id) {
		/* other report IDs (consumer keys, ...) are not for us */
		if (len < 1 || data[0] != m->layout.report_id)
			return;
		data++;
		len--;
	}

	uint8_t raw = 0;
	for (int b = 0; b < 3; b++)
		if (hid_get(data, len, &m->layout.button[b]))
			raw |= (uint8_t)(1u << b);
	int32_t dx = hid_get(data, len, &m->layout.x);
	int32_t dy = hid_get(data, len, &m->layout.y);
	int32_t wheel = hid_get(data, len, &m->layout.wheel);
	if (!dx && !dy && !wheel && raw == m->last_buttons)
		return;
	m->last_buttons = raw;

	int32_t w = (int32_t)AuConsoleGetScreenWidth();
	int32_t h = (int32_t)AuConsoleGetScreenHeight();
	if (w <= 0 || h <= 0) {
		w = 1024;
		h = 768;
	}
	hid_x += dx;
	hid_y += dy;
	if (hid_x < 0)
		hid_x = 0;
	if (hid_y < 0)
		hid_y = 0;
	if (hid_x >= w)
		hid_x = w - 1;
	if (hid_y >= h)
		hid_y = h - 1;

	uint8_t buttons = 0;
	if (raw & 0x01)
		buttons |= LEFT_CLICK;
	if (raw & 0x02)
		buttons |= RIGHT_CLICK;
	if (raw & 0x04)
		buttons |= MIDDLE_CLICK;
	if (wheel > 0)
		buttons |= MOUSE_SCROLL_UP;
	else if (wheel < 0)
		buttons |= MOUSE_SCROLL_DOWN;

	AuInputMessage msg;
	memset(&msg, 0, sizeof(msg));
	msg.type = AU_INPUT_MOUSE;
	msg.xpos = hid_x;
	msg.ypos = hid_y;
	msg.button_state = buttons;
	AuDevWriteMice(&msg);

	static uint32_t logged;
	if (logged < 16) {
		logged++;
		UARTDebugOut("[usb-hid]: pointer %d,%d buttons %x \r\n", hid_x, hid_y, buttons);
	}
}

/* mark the thread asleep; the next tick switches away from it */
static void hid_sleep_ms(uint64_t ms) {
	AuThread* self = AuGetCurrentThread();
	/* the hook is global, the host is not only driven from this thread: a
	 * process reading /dev/videoN waits through it too (a syscall), and so
	 * does the LLM weight loader reading a USB disk (a kernel thread). Only
	 * a syscall may switch away with AuSchedYieldMs; a kernel thread that
	 * does never comes back */
	if (self && (self->threadType & THREAD_LEVEL_USER)) {
		AuBKLReleaseAll();
		AuSchedYieldMs(ms);
		AuBKLReleaseAll();
		return;
	}
	if (!self)
		self = hid_thread;
	/* never wait holding the BKL: every syscall in the system needs it */
	AuBKLReleaseAll();
	AuSleepThread(self, ms);
	while (*(volatile uint8_t*)&self->state == THREAD_STATE_SLEEP)
		__asm__ volatile("wfi");
	/* the scheduler resumes kernel threads with one BKL level */
	AuBKLReleaseAll();
}

static void hid_poll_thread(uint64_t arg) {
	(void)arg;
	while (!hid_thread)
		__asm__ volatile("yield");
	/* the poller touches only the controller and the lock-free input
	 * ring: it runs without the BKL, so a USB transaction (a split
	 * transaction to a low speed mouse takes a millisecond or more) never
	 * blocks other processes' syscalls */
	AuBKLReleaseAll();
	/* enumeration on this thread (hot-plug) sleeps through its delays */
	dwc2_sleep_hook = hid_sleep_ms;
	UARTDebugOut("[usb-hid]: polling %d mouse(s), %d keyboard(s), %d MIDI port(s) \r\n",
				 hid_num_mice, hid_num_kbds, usb_midi_count());
	/* poll cost: every poll busy-waits on the controller (core 0) */
	uint64_t stat_since = dwc2_now_us(), stat_max = 0;
	uint32_t stat_slow = 0, stat_polls = 0;

	for (;;) {
		uint64_t now = dwc2_now_us() / 1000;
		uint64_t next = now + 1000;
		uint64_t hub_next = usb_hub_poll(now);
		if (hub_next < next)
			next = hub_next;
		for (int i = 0; i < hid_num_mice; i++) {
			hid_mouse_t* m = &hid_mice[i];
			if (m->errors >= HID_MAX_ERRORS)
				continue;
			if (now >= m->next_poll_ms) {
				m->next_poll_ms = now + m->interval_ms;
				/* a preemption since the last sleep hands back a level */
				AuBKLReleaseAll();
				uint64_t t0 = dwc2_now_us();
				int ret = usb_interrupt_in(m->dev, m->ep, m->mps, m->report, m->mps);
				uint64_t took = dwc2_now_us() - t0;
				stat_polls++;
				if (took > stat_max)
					stat_max = took;
				if (took > 2000)
					stat_slow++;
				if (ret > 0) {
					m->errors = 0;
					hid_mouse_report(m, ret);
				} else if (ret < 0) {
					if (++m->errors == HID_MAX_ERRORS)
						UARTDebugOut("[usb-hid]: device %d: giving up after errors (%d) \r\n",
									 m->dev->address, ret);
				}
			}
			if (m->next_poll_ms < next)
				next = m->next_poll_ms;
		}
		AuBKLReleaseAll();
		next = hid_kbd_poll(now, next);
		uint64_t midi_next = usb_midi_poll(now);
		if (midi_next < next)
			next = midi_next;
#ifdef USB_HOST_AUDIO
		/* a USB sound card: refill its isochronous transfers */
		uint64_t audio_next = usb_audio_poll(now);
		if (audio_next < next)
			next = audio_next;
#endif
		if (dwc2_now_us() - stat_since > 5000000) {
			if (stat_slow)
				UARTDebugOut("[usb-hid]: %d of %d polls over 2 ms (max %d us) \r\n", stat_slow,
							 stat_polls, stat_max);
			stat_since = dwc2_now_us();
			stat_max = 0;
			stat_slow = stat_polls = 0;
		}
		now = dwc2_now_us() / 1000;
		hid_sleep_ms(next > now ? next - now : 1);
	}
}

/* kernel timer callback, first ticks after the scheduler started */
static void hid_start_thread(void* param) {
	(void)param;
	if (hid_thread)
		return;
	hid_thread = AuCreateKthread(hid_poll_thread, AuGetRootPageTable(), (char*)"dwc2-hid");
	if (!hid_thread)
		UARTDebugOut("[usb-hid]: could not create the polling thread \r\n");
}

/**
 * @brief usb_hid_detach -- forget every mouse and keyboard on a device
 */
void usb_hid_detach(usb_device_t* dev) {
	for (int i = 0; i < hid_num_mice;) {
		if (hid_mice[i].dev != dev) {
			i++;
			continue;
		}
		if (hid_mice[i].last_buttons) {
			AuInputMessage msg;
			memset(&msg, 0, sizeof(msg));
			msg.type = AU_INPUT_MOUSE;
			msg.xpos = hid_x;
			msg.ypos = hid_y;
			AuDevWriteMice(&msg);
		}
		hid_mice[i] = hid_mice[--hid_num_mice];
	}
	for (int i = 0; i < hid_num_kbds;) {
		if (hid_kbds[i].dev != dev) {
			i++;
			continue;
		}
		hid_kbd_release_all(&hid_kbds[i]);
		hid_kbds[i] = hid_kbds[--hid_num_kbds];
	}
}

/**
 * @brief usb_hid_start -- start the poll thread: devices, and hub ports for
 * whatever connects later
 */
void usb_hid_start() {
	if (!hid_num_mice && !hid_num_kbds && !usb_midi_count() && !usb_hub_count())
		return;
	hid_x = (int32_t)AuConsoleGetScreenWidth() / 2;
	hid_y = (int32_t)AuConsoleGetScreenHeight() / 2;
	if (AuroraTimerStart(HID_START_DELAY_MS, hid_start_thread, NULL, -1) < 0)
		UARTDebugOut("[usb-hid]: no kernel timer free \r\n");
}
