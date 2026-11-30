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
#include <Drivers/video.h>
#include <Fs/vfs.h>
#include <Fs/Dev/devfs.h>
#include <Cred/group.h>
#include <Hal/sched.h>
#include <Sync/bkl.h>
#include <string.h>
#include "uvc.h"

/*
 * One camera = one VideoControl interface and the VideoStreaming
 * interface that carries its video. The streaming interface's alternate
 * setting 0 describes the formats and frame sizes (they become the modes
 * /dev/videoN lists); the other alternate settings each have one
 * isochronous endpoint with a different bandwidth. A camera that streams
 * over bulk has its bulk endpoint on alternate setting 0 instead.
 *
 * Starting a mode: probe and commit it (4.3.1.1), choose the smallest
 * alternate setting that carries the payload size the camera asked for,
 * and let the host start the endpoint. Frames are then cut out of the
 * payload stream by the header bits: FID toggles at every new frame, EOF
 * marks the last payload of one (2.4.3.3).
 */

#define UVC_READ_TIMEOUT_MS 1000
#define UVC_HOST_CAP_FALLBACK 1024
#define UVC_BULK_TD_MAX 4096

typedef struct {
	int used;
	int published;
	usb_device_t* dev;
	uint8_t vc_iface;
	uint8_t vs_iface;
	uint16_t bcd_uvc;
	uint8_t bulk;
	usb_endpoint_desc_t bulk_ep;
	uvc_alt_t alts[UVC_MAX_ALTS];
	int nalts;
	uvc_mode_t modes[UVC_MAX_MODES];
	int nmodes;
	char name[32];
	AuVFSNode node;

	/* one ioctl/read/close at a time */
	volatile int lock;

	/* streaming */
	usb_stream_t* stream;
	int mode;
	uint32_t interval;
	uint32_t max_frame;
	uint32_t payload;

	/* frame assembly, read() only */
	uint8_t synced;
	uint8_t fid_known;
	uint8_t last_fid;
	uint8_t in_frame;
	uint8_t fid;
	uint8_t done;
	uint32_t bulk_pos; /* bytes of the current bulk payload seen */
	uint32_t bulk_td;  /* bytes per bulk transfer */
	uint32_t sequence;
	uint8_t* out;
	uint32_t out_cap;
	uint32_t out_len;
	uint32_t out_flags;

	/* statistics, logged every few seconds */
	uint32_t st_frames, st_flagged, st_timeouts, st_since_ms;
} uvc_dev_t;

static uvc_dev_t uvc_devs[UVC_MAX_DEVICES];

static inline uint16_t le16(const uint8_t* p) {
	return (uint16_t)(p[0] | (p[1] << 8));
}

static inline uint32_t le32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void put_le32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t uvc_now_ms() {
	return (uint32_t)(dwc2_now_us() / 1000);
}

/*
 * The calling process entered the kernel holding the BKL. USB transfers
 * wait on hardware, and waiting holding the BKL stalls every syscall in
 * the system (Sync/bkl.h): drop it for the whole operation.
 */
static uint32_t uvc_enter(uvc_dev_t* u) {
	uint32_t depth = AuBKLReleaseAll();
	while (__atomic_exchange_n(&u->lock, 1, __ATOMIC_ACQUIRE))
		AuSchedYieldMs(1);
	return depth;
}

static void uvc_leave(uvc_dev_t* u, uint32_t depth) {
	__atomic_store_n(&u->lock, 0, __ATOMIC_RELEASE);
	while (depth--)
		AuBKLLock();
}

static const char* uvc_fourcc_name(uint32_t fourcc) {
	switch (fourcc) {
	case AU_VIDEO_FMT_MJPEG:
		return "MJPEG";
	case AU_VIDEO_FMT_YUYV:
		return "YUYV";
	case AU_VIDEO_FMT_NV12:
		return "NV12";
	case AU_VIDEO_FMT_H264:
		return "H264";
	default:
		return "other";
	}
}

/* a GUID format starts with the fourcc: YUY2, NV12, H264 ... */
static uint32_t uvc_guid_fourcc(const uint8_t* guid) {
	uint32_t f = le32(guid);
	if (f == AU_VIDEO_FOURCC('Y', 'U', 'Y', '2'))
		return AU_VIDEO_FMT_YUYV;
	if (f == AU_VIDEO_FMT_NV12 || f == AU_VIDEO_FMT_H264)
		return f;
	return AU_VIDEO_FMT_OTHER;
}

/* ------------------------------------------------------------------
 * Descriptors
 * ------------------------------------------------------------------ */

