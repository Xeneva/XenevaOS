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
 * Video Player: an MP4 file (H.264 video, AAC audio) in a window.
 *
 *   video  the i.MX8M Plus G1 decoder through /dev/vpu (vpudec.cpp) when
 *          there is one; otherwise h264bsd on the CPU (Baseline profile
 *          only). Pictures are converted to BGRA with NEON and scaled to
 *          the window by the 2D GPU (ChGpuStretchOver), else by the CPU.
 *   audio  AAC (libhelix) on a thread of its own, converted to what
 *          /dev/sound plays (48 kHz stereo, 16 bit, 4096 byte blocks);
 *          the sound card's pace is the audio clock.
 *
 * The sound card is the master clock: a picture is shown when the audio
 * that goes with it is being heard (the k-th picture in display order
 * takes the k-th sample's time, which holds for constant frame rate
 * files); pictures already late are decoded but not shown. The card
 * (imx8snd) holds at most AUDIO_QUEUE_PERIODS blocks of 1024 frames and a
 * write waits for room, so right after a write that waited, the card has
 * played exactly what was written minus that queue; between writes the
 * clock runs on, never past what was written (an audio stall holds the
 * picture instead of letting the two drift apart for good). Files without
 * sound run on the wall clock. Space pauses, the window's close button
 * ends playback.
 *
 * Usage: vidplr.exe [file.mp4]   (default /test.mp4)
 */

#define MINIMP4_IMPLEMENTATION 1
#include "minimp4.h"
#include <xe_neon.h>
#include <chitralekha.h>
#include <chgpu.h>
#include <keycode.h>
#include <widgets/window.h>
#include <widgets/base.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/iocodes.h>
#include <sys/_keipcpostbox.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
extern "C" {
#include "h264bsd/h264bsd_decoder.h"
#include "libhelix-aac/aacdec.h"
}
#include "vpudec.h"

#define PAD_Y CHITRALEKHA_WINDOW_DEFAULT_PAD_Y
#define VIEW_X 1

static ChitralekhaApp* app;
static ChWindow* mainWin;
static ChFont* font;
static int view_w = 640, view_h = 360;
static const char* path = "/test.mp4";
static volatile bool quit;
static volatile bool paused;
static volatile uint64_t start_us;  /* the shared clock's zero, 0: not started */
static volatile uint64_t paused_at; /* when the pause began */
static char status_text[96];

static inline uint64_t now_us() {
	uint64_t cnt, frq;
	__asm__ volatile("isb\n mrs %0, cntvct_el0" : "=r"(cnt));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frq));
	return (cnt / frq) * 1000000ULL + ((cnt % frq) * 1000000ULL) / frq;
}

/* the audio clock, kept by the audio thread (see the top) */
#define AUDIO_QUEUE_PERIODS 5
#define AUDIO_RATE 48000ULL
static volatile bool audio_live;
static volatile bool audio_expected; /* the file has sound and a thread plays it */
static volatile uint64_t audio_anchor_us; /* played position at audio_anchor_at */
static volatile uint64_t audio_anchor_at;
static volatile uint64_t audio_written_us; /* everything written so far */

static uint64_t audio_clock() {
	uint64_t c = audio_anchor_us + (now_us() - audio_anchor_at);
	uint64_t w = audio_written_us;
	return c > w ? w : c;
}

/* the clock: microseconds of playback so far (frozen while paused) */
static uint64_t clock_us() {
	if (audio_live)
		return audio_clock();
	uint64_t s = start_us;
	if (!s)
		return 0;
	return (paused ? paused_at : now_us()) - s;
}

static void clock_start() {
	uint64_t zero = 0;
	__atomic_compare_exchange_n(&start_us, &zero, now_us(), false, __ATOMIC_SEQ_CST,
								__ATOMIC_SEQ_CST);
}

/* ---- the file ---- */

typedef struct {
	FILE* f;
	MP4D_demux_t mp4;
	int video, audio;
} Movie;

static int mp4_read(int64_t offset, void* buffer, size_t size, void* token) {
	FILE* f = (FILE*)token;
	if (fseek(f, (long)offset, SEEK_SET) != 0)
		return 1;
	size_t got = fread(buffer, 1, size, f);
	if (got != size) {
		if (!got)
			return 1;
		memset((uint8_t*)buffer + got, 0, size - got);
	}
	return 0;
}