/* one frame descriptor: size, buffer size and frame intervals */
static void uvc_add_frame(uvc_dev_t* u, uint32_t fourcc, uint8_t format_index, const uint8_t* d,
						  uint8_t len, bool frame_based) {
	if (u->nmodes >= UVC_MAX_MODES || len < 26)
		return;
	uvc_mode_t* m = &u->modes[u->nmodes];
	m->fourcc = fourcc;
	m->format_index = format_index;
	m->frame_index = d[3];
	m->width = le16(&d[5]);
	m->height = le16(&d[7]);
	/* the frame based layout has no buffer size field (4.2.2.3) */
	uint32_t off_interval = frame_based ? 17 : 21;
	uint32_t off_type = frame_based ? 21 : 25;
	m->max_frame = frame_based ? 0 : le32(&d[17]);
	m->interval = le32(&d[off_interval]);
	uint8_t type = d[off_type];
	uint32_t first = off_type + (frame_based ? 5 : 1);
	m->min_interval = m->interval;
	if (type == 0) {
		if (first + 4 <= len)
			m->min_interval = le32(&d[first]); /* continuous: minimum first */
	} else {
		for (uint8_t i = 0; i < type && first + 4u * i + 4 <= len; i++) {
			uint32_t iv = le32(&d[first + 4u * i]);
			if (iv && iv < m->min_interval)
				m->min_interval = iv;
		}
	}
	if (!m->max_frame && fourcc != AU_VIDEO_FMT_OTHER)
		m->max_frame = (uint32_t)m->width * m->height * 2;
	u->nmodes++;
}

/*
 * The function's interfaces, as Linux's uvc_parse_control finds them: the
 * VideoControl interface and, from its header (bInCollection,
 * baInterfaceNr), the VideoStreaming interfaces that belong to it. A
 * camera may have several streaming interfaces (a second one for H.264 or
 * metadata); without a header list every streaming interface counts.
 */
#define UVC_MAX_VS 8

typedef struct {
	bool have_vc;
	uint8_t vc_iface;
	uint16_t bcd_uvc;
	uint8_t nvs;
	uint8_t vs[UVC_MAX_VS];
} uvc_function_t;

static void uvc_scan(const uint8_t* cfg, uint16_t total, uvc_function_t* f) {
	memset(f, 0, sizeof(uvc_function_t));
	int cur_class = 0, cur_sub = 0, cur_iface = -1;
	bool from_header = false;
	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		uint8_t type = cfg[off + 1];
		if (len < 2 || off + len > total)
			break;
		const uint8_t* d = &cfg[off];
		if (type == USB_DT_INTERFACE && len >= 9) {
			cur_iface = d[2];
			cur_class = d[5];
			cur_sub = d[6];
			if (cur_class == UVC_CLASS_VIDEO && cur_sub == UVC_SC_VIDEOCONTROL && !f->have_vc) {
				f->have_vc = true;
				f->vc_iface = (uint8_t)cur_iface;
			}
		} else if (type == UVC_CS_INTERFACE && len >= 12 && cur_class == UVC_CLASS_VIDEO &&
				   cur_sub == UVC_SC_VIDEOCONTROL && cur_iface == f->vc_iface &&
				   d[2] == UVC_VC_HEADER && !from_header) {
			f->bcd_uvc = le16(&d[3]);
			uint8_t n = d[11];
			for (uint8_t i = 0; i < n && 12 + i < len && f->nvs < UVC_MAX_VS; i++)
				f->vs[f->nvs++] = d[12 + i];
			from_header = f->nvs != 0;
		}
		off += len;
	}
	if (from_header)
		return;
	/* no list in the header: every streaming interface, in order */
	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		if (len < 2 || off + len > total)
			break;
		const uint8_t* d = &cfg[off];
		if (d[1] == USB_DT_INTERFACE && len >= 9 && d[3] == 0 && d[5] == UVC_CLASS_VIDEO &&
			d[6] == UVC_SC_VIDEOSTREAMING && f->nvs < UVC_MAX_VS)
			f->vs[f->nvs++] = d[2];
		off += len;
	}
}

/**
 * @brief uvc_parse -- modes and streaming endpoints of one VideoStreaming
 * interface (Linux uvc_parse_streaming): formats and frames are the class
 * specific descriptors of alternate setting 0, wherever they sit in it;
 * isochronous endpoints come from the other alternate settings, a bulk
 * one from setting 0
 */
static void uvc_parse(uvc_dev_t* u, const uint8_t* cfg, uint16_t total, uint8_t vs) {
	int cur_iface = -1, cur_alt = 0;
	uint32_t format_fourcc = 0;
	uint8_t format_index = 0;
	uvc_alt_t* last_alt = NULL;
	u->vs_iface = vs;
	u->nmodes = 0;
	u->nalts = 0;
	u->bulk = 0;

	for (uint16_t off = 0; off + 2 <= total;) {
		uint8_t len = cfg[off];
		uint8_t type = cfg[off + 1];
		if (len < 2 || off + len > total)
			break;
		const uint8_t* d = &cfg[off];
		if (type == USB_DT_INTERFACE && len >= 9) {
			cur_iface = d[2];
			cur_alt = d[3];
			last_alt = NULL;
		} else if (cur_iface != vs) {
			/* another interface */
		} else if (type == UVC_CS_INTERFACE && len >= 4 && cur_alt == 0) {
			switch (d[2]) {
			case UVC_VS_FORMAT_MJPEG:
				format_index = d[3];
				format_fourcc = AU_VIDEO_FMT_MJPEG;
				break;
			case UVC_VS_FORMAT_UNCOMPRESSED:
			case UVC_VS_FORMAT_FRAME_BASED:
				format_index = d[3];
				format_fourcc = len >= 21 ? uvc_guid_fourcc(&d[5]) : AU_VIDEO_FMT_OTHER;
				break;
			case UVC_VS_FRAME_MJPEG:
			case UVC_VS_FRAME_UNCOMPRESSED:
			case UVC_VS_FRAME_FRAME_BASED:
				if (format_index)
					uvc_add_frame(u, format_fourcc, format_index, d, len,
								  d[2] == UVC_VS_FRAME_FRAME_BASED);
				break;
			default:
				/* other formats (DV, MPEG2-TS, ...): their frames are not ours */
				if (d[2] == 0x0C || d[2] == 0x0A || d[2] == 0x12)
					format_index = 0;
				break;
			}
		} else if (type == USB_DT_ENDPOINT && len >= 7) {
			const usb_endpoint_desc_t* ep = (const usb_endpoint_desc_t*)d;
			uint8_t attr = ep->bmAttributes & 3;
			if (ep->bEndpointAddress & USB_DIR_IN) {
				if (attr == 2 && cur_alt == 0) {
					memcpy(&u->bulk_ep, ep, sizeof(usb_endpoint_desc_t));
					u->bulk = 1;
				} else if (attr == 1 && cur_alt != 0 && u->nalts < UVC_MAX_ALTS) {
					uvc_alt_t* a = &u->alts[u->nalts++];
					memcpy(&a->ep, ep, sizeof(usb_endpoint_desc_t));
					a->alt = (uint8_t)cur_alt;
					uint16_t w = le16(&d[4]);
					a->bytes = (uint32_t)(w & 0x7FF) * (1u + ((w >> 11) & 3));
					last_alt = a;
				}
			}
		} else if (type == UVC_DT_SS_EP_COMP && len >= 6 && last_alt) {
			/* SuperSpeed: bytes per interval come from the companion */
			uint16_t bpi = le16(&d[4]);
			if (bpi)
				last_alt->bytes = bpi;
			last_alt = NULL;
		}
		off += len;
	}
}

/* modes a viewer can decode (MJPEG, YUYV) */
static int uvc_usable_modes(uvc_dev_t* u) {
	int n = 0;
	for (int i = 0; i < u->nmodes; i++)
		if (u->modes[i].fourcc == AU_VIDEO_FMT_MJPEG || u->modes[i].fourcc == AU_VIDEO_FMT_YUYV)
			n++;
	return n;
}

/**
 * @brief uvc_choose -- the streaming interface to use: the first that can
 * stream MJPEG or YUYV, else the first that can stream at all
 * @return NULL on success, else why there is nothing to use
 */
static const char* uvc_choose(uvc_dev_t* u, const uint8_t* cfg, uint16_t total) {
	uvc_function_t f;
	uvc_scan(cfg, total, &f);
	if (!f.have_vc)
		return "no VideoControl interface";
	if (!f.nvs)
		return "no VideoStreaming interface";
	u->vc_iface = f.vc_iface;
	u->bcd_uvc = f.bcd_uvc;
	int fallback = -1;
	for (int i = 0; i < f.nvs; i++) {
		uvc_parse(u, cfg, total, f.vs[i]);
		UARTDebugOut("[uvc]: streaming interface %d: %d modes, %d alt settings%s \r\n", f.vs[i],
					 u->nmodes, u->nalts, u->bulk ? ", bulk" : "");
		if (!u->nmodes || (!u->bulk && !u->nalts))
			continue;
		if (uvc_usable_modes(u))
			return NULL;
		if (fallback < 0)
			fallback = i;
	}
	if (fallback >= 0) {
		uvc_parse(u, cfg, total, f.vs[fallback]);
		return NULL;
	}
	return "no streaming interface with modes and an IN endpoint";
}