static bool movie_open(Movie* m, const char* p) {
	memset(m, 0, sizeof(*m));
	m->video = m->audio = -1;
	m->f = fopen(p, "rb");
	if (!m->f)
		return false;
	fseek(m->f, 0, SEEK_END);
	int64_t size = ftell(m->f);
	fseek(m->f, 0, SEEK_SET);
	if (!MP4D_open(&m->mp4, mp4_read, m->f, size)) {
		fclose(m->f);
		m->f = NULL;
		return false;
	}
	for (int i = 0; i < (int)m->mp4.track_count; i++) {
		unsigned type = m->mp4.track[i].object_type_indication;
		if (type == MP4_OBJECT_TYPE_AVC && m->video < 0)
			m->video = i;
		if (type == MP4_OBJECT_TYPE_AUDIO_ISO_IEC_14496_3 && m->audio < 0)
			m->audio = i;
	}
	return true;
}

static void movie_close(Movie* m) {
	if (!m->f)
		return;
	MP4D_close(&m->mp4);
	fclose(m->f);
	m->f = NULL;
}

/* ---- pictures to the window ---- */

static const int16_t kYMul = 74;	/* 1.164 * 64 */
static const int16_t kRVMul = 102;	/* 1.596 * 64 */
static const int16_t kGUMul = -25;	/* -0.391 * 64 */
static const int16_t kGVMul = -52;	/* -0.813 * 64 */
static const int16_t kBUMul = 129;	/* 2.018 * 64 */

/* two rows of 16 pixels: BT.601 limited range YUV to BGRA */
static inline void yuv_16x2(const uint8_t* y0, const uint8_t* y1, uint8x8_t u8v, uint8x8_t v8v,
							uint8_t* d0, uint8_t* d1) {
	int16x8_t u16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(u8v)), vdupq_n_s16(128));
	int16x8_t v16 = vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(v8v)), vdupq_n_s16(128));
	int16x8_t rd = vshrq_n_s16(vmulq_s16(v16, vdupq_n_s16(kRVMul)), 6);
	int16x8_t gd = vshrq_n_s16(
		vaddq_s16(vmulq_s16(u16, vdupq_n_s16(kGUMul)), vmulq_s16(v16, vdupq_n_s16(kGVMul))), 6);
	int16x8_t bd = vshrq_n_s16(vmulq_s16(u16, vdupq_n_s16(kBUMul)), 6);
	int16x8x2_t rd2 = vzipq_s16(rd, rd), gd2 = vzipq_s16(gd, gd), bd2 = vzipq_s16(bd, bd);
	const uint8_t* ys[2] = {y0, y1};
	uint8_t* ds[2] = {d0, d1};
	uint8x8_t alpha = vdup_n_u8(0xFF);
	for (int r = 0; r < 2; r++) {
		uint8x16_t y8 = vld1q_u8(ys[r]);
		int16x8_t yl = vshrq_n_s16(
			vmulq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(y8))), vdupq_n_s16(16)),
					  vdupq_n_s16(kYMul)),
			6);
		int16x8_t yh = vshrq_n_s16(
			vmulq_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vget_high_u8(y8))), vdupq_n_s16(16)),
					  vdupq_n_s16(kYMul)),
			6);
		uint8x8x4_t lo = {{vqmovun_s16(vaddq_s16(yl, bd2.val[0])), vqmovun_s16(vaddq_s16(yl, gd2.val[0])),
						   vqmovun_s16(vaddq_s16(yl, rd2.val[0])), alpha}};
		uint8x8x4_t hi = {{vqmovun_s16(vaddq_s16(yh, bd2.val[1])), vqmovun_s16(vaddq_s16(yh, gd2.val[1])),
						   vqmovun_s16(vaddq_s16(yh, rd2.val[1])), alpha}};
		vst4_u8(ds[r], lo);
		vst4_u8(ds[r] + 32, hi);
	}
}

/* NV12 (interleaved chroma), width a multiple of 16, height of 2 */
static void nv12_to_bgra(const uint8_t* y, const uint8_t* uv, int stride, uint32_t* dst, int w, int h) {
	for (int row = 0; row < h; row += 2) {
		const uint8_t* y0 = y + (size_t)row * stride;
		const uint8_t* c = uv + (size_t)(row / 2) * stride;
		uint8_t* d0 = (uint8_t*)(dst + (size_t)row * w);
		for (int col = 0; col < w; col += 16) {
			uint8x8x2_t ch = vld2_u8(c + col);
			yuv_16x2(y0 + col, y0 + stride + col, ch.val[0], ch.val[1], d0 + col * 4,
					 d0 + (size_t)w * 4 + col * 4);
		}
	}
}

/* I420 (planar chroma), as h264bsd gives it */
static void i420_to_bgra(const uint8_t* y, const uint8_t* u, const uint8_t* v, int w, int h,
						 uint32_t* dst) {
	for (int row = 0; row < h; row += 2) {
		const uint8_t* y0 = y + (size_t)row * w;
		uint8_t* d0 = (uint8_t*)(dst + (size_t)row * w);
		for (int col = 0; col < w; col += 16)
			yuv_16x2(y0 + col, y0 + w + col, vld1_u8(u + (size_t)(row / 2) * (w / 2) + col / 2),
					 vld1_u8(v + (size_t)(row / 2) * (w / 2) + col / 2), d0 + col * 4,
					 d0 + (size_t)w * 4 + col * 4);
	}
}

static uint32_t* rgb;		/* the picture as BGRA, coded size */
static int rgb_w, rgb_h;
static bool gpu_scale = true;
static int shown, dropped;

static bool rgb_size(int w, int h) {
	if (rgb && rgb_w == w && rgb_h == h)
		return true;
	free(rgb);
	rgb = (uint32_t*)malloc((size_t)w * h * 4);
	rgb_w = w;
	rgb_h = h;
	return rgb != NULL;
}

/* the visible part of the BGRA picture, fitted into the view */
static void present(int cx, int cy, int cw, int ch) {
	ChCanvas* canv = mainWin->canv;
	int pitch = (int)canv->canvasWidth;
	uint32_t* view = canv->buffer + (size_t)PAD_Y * pitch + VIEW_X;
	/* letterbox: the largest rectangle of the picture's shape */
	int dw = view_w, dh = (int)((int64_t)view_w * ch / cw);
	if (dh > view_h) {
		dh = view_h;
		dw = (int)((int64_t)view_h * cw / ch);
	}
	int dx = (view_w - dw) / 2, dy = (view_h - dh) / 2;
	const uint32_t* src = rgb + (size_t)cy * rgb_w + cx;
	bool done = false;
	if (gpu_scale) {
		ChGpuSurface d = {view, view_w, view_h, pitch};
		ChGpuSurface s = {(uint32_t*)src, cw, ch, rgb_w};
		done = ChGpuStretchOver(&d, dx, dy, dw, dh, &s);
		if (!done)
			gpu_scale = false;
	}
	if (!done) {
		static int xmap[4096];
		for (int x = 0; x < dw && x < 4096; x++)
			xmap[x] = (int)((int64_t)x * cw / dw);
		for (int y = 0; y < dh; y++) {
			const uint32_t* srow = src + (size_t)((int64_t)y * ch / dh) * rgb_w;
			uint32_t* drow = view + (size_t)(dy + y) * pitch + dx;
			for (int x = 0; x < dw && x < 4096; x++)
				drow[x] = srow[xmap[x]];
		}
	}
	if (font && status_text[0]) {
		ChFontSetSize(font, 12);
		ChFontDrawText(canv, font, status_text, VIEW_X + 8, PAD_Y + 16, 12, 0xFFFFFFFF);
	}
	ChWindowUpdate(mainWin, VIEW_X, PAD_Y, view_w, view_h, false, true);
}

/* ---- window events ---- */

static void window_close(ChWindow* win, ChWinGlobalControl* ctl) {
	(void)ctl;
	quit = true;
	ChWindowCloseWindow(win);
}

static void toggle_pause() {
	if (!paused) {
		paused_at = now_us();
		paused = true;
	} else {
		if (start_us)
			start_us += now_us() - paused_at;
		paused = false;
	}
}