/* product string, ASCII */
static void uvc_read_name(uvc_dev_t* u) {
	strcpy(u->name, "USB camera");
	uint8_t idx = u->dev->desc.iProduct;
	if (!idx)
		return;
	uint8_t buf[64];
	int n = usb_control_msg(u->dev, USB_DIR_IN | USB_TYPE_STANDARD | USB_RECIP_DEVICE,
							USB_REQ_GET_DESCRIPTOR, (uint16_t)((USB_DT_STRING << 8) | idx), 0x0409,
							buf, sizeof(buf));
	if (n < 4 || buf[1] != USB_DT_STRING)
		return;
	if (n > buf[0])
		n = buf[0];
	int j = 0;
	for (int i = 2; i + 1 < n && j < (int)sizeof(u->name) - 1; i += 2) {
		uint8_t c = buf[i];
		u->name[j++] = (buf[i + 1] == 0 && c >= 32 && c < 127) ? (char)c : '?';
	}
	u->name[j] = 0;
}

/* ------------------------------------------------------------------
 * Probe and commit
 * ------------------------------------------------------------------ */

static uint16_t uvc_probe_len(uvc_dev_t* u) {
	if (u->bcd_uvc >= 0x0150)
		return UVC_PROBE_LEN_15;
	if (u->bcd_uvc >= 0x0110)
		return UVC_PROBE_LEN_11;
	return UVC_PROBE_LEN_10;
}

static int uvc_vs_ctrl(uvc_dev_t* u, uint8_t req, uint8_t cs, uint8_t* buf, uint16_t len) {
	uint8_t rt = USB_TYPE_CLASS | USB_RECIP_INTERFACE | ((req & 0x80) ? USB_DIR_IN : USB_DIR_OUT);
	return usb_control_msg(u->dev, rt, req, (uint16_t)(cs << 8), u->vs_iface, buf, len);
}

/**
 * @brief uvc_negotiate -- probe a mode and commit what the camera agreed
 * to; fills max_frame and payload
 */
static int uvc_negotiate(uvc_dev_t* u, uvc_mode_t* m, uint32_t interval) {
	uint8_t p[UVC_PROBE_LEN_15];
	uint16_t len = uvc_probe_len(u);
	memset(p, 0, sizeof(p));
	/* start from the camera's own values, as Linux uvc_video_init does:
	 * the fields we leave alone (compression quality, UVC 1.5 bit depth
	 * and usage) must hold something the camera accepts */
	if (uvc_vs_ctrl(u, UVC_GET_DEF, UVC_VS_PROBE_CONTROL, p, len) < UVC_PROBE_LEN_10 &&
		uvc_vs_ctrl(u, UVC_GET_CUR, UVC_VS_PROBE_CONTROL, p, len) < UVC_PROBE_LEN_10)
		memset(p, 0, sizeof(p));
	/* the best quality the camera offers (Linux uvc_probe_video) */
	uint8_t pmax[UVC_PROBE_LEN_15];
	if (uvc_vs_ctrl(u, UVC_GET_MAX, UVC_VS_PROBE_CONTROL, pmax, len) >= UVC_PROBE_LEN_10) {
		p[12] = pmax[12];
		p[13] = pmax[13];
	}
	p[UVC_PROBE_HINT] = 1; /* keep dwFrameInterval */
	p[UVC_PROBE_HINT + 1] = 0;
	p[UVC_PROBE_FORMAT] = m->format_index;
	p[UVC_PROBE_FRAME] = m->frame_index;
	put_le32(&p[UVC_PROBE_INTERVAL], interval);

	int ret = uvc_vs_ctrl(u, UVC_SET_CUR, UVC_VS_PROBE_CONTROL, p, len);
	if (ret < 0) {
		/* UVC 1.0 cameras that call themselves 1.1 want the short form */
		if (len != UVC_PROBE_LEN_10) {
			len = UVC_PROBE_LEN_10;
			ret = uvc_vs_ctrl(u, UVC_SET_CUR, UVC_VS_PROBE_CONTROL, p, len);
		}
		if (ret < 0) {
			UARTDebugOut("[uvc]: probe SET_CUR failed (%d) \r\n", ret);
			return ret;
		}
	}
	ret = uvc_vs_ctrl(u, UVC_GET_CUR, UVC_VS_PROBE_CONTROL, p, len);
	if (ret < UVC_PROBE_LEN_10) {
		UARTDebugOut("[uvc]: probe GET_CUR failed (%d) \r\n", ret);
		return ret < 0 ? ret : USB_EIO;
	}
	ret = uvc_vs_ctrl(u, UVC_SET_CUR, UVC_VS_COMMIT_CONTROL, p, len);
	if (ret < 0) {
		UARTDebugOut("[uvc]: commit failed (%d) \r\n", ret);
		return ret;
	}
	u->interval = le32(&p[UVC_PROBE_INTERVAL]);
	u->max_frame = le32(&p[UVC_PROBE_MAX_FRAME]);
	u->payload = le32(&p[UVC_PROBE_MAX_PAYLOAD]);
	/* some cameras leave these 0: the descriptor's buffer size is an
	 * upper bound */
	if (!u->max_frame || u->max_frame > 64u * 1024 * 1024)
		u->max_frame = m->max_frame;
	return USB_OK;
}