static void poll_events() {
	PostEvent e;
	memset(&e, 0, sizeof(e));
	while (_KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e) != POSTBOX_NO_EVENT) {
		switch (e.type) {
		case DEODHAI_REPLY_MOUSE_EVENT:
			if (e.dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
				ChWindow* mw = ChGetWindowByHandle(mainWin, e.dword4);
				ChWindowHandleMouse(mw, e.dword, e.dword2, e.dword3);
			}
			break;
		case DEODHAI_REPLY_KEY_EVENT:
			if (e.dword == KEY_SPACE)
				toggle_pause();
			break;
		case DEODHAI_REPLY_FOCUS_CHANGED: {
			ChWindow* fw = ChGetWindowByHandle(mainWin, e.dword2);
			ChWindowHandleFocus(fw, e.dword, e.dword2);
			break;
		}
		default:
			break;
		}
		memset(&e, 0, sizeof(e));
	}
}

/* sleep until the playback clock reaches t (false: quit meanwhile) */
static bool wait_until(uint64_t t) {
	while (!quit) {
		poll_events();
		if (paused) {
			_KeProcessSleep(20);
			continue;
		}
		uint64_t now = clock_us();
		if (now >= t)
			return true;
		uint64_t left = (t - now) / 1000;
		_KeProcessSleep(left > 10 ? 10 : (left ? (int)left : 1));
	}
	return false;
}

/* ---- video ---- */

/* made with new in main: the C runtime runs no global constructors */
static VpuDecoder* vpu;
static uint64_t* sample_us; /* each video sample's time, decode order */
static unsigned video_samples;

/* the k-th picture in display order and when it is due */
static void show_when_due(unsigned k, void (*convert)(void*), void* arg, int cx, int cy, int cw,
						  int ch) {
	if (k >= video_samples)
		return;
	uint64_t due = sample_us[k] - sample_us[0];
	/* the sound sets the clock: wait for it to start (not forever) */
	if (audio_expected && !audio_live) {
		uint64_t t0 = now_us();
		while (!audio_live && audio_expected && !quit && now_us() - t0 < 2000000) {
			poll_events();
			_KeProcessSleep(5);
		}
	}
	clock_start();
	uint64_t now = clock_us();
	if (now > due + 50000) { /* late: keep up with the sound */
		dropped++;
		return;
	}
	if (!wait_until(due))
		return;
	convert(arg);
	present(cx, cy, cw, ch);
	shown++;
	/* every 10 s of video: how far the picture is from the sound */
	static uint64_t next_report;
	if (due >= next_report) {
		next_report = due + 10000000ULL;
		int64_t off_ms = ((int64_t)clock_us() - (int64_t)due) / 1000;
		_KePrint("[vidplr]: %d s: picture %d shown %d ms after its time (%s clock), %d late so far \r\n",
				 (int)(due / 1000000ULL), (int)k, (int)off_ms, audio_live ? "audio" : "wall", dropped);
	}
}

static void vpu_convert(void* arg) {
	VpuPicture* p = (VpuPicture*)arg;
	nv12_to_bgra(p->y, p->uv, p->stride, rgb, rgb_w, rgb_h);
}

static int play_vpu(Movie* m, VpuDecoder* dec) {
	MP4D_track_t* t = &m->mp4.track[m->video];
	uint8_t* sample = (uint8_t*)malloc(4u << 20);
	if (!sample)
		return 0;
	unsigned out = 0;
	VpuPicture pic;
	for (unsigned s = 0; s < t->sample_count && !quit; s++) {
		unsigned bytes = 0, ts = 0, dur = 0;
		MP4D_file_offset_t off = MP4D_frame_offset(&m->mp4, m->video, s, &bytes, &ts, &dur);
		if (bytes > (4u << 20) || mp4_read((int64_t)off, sample, bytes, m->f) != 0)
			continue;
		if (!dec->decode(sample, bytes, s))
			break;
		while (dec->next(&pic)) {
			if (rgb_size(pic.stride, (pic.crop_y + pic.height + 1) & ~1))
				show_when_due(out, vpu_convert, &pic, pic.crop_x, pic.crop_y, pic.width & ~1,
							  pic.height & ~1);
			out++;
		}
		if (dec->failures() > 30) {
			_KePrint("[vidplr]: the G1 keeps failing, stopping \r\n");
			break;
		}
	}
	dec->flush();
	while (!quit && dec->next(&pic)) {
		if (rgb_size(pic.stride, (pic.crop_y + pic.height + 1) & ~1))
			show_when_due(out, vpu_convert, &pic, pic.crop_x, pic.crop_y, pic.width & ~1,
						  pic.height & ~1);
		out++;
	}
	free(sample);
	return (int)out;
}

typedef struct {
	u8* pic;
	u32 w, h;
} BsdPicture;

static void bsd_convert(void* arg) {
	BsdPicture* p = (BsdPicture*)arg;
	i420_to_bgra(p->pic, p->pic + p->w * p->h, p->pic + p->w * p->h + (p->w / 2) * (p->h / 2), (int)p->w,
				 (int)p->h, rgb);
}

/* h264bsd: Baseline profile on the CPU */
static int play_cpu(Movie* m) {
	MP4D_track_t* t = &m->mp4.track[m->video];
	storage_t* h264 = (storage_t*)malloc(sizeof(storage_t));
	if (!h264 || h264bsdInit(h264, 0) != 0)
		return 0;
	uint8_t* nalbuf = (uint8_t*)malloc((4u << 20) + 4);
	uint8_t* sample = (uint8_t*)malloc(4u << 20);
	unsigned out = 0;
	u32 pic_id = 0;
	/* the parameter sets of the avcC first */
	const void* ps[2][16];
	int psl[2][16], nps[2] = {0, 0};
	for (int i = 0; i < 16; i++) {
		ps[0][i] = MP4D_read_sps(&m->mp4, m->video, i, &psl[0][i]);
		if (!ps[0][i])
			break;
		nps[0]++;
	}
	for (int i = 0; i < 16; i++) {
		ps[1][i] = MP4D_read_pps(&m->mp4, m->video, i, &psl[1][i]);
		if (!ps[1][i])
			break;
		nps[1]++;
	}
	for (unsigned s = 0; s <= t->sample_count && !quit; s++) {
		unsigned bytes = 0, ts = 0, dur = 0;
		const uint8_t* data;
		if (s == 0) {
			/* the avcC's sets as one pseudo sample with 4 byte lengths */
			unsigned n = 0;
			for (int k = 0; k < 2; k++)
				for (int i = 0; i < nps[k]; i++) {
					uint32_t l = (uint32_t)psl[k][i];
					sample[n++] = (uint8_t)(l >> 24);
					sample[n++] = (uint8_t)(l >> 16);
					sample[n++] = (uint8_t)(l >> 8);
					sample[n++] = (uint8_t)l;
					memcpy(sample + n, (void*)ps[k][i], l);
					n += l;
				}
			bytes = n;
		} else {
			MP4D_file_offset_t off = MP4D_frame_offset(&m->mp4, m->video, s - 1, &bytes, &ts, &dur);
			if (bytes > (4u << 20) || mp4_read((int64_t)off, sample, bytes, m->f) != 0)
				continue;
		}
		data = sample;
		for (unsigned p = 0; p + 4 <= bytes;) {
			uint32_t len = ((uint32_t)data[p] << 24) | ((uint32_t)data[p + 1] << 16) |
						   ((uint32_t)data[p + 2] << 8) | data[p + 3];
			p += 4;
			if (!len || len > bytes - p)
				break;
			nalbuf[0] = nalbuf[1] = nalbuf[2] = 0;
			nalbuf[3] = 1;
			memcpy(nalbuf + 4, (void*)(data + p), len);
			u32 read = 0;
			u32 st = h264bsdDecode(h264, nalbuf, len + 4, pic_id++, &read);
			while (st == H264BSD_HDRS_RDY)
				st = h264bsdDecode(h264, nalbuf, len + 4, pic_id++, &read);
			if (st == H264BSD_PIC_RDY) {
				u32 id, idr, errs;
				u8* pic;
				while ((pic = h264bsdNextOutputPicture(h264, &id, &idr, &errs)) != NULL && !quit) {
					BsdPicture bp = {pic, h264bsdPicWidth(h264) * 16, h264bsdPicHeight(h264) * 16};
					if (rgb_size((int)bp.w, (int)bp.h))
						show_when_due(out, bsd_convert, &bp, 0, 0, (int)bp.w, (int)bp.h);
					out++;
				}
			} else if (st == H264BSD_ERROR || st == H264BSD_PARAM_SET_ERROR) {
				static int errors;
				if (errors++ < 3)
					_KePrint("[vidplr]: h264bsd: decode error %d (it decodes Baseline only) \r\n",
							 (int)st);
			}
			p += len;
		}
	}
	h264bsdShutdown(h264);
	free(h264);
	free(nalbuf);
	free(sample);
	return (int)out;
}