/* ------------------------------------------------------------------
 * Streaming
 * ------------------------------------------------------------------ */

static void uvc_stop(uvc_dev_t* u) {
	if (!u->stream)
		return;
	usb_stream_close(u->stream);
	u->stream = NULL;
	UARTDebugOut("[uvc]: %s: stopped \r\n", u->node.filename);
}

/* order alternate settings by bandwidth, smallest first */
static void uvc_sort_alts(uvc_dev_t* u) {
	for (int i = 1; i < u->nalts; i++) {
		uvc_alt_t a = u->alts[i];
		int j = i - 1;
		while (j >= 0 && u->alts[j].bytes > a.bytes) {
			u->alts[j + 1] = u->alts[j];
			j--;
		}
		u->alts[j + 1] = a;
	}
}

static int uvc_start(uvc_dev_t* u, AuVideoStart* req) {
	if (req->mode >= (uint32_t)u->nmodes)
		return -1;
	uvc_stop(u);
	uvc_mode_t* m = &u->modes[req->mode];
	uint32_t interval = req->interval ? req->interval : m->interval;
	int neg = uvc_negotiate(u, m, interval);
	if (neg != USB_OK)
		return neg < 0 ? neg - 1000 : -1000; /* -1000 - USB error: negotiation */

	if (u->bulk) {
		/* bulk transfers of up to one payload, whole packets, at most a
		 * page: a payload larger than that spans several transfers */
		uint16_t mps = u->bulk_ep.wMaxPacketSize & 0x7FF;
		uint32_t td = u->payload ? u->payload : UVC_BULK_TD_MAX;
		if (td > UVC_BULK_TD_MAX)
			td = UVC_BULK_TD_MAX;
		if (mps && td % mps)
			td = (td / mps + (td > mps ? 0 : 1)) * mps;
		u->bulk_td = td;
		u->stream = usb_stream_open(u->dev, u->vs_iface, 0, &u->bulk_ep, td);
	} else {
		/* the smallest alternate setting that carries the payload, else the
		 * largest the host can run; on failure try the ones below it */
		uint32_t cap = usb_stream_max_iso(u->dev);
		if (!cap)
			cap = UVC_HOST_CAP_FALLBACK;
		int pick = -1;
		for (int i = 0; i < u->nalts; i++) {
			if (u->alts[i].bytes > cap)
				break;
			pick = i;
			if (u->alts[i].bytes >= u->payload)
				break;
		}
		for (int i = pick; i >= 0 && !u->stream; i--) {
			u->stream = usb_stream_open(u->dev, u->vs_iface, u->alts[i].alt, &u->alts[i].ep,
										u->alts[i].bytes);
			if (u->stream)
				UARTDebugOut("[uvc]: %s: alternate setting %d, %d bytes per interval \r\n",
							 u->node.filename, u->alts[i].alt, u->alts[i].bytes);
		}
	}
	if (!u->stream) {
		UARTDebugOut("[uvc]: %s: could not start the stream \r\n", u->node.filename);
		return -2000; /* no alternate setting / endpoint could be started */
	}
	u->mode = (int)req->mode;
	u->synced = 0;
	u->fid_known = 0;
	u->in_frame = 0;
	u->bulk_pos = 0;
	u->sequence = 0;
	req->interval = u->interval;
	req->max_frame_bytes = u->max_frame;
	req->payload_bytes = u->payload;
	UARTDebugOut("[uvc]: %s: %s %dx%d, interval %d, frame %d bytes, payload %d \r\n",
				 u->node.filename, uvc_fourcc_name(m->fourcc), m->width, m->height, u->interval,
				 u->max_frame, u->payload);
	return 0;
}

/* a frame is complete: the read() returns it */
static void uvc_frame_end(uvc_dev_t* u) {
	u->in_frame = 0;
	u->sequence++;
	if (u->out_len)
		u->done = 1;
	else
		u->out_flags = 0; /* an empty frame is not worth returning */
}

/* append frame data to the reader's buffer */
static void uvc_frame_data(uvc_dev_t* u, const uint8_t* data, uint32_t n) {
	if (u->out_len + n > u->out_cap) {
		u->out_flags |= AU_VIDEO_FRAME_TRUNCATED;
		n = u->out_cap - u->out_len;
	}
	if (n) {
		memcpy(u->out + u->out_len, data, n);
		u->out_len += n;
	}
}

/**
 * @brief uvc_payload -- one completed transfer: an isochronous transfer
 * is one payload, a bulk payload may span several transfers
 */
static int uvc_payload(void* arg, const uint8_t* data, uint32_t len, int status) {
	uvc_dev_t* u = (uvc_dev_t*)arg;
	if (status < 0) {
		/* lost data: the frame being built is damaged; between frames the
		 * next boundary is unknown, wait for one */
		if (u->in_frame) {
			u->out_flags |= AU_VIDEO_FRAME_ERROR;
		} else {
			u->synced = 0;
			u->fid_known = 0;
		}
		u->bulk_pos = 0;
		return USB_STREAM_NEXT;
	}

	const uint8_t* body = data;
	uint32_t body_len = len;
	uint8_t bfh = 0;
	bool header = !u->bulk || u->bulk_pos == 0;
	if (u->bulk) {
		/* a short transfer or the full payload size ends the payload */
		uint32_t pos = u->bulk_pos + len;
		u->bulk_pos = (len < u->bulk_td || (u->payload && pos >= u->payload)) ? 0 : pos;
	}

	if (header) {
		if (len < 2)
			return USB_STREAM_NEXT; /* nothing this interval */
		uint8_t hle = data[0];
		bfh = data[1];
		if (hle < 2 || hle > len) {
			u->bulk_pos = 0;
			return USB_STREAM_NEXT; /* not a payload header */
		}
		uint8_t fid = bfh & UVC_PH_FID;

		if (!u->synced) {
			/* joined mid frame: wait for the first frame boundary, an EOF or
			 * a FID change */
			if (!u->fid_known) {
				u->fid_known = 1;
				u->last_fid = fid;
				if (bfh & UVC_PH_EOF)
					u->synced = 1;
				return USB_STREAM_NEXT;
			}
			if (fid == u->last_fid) {
				if (bfh & UVC_PH_EOF)
					u->synced = 1;
				return USB_STREAM_NEXT;
			}
			u->synced = 1;
		}
		u->last_fid = fid;

		if (u->in_frame && fid != u->fid) {
			/* the last frame ended without EOF: this payload opens the next
			 * one, keep it for the next read() */
			uvc_frame_end(u);
			if (u->done)
				return USB_STREAM_KEEP;
		}
		if (!u->in_frame) {
			u->in_frame = 1;
			u->fid = fid;
		}
		if (bfh & UVC_PH_ERR)
			u->out_flags |= AU_VIDEO_FRAME_ERROR;
		body = data + hle;
		body_len = len - hle;
	} else if (!u->in_frame) {
		return USB_STREAM_NEXT; /* rest of a payload we did not start */
	}

	uvc_frame_data(u, body, body_len);
	if (header && (bfh & UVC_PH_EOF)) {
		uvc_frame_end(u);
		if (u->done)
			return USB_STREAM_STOP;
	}
	return USB_STREAM_NEXT;
}

/* ------------------------------------------------------------------
 * /dev/videoN
 * ------------------------------------------------------------------ */

static uvc_dev_t* uvc_from_node(AuVFSNode* a, AuVFSNode* b) {
	for (int i = 0; i < UVC_MAX_DEVICES; i++) {
		AuVFSNode* n = &uvc_devs[i].node;
		if (n == a || n == b)
			return &uvc_devs[i];
	}
	uvc_dev_t* u = b ? (uvc_dev_t*)b->private_data : NULL;
	if (!u && a)
		u = (uvc_dev_t*)a->private_data;
	if (u < &uvc_devs[0] || u >= &uvc_devs[UVC_MAX_DEVICES])
		return NULL;
	return u;
}