/* ---- audio ---- */

static int sound_open() {
	int fd = _KeOpenFile((char*)"/dev/sound", FILE_OPEN_READ_ONLY);
	if (fd == -1)
		return -1;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.uint_2 = (uint32_t)-1;
	int cards = _KeFileIoControl(fd, SOUND_GET_CARD_TOTALNUM, &io);
	if (cards <= 0)
		return fd;
	typedef struct _card_ {
		char name[32];
		int cardID;
		struct _card_* next;
	} Card;
	Card* list = (Card*)malloc(sizeof(Card) * (size_t)cards);
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.uint_1 = (uint32_t)cards;
	io.ulong_1 = (uint64_t)list;
	if (list && _KeFileIoControl(fd, SOUND_GET_CARD_LIST, &io) == 0)
		io.uint_2 = (uint32_t)list[0].cardID;
	else
		io.uint_2 = (uint32_t)-1;
	io.uint_1 = 0;
	_KeFileIoControl(fd, SOUND_REGISTER_SNDPLR, &io);
	free(list);
	return fd;
}

/* PCM to 48 kHz stereo 16 bit in 1024 frame blocks */
typedef struct {
	int fd;
	int rate, chans;
	uint32_t pos;	 /* source position, 16.16, of the next output frame */
	int16_t last[2]; /* the source frame before this block */
	int16_t block[2048];
	int fill;
	uint64_t frames;
} Resampler;

static void resample_out(Resampler* r) {
	uint64_t t0 = now_us();
	_KeWriteFile(r->fd, r->block, sizeof(r->block));
	uint64_t t1 = now_us();
	r->frames += 1024;
	r->fill = 0;
	uint64_t written = r->frames * 1000000ULL / AUDIO_RATE;
	if (!audio_live) {
		/* the first block: the card starts on it right away */
		audio_anchor_us = 0;
		audio_anchor_at = t0;
		audio_written_us = written;
		audio_live = true;
		return;
	}
	audio_written_us = written;
	if (t1 - t0 > 3000) {
		/* the write waited for room: the queue is full, so the card has
		 * played everything but the queued blocks */
		uint64_t queued = AUDIO_QUEUE_PERIODS * 1024ULL * 1000000ULL / AUDIO_RATE;
		audio_anchor_us = written > queued ? written - queued : 0;
		audio_anchor_at = t1;
	}
}

static void resample(Resampler* r, const int16_t* in, int frames) {
	if (r->rate == 48000) {
		for (int i = 0; i < frames && !quit; i++) {
			int16_t l = in[i * r->chans], rr = r->chans > 1 ? in[i * r->chans + 1] : l;
			r->block[r->fill * 2] = l;
			r->block[r->fill * 2 + 1] = rr;
			if (++r->fill == 1024)
				resample_out(r);
		}
		return;
	}
	/* linear interpolation between neighbouring frames */
	uint32_t step = (uint32_t)(((uint64_t)r->rate << 16) / 48000);
	while (!quit) {
		uint32_t i = r->pos >> 16, frac = r->pos & 0xFFFF;
		if ((int)i >= frames)
			break;
		int16_t a[2], b[2];
		for (int c = 0; c < 2; c++) {
			int sc = c < r->chans ? c : 0;
			a[c] = i == 0 ? r->last[c] : in[(i - 1) * r->chans + sc];
			b[c] = in[i * r->chans + sc];
		}
		for (int c = 0; c < 2; c++)
			r->block[r->fill * 2 + c] = (int16_t)(a[c] + (((int32_t)(b[c] - a[c]) * (int32_t)frac) >> 16));
		if (++r->fill == 1024)
			resample_out(r);
		r->pos += step;
	}
	r->pos -= (uint32_t)frames << 16;
	for (int c = 0; c < 2; c++)
		r->last[c] = in[(frames - 1) * r->chans + (c < r->chans ? c : 0)];
}