static size_t uvc_read(AuVFSNode* fs, AuVFSNode* file, uint64_t* buffer, uint32_t length) {
	uvc_dev_t* u = uvc_from_node(fs, file);
	if (!u || !buffer || length <= sizeof(AuVideoFrame))
		return 0;
	uint32_t depth = uvc_enter(u);
	size_t ret = 0;
	if (u->used && u->stream) {
		u->out = (uint8_t*)buffer + sizeof(AuVideoFrame);
		u->out_cap = length - (uint32_t)sizeof(AuVideoFrame);
		u->out_len = 0;
		u->out_flags = 0;
		u->done = 0;
		/* a frame half built by a read() that gave up is lost */
		if (u->in_frame) {
			u->in_frame = 0;
			u->synced = 0;
		}
		uint32_t start = uvc_now_ms();
		while (!u->done) {
			int n = usb_stream_reap(u->stream, uvc_payload, u);
			if (n < 0 || u->done)
				break;
			if (uvc_now_ms() - start > UVC_READ_TIMEOUT_MS)
				break;
			if (n == 0)
				AuSchedYieldMs(1);
		}
		uint32_t now = uvc_now_ms();
		if (u->done) {
			u->st_frames++;
			if (u->out_flags)
				u->st_flagged++;
		} else {
			u->st_timeouts++;
		}
		if (now - u->st_since_ms > 2000) {
			UARTDebugOut("[uvc]: %s: %d frames (%d flagged), %d reads without a frame in %d ms \r\n",
						 u->node.filename, u->st_frames, u->st_flagged, u->st_timeouts,
						 now - u->st_since_ms);
			u->st_frames = u->st_flagged = u->st_timeouts = 0;
			u->st_since_ms = now;
		}
		if (u->done) {
			AuVideoFrame* f = (AuVideoFrame*)buffer;
			f->bytes = u->out_len;
			f->flags = u->out_flags;
			f->sequence = u->sequence;
			f->time_ms = uvc_now_ms();
			ret = sizeof(AuVideoFrame) + u->out_len;
		} else if (u->in_frame) {
			u->in_frame = 0;
			u->synced = 0;
		}
	}
	uvc_leave(u, depth);
	return ret;
}

static int uvc_ioctl(AuVFSNode* file, int code, void* arg) {
	uvc_dev_t* u = uvc_from_node(file, NULL);
	if (!u)
		return -1;
	int ret = 0;
	uint32_t depth = uvc_enter(u);
	switch (code) {
	case AU_VIDEO_IOCODE_GET_INFO: {
		AuVideoInfo* info = (AuVideoInfo*)arg;
		if (!info) {
			ret = -1;
			break;
		}
		memset(info, 0, sizeof(AuVideoInfo));
		memcpy(info->name, u->name, sizeof(info->name));
		info->vendor = u->dev ? u->dev->desc.idVendor : 0;
		info->product = u->dev ? u->dev->desc.idProduct : 0;
		info->modes = (uint32_t)u->nmodes;
		info->streaming = u->stream != NULL;
		info->transfer = u->bulk ? AU_VIDEO_XFER_BULK : AU_VIDEO_XFER_ISOC;
		break;
	}
	case AU_VIDEO_IOCODE_GET_MODE: {
		AuVideoMode* mode = (AuVideoMode*)arg;
		if (!mode || mode->index >= (uint32_t)u->nmodes) {
			ret = -1;
			break;
		}
		uvc_mode_t* m = &u->modes[mode->index];
		mode->fourcc = m->fourcc;
		mode->width = m->width;
		mode->height = m->height;
		mode->interval = m->interval;
		mode->min_interval = m->min_interval;
		mode->max_frame_bytes = m->max_frame;
		break;
	}
	case AU_VIDEO_IOCODE_START:
		ret = (u->used && arg) ? uvc_start(u, (AuVideoStart*)arg) : -1;
		break;
	case AU_VIDEO_IOCODE_STOP:
		uvc_stop(u);
		break;
	default:
		ret = -1;
		break;
	}
	uvc_leave(u, depth);
	return ret;
}

/* the reader went away: nobody will take the frames */
static int uvc_close(AuVFSNode* fs, AuVFSNode* file) {
	uvc_dev_t* u = uvc_from_node(fs, file);
	if (!u)
		return 0;
	uint32_t depth = uvc_enter(u);
	uvc_stop(u);
	uvc_leave(u, depth);
	return 0;
}

static void uvc_publish(uvc_dev_t* u, int index) {
	if (u->published)
		return;
	AuVFSNode* dev = AuVFSFind((char*)"/dev");
	if (!dev) {
		UARTDebugOut("[uvc]: no /dev, %s not published \r\n", u->node.filename);
		return;
	}
	AuVFSNode* n = &u->node;
	memset(n, 0, sizeof(AuVFSNode));
	memcpy(n->filename, "video0", 7);
	n->filename[5] = (char)('0' + index);
	n->flags = FS_FLAG_DEVICE;
	n->mode = 0666;
	/* applications run as an ordinary user: devfs grants a non-root
	 * process a node by group only, the world group as /dev/graph has */
	n->gid = AuCredGetGroupID(AURORA_GID_MISC_WORLD);
	n->device = dev;
	n->private_data = u;
	n->read = uvc_read;
	n->iocontrol = uvc_ioctl;
	n->close = uvc_close;
	char path[8] = "/video0";
	path[6] = (char)('0' + index);
	AuDevFSAddFile(dev, path, n);
	u->published = 1;
	UARTDebugOut("[uvc]: node %s added to devfs, group %d \r\n", n->filename, n->gid);
}

/* ------------------------------------------------------------------
 * Attach / detach
 * ------------------------------------------------------------------ */

int uvc_probe(usb_device_t* dev, const uint8_t* cfg, uint16_t total) {
	/* a slot that kept its /dev node from an earlier plug comes first */
	int index = -1;
	for (int i = 0; i < UVC_MAX_DEVICES && index < 0; i++)
		if (!uvc_devs[i].used && uvc_devs[i].published)
			index = i;
	for (int i = 0; i < UVC_MAX_DEVICES && index < 0; i++)
		if (!uvc_devs[i].used)
			index = i;
	if (index < 0)
		return 0;

	uvc_dev_t* u = &uvc_devs[index];
	int published = u->published;
	AuVFSNode node = u->node;
	memset(u, 0, sizeof(uvc_dev_t));
	u->published = published;
	u->node = node;
	u->dev = dev;
	/* a device without a video function says nothing */
	bool video = false;
	for (uint16_t off = 0; off + 9 <= total && cfg[off] >= 2; off += cfg[off])
		if (cfg[off + 1] == USB_DT_INTERFACE && cfg[off + 5] == UVC_CLASS_VIDEO)
			video = true;
	if (!video)
		return 0;
	const char* why = uvc_choose(u, cfg, total);
	if (why) {
		AuTextOut("[uvc]: camera %x:%x not used: %s (config %d bytes) \r\n", dev->desc.idVendor,
				  dev->desc.idProduct, why, total);
		return 0;
	}
	uvc_sort_alts(u);
	uvc_read_name(u);
	/* streaming interface idle until a mode is started */
	usb_control_msg(dev, USB_DIR_OUT | USB_TYPE_STANDARD | USB_RECIP_INTERFACE, 11 /* SET_INTERFACE */,
					0, u->vs_iface, NULL, 0);
	u->used = 1;
	uvc_publish(u, index);

	AuTextOut("[uvc]: /dev/video%d: %s (%x:%x), UVC %x, %d modes, %s \r\n", index, u->name,
			  dev->desc.idVendor, dev->desc.idProduct, u->bcd_uvc, u->nmodes,
			  u->bulk ? "bulk" : "isochronous");
	for (int i = 0; i < u->nmodes; i++) {
		uvc_mode_t* m = &u->modes[i];
		UARTDebugOut("[uvc]:   mode %d: %s %dx%d, interval %d (min %d), %d bytes \r\n", i,
					 uvc_fourcc_name(m->fourcc), m->width, m->height, m->interval,
					 m->min_interval, m->max_frame);
	}
	for (int i = 0; i < u->nalts; i++)
		UARTDebugOut("[uvc]:   alt %d: ep %x, %d bytes per interval \r\n", u->alts[i].alt,
					 u->alts[i].ep.bEndpointAddress, u->alts[i].bytes);
	return 1;
}

void uvc_detach(usb_device_t* dev) {
	for (int i = 0; i < UVC_MAX_DEVICES; i++) {
		uvc_dev_t* u = &uvc_devs[i];
		if (!u->used || u->dev != dev)
			continue;
		uint32_t depth = uvc_enter(u);
		uvc_stop(u);
		u->used = 0;
		u->dev = NULL;
		uvc_leave(u, depth);
		UARTDebugOut("[uvc]: /dev/video%d unplugged \r\n", i);
	}
}

int uvc_count() {
	int n = 0;
	for (int i = 0; i < UVC_MAX_DEVICES; i++)
		if (uvc_devs[i].used)
			n++;
	return n;
}