static void* audio_thread(void* arg) {
	(void)arg;
	Movie m;
	if (!movie_open(&m, path) || m.audio < 0) {
		movie_close(&m);
		audio_expected = false;
		return NULL;
	}
	MP4D_track_t* at = &m.mp4.track[m.audio];
	HAACDecoder aac = AACInitDecoder();
	AACFrameInfo fi;
	memset(&fi, 0, sizeof(fi));
	fi.nChans = (int)at->SampleDescription.audio.channelcount;
	fi.sampRateCore = (int)at->SampleDescription.audio.samplerate_hz;
	fi.profile = AAC_PROFILE_LC;
	AACSetRawBlockParams(aac, 0, &fi);
	static Resampler r;
	memset(&r, 0, sizeof(r));
	r.fd = sound_open();
	if (r.fd == -1) {
		_KePrint("[vidplr]: no /dev/sound, playing without sound \r\n");
		audio_expected = false;
		return NULL;
	}
	r.rate = fi.sampRateCore ? fi.sampRateCore : 48000;
	_KePrint("[vidplr]: audio: AAC %d Hz, %d channels \r\n", r.rate, fi.nChans);
	uint8_t* buf = (uint8_t*)malloc(64 * 1024);
	static int16_t pcm[2048 * 2];
	for (unsigned s = 0; s < at->sample_count && !quit; s++) {
		while (paused && !quit)
			_KeProcessSleep(20);
		unsigned bytes = 0, ts = 0, dur = 0;
		MP4D_file_offset_t off = MP4D_frame_offset(&m.mp4, m.audio, s, &bytes, &ts, &dur);
		if (bytes > 64 * 1024 || mp4_read((int64_t)off, buf, bytes, m.f) != 0)
			continue;
		unsigned char* in = buf;
		int left = (int)bytes;
		while (left > 0 && !quit) {
			if (AACDecode(aac, &in, &left, pcm) != ERR_AAC_NONE)
				break;
			AACFrameInfo info;
			AACGetLastFrameInfo(aac, &info);
			if (info.nChans < 1)
				break;
			r.chans = info.nChans;
			if (info.sampRateOut)
				r.rate = info.sampRateOut;
			clock_start();
			resample(&r, pcm, info.outputSamps / info.nChans);
		}
	}
	if (r.fill)
		resample_out(&r);
	/* the sound is over: the pictures left run on the wall clock */
	if (audio_live) {
		start_us = now_us() - audio_clock();
		audio_live = false;
	}
	audio_expected = false;
	free(buf);
	AACFreeDecoder(aac);
	movie_close(&m);
	return NULL;
}

/* ---- the window ---- */

static void window_size(int vw, int vh) {
	int sw = 0, sh = 0;
	int fd = _KeOpenFile((char*)"/dev/graph", FILE_OPEN_READ_ONLY);
	if (fd >= 0) {
		XEFileIOControl io;
		memset(&io, 0, sizeof(io));
		io.syscall_magic = AURORA_SYSCALL_MAGIC;
		_KeFileIoControl(fd, SCREEN_GETWIDTH, &io);
		sw = (int)io.uint_1;
		memset(&io, 0, sizeof(io));
		io.syscall_magic = AURORA_SYSCALL_MAGIC;
		_KeFileIoControl(fd, SCREEN_GETHEIGHT, &io);
		sh = (int)io.uint_1;
		_KeCloseFile(fd);
	}
	int max_w = sw > 0 ? sw - 80 : 960, max_h = sh > 0 ? sh - 120 : 540;
	if (max_w > 1280)
		max_w = 1280;
	if (max_h > 720)
		max_h = 720;
	if (vw <= 0 || vh <= 0) {
		vw = 640;
		vh = 360;
	}
	view_w = vw;
	view_h = vh;
	if (view_w > max_w) {
		view_h = (int)((int64_t)view_h * max_w / view_w);
		view_w = max_w;
	}
	if (view_h > max_h) {
		view_w = (int)((int64_t)view_w * max_h / view_h);
		view_h = max_h;
	}
	if (view_w < 160)
		view_w = 160;
	if (view_h < 90)
		view_h = 90;
}

int main(int argc, char* argv[]) {
	if (argc > 1 && argv[1] && argv[1][0])
		path = argv[1];
	app = ChitralekhaStartApp(argc, argv);

	Movie m;
	bool opened = movie_open(&m, path);
	int vw = 0, vh = 0;
	if (opened && m.video >= 0) {
		vw = (int)m.mp4.track[m.video].SampleDescription.video.width;
		vh = (int)m.mp4.track[m.video].SampleDescription.video.height;
	}
	window_size(vw, vh);
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE, (char*)"Video Player", 120, 60,
							 view_w + 2 * VIEW_X, view_h + PAD_Y + 1);
	mainWin->color = 0xFF000000;
	for (int i = 0; i < mainWin->GlobalControls->pointer; i++) {
		ChWinGlobalControl* ctl = (ChWinGlobalControl*)list_get_at(mainWin->GlobalControls, i);
		if (ctl->type == WINDOW_GLOBAL_CONTROL_CLOSE) {
			ctl->ChGlobalActionEvent = window_close;
			break;
		}
	}
	font = ChInitialiseFont((char*)CALIBRI);
	ChWindowPaint(mainWin);

	if (!opened || m.video < 0) {
		_KePrint("[vidplr]: %s: %s \r\n", path, opened ? "no H.264 track" : "cannot open");
		snprintf(status_text, sizeof(status_text), "%s: %s", path,
				 opened ? "no H.264 video" : "cannot open");
		if (font)
			ChFontDrawText(mainWin->canv, font, status_text, VIEW_X + 8, PAD_Y + 20, 12, 0xFFFFFFFF);
		ChWindowUpdate(mainWin, 0, 0, view_w + 2 * VIEW_X, view_h + PAD_Y + 1, true, true);
		while (!quit) {
			poll_events();
			_KeProcessSleep(50);
		}
		return 0;
	}

	/* every video sample's time (decode order: ascending) */
	MP4D_track_t* vt = &m.mp4.track[m.video];
	video_samples = vt->sample_count;
	sample_us = (uint64_t*)malloc(sizeof(uint64_t) * (video_samples ? video_samples : 1));
	uint32_t scale = vt->timescale ? vt->timescale : 90000;
	for (unsigned s = 0; s < video_samples; s++) {
		unsigned bytes, ts = 0, dur;
		MP4D_frame_offset(&m.mp4, m.video, s, &bytes, &ts, &dur);
		sample_us[s] = (uint64_t)ts * 1000000ULL / scale;
	}

	/* the decoder: the G1 when it decodes, h264bsd otherwise */
	const uint8_t* sps[16];
	const uint8_t* pps[16];
	int sps_len[16], pps_len[16], nsps = 0, npps = 0;
	while (nsps < 16 && (sps[nsps] = (const uint8_t*)MP4D_read_sps(&m.mp4, m.video, nsps, &sps_len[nsps])))
		nsps++;
	while (npps < 16 && (pps[npps] = (const uint8_t*)MP4D_read_pps(&m.mp4, m.video, npps, &pps_len[npps])))
		npps++;
	const char* why = "";
	vpu = new VpuDecoder();
	bool hw = vpu && vpu->open(sps, sps_len, nsps, pps, pps_len, npps, &why);
	_KePrint("[vidplr]: %s: %dx%d, %d samples, decoding on %s \r\n", path, vw, vh, (int)video_samples,
			 hw ? "the VPU (G1)" : "the CPU (h264bsd)");
	if (!hw)
		_KePrint("[vidplr]: no VPU: %s \r\n", why);
	snprintf(status_text, sizeof(status_text), "%dx%d  %s", vw, vh, hw ? "VPU" : "CPU");

	pthread_t audio;
	bool has_audio = m.audio >= 0;
	if (has_audio) {
		audio_expected = true;
		pthread_create(&audio, NULL, audio_thread, NULL);
	}

	uint64_t t0 = now_us();
	int pictures = hw ? play_vpu(&m, vpu) : play_cpu(&m);
	uint64_t secs = (now_us() - t0) / 1000000ULL;
	_KePrint("[vidplr]: %d pictures, %d shown, %d late, %d s \r\n", pictures, shown, dropped, (int)secs);
	if (vpu)
		vpu->close();
	movie_close(&m);
	while (!quit) {
		poll_events();
		_KeProcessSleep(50);
	}
	return 0;
}
