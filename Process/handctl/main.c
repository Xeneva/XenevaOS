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

#include <stdint.h>
#include <_xeneva.h>
#include <xe_cpu.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <Drivers/video.h>
#include <inputsrv.h>
#include <media/mjpeg.h>
#include "netra.h"
#include "handtrack.h"
#include "handgesture.h"

/*
 * handctl -- the pointer, driven by a hand in front of the camera.
 *
 * Reads /dev/video0, tracks one hand (handtrack.c: palm detection and
 * landmarks on the Netra engine), turns its pose into pointer actions
 * (handgesture.c) and hands them to the kernel's input layer through
 * /dev/inputsrv, as a mouse would. Started by init when the image carries
 * handctl.exe, with the daemons group (/dev/inputsrv) and the world group
 * (/dev/video0). Waits for a camera; follows it when it is replugged.
 *
 *   handctl              run
 *   handctl --dry        track and log, move nothing
 *   handctl --frames N   stop after N frames
 *   handctl --verbose    log every frame
 *   handctl --profile    time per operator type, with the statistics
 *
 * Models: /handdet.nnb and /handlm.nnb (Tools/netra/tflite2nnb.py from
 * MediaPipe's hand_landmarker.task).
 */

#define MODEL_PALM		"/handdet.nnb"
#define MODEL_LANDMARKS "/handlm.nnb"
#define WORKERS			3 /* plus this thread: the Pi 5's four cores */
#define STATS_US		2000000ull
#define INJECT_RANGE	10000u

static inline uint64_t now_us(void) {
	return xe_counter_us();
}

/* ------------------------------------------------------------------
 * thread pool for the engine's convolutions
 * ------------------------------------------------------------------ */

static struct {
	NetraJob job;
	void* arg;
	int count;
	volatile uint32_t gen;
	volatile uint32_t done;
	int workers;
	pthread_t th[WORKERS];
} pool;

static void* pool_worker(void* p) {
	int idx = (int)(intptr_t)p;
	uint32_t seen = 0;
	for (;;) {
		uint64_t idle0 = now_us();
		uint32_t spins = 0, g;
		while ((g = __atomic_load_n(&pool.gen, __ATOMIC_ACQUIRE)) == seen) {
			xe_cpu_yield();
			/* between frames: sleep instead of holding a core */
			if ((++spins & 1023u) == 0 && now_us() - idle0 > 2000)
				_KeProcessSleep(1);
		}
		seen = g;
		if (idx < pool.count)
			pool.job(pool.arg, idx, pool.count);
		__atomic_fetch_add(&pool.done, 1, __ATOMIC_RELEASE);
	}
	return NULL;
}

static void pool_run(NetraJob job, void* arg, int count) {
	pool.job = job;
	pool.arg = arg;
	pool.count = count;
	__atomic_store_n(&pool.done, 0, __ATOMIC_RELAXED);
	__atomic_fetch_add(&pool.gen, 1, __ATOMIC_RELEASE);
	job(arg, 0, count);
	while (__atomic_load_n(&pool.done, __ATOMIC_ACQUIRE) < (uint32_t)pool.workers)
		xe_cpu_yield();
}

static void pool_start(void) {
	for (int i = 0; i < WORKERS; i++) {
		if (pthread_create(&pool.th[i], NULL, pool_worker, (void*)(intptr_t)(i + 1)) != 0)
			break;
		pool.workers++;
	}
}

/* ------------------------------------------------------------------
 * files, camera, pointer
 * ------------------------------------------------------------------ */

static void* load_file(const char* path, size_t* size) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return NULL;
	XEFileStatus st;
	memset(&st, 0, sizeof(st));
	_KeFileStat(fd, &st);
	uint8_t* buf = st.size ? (uint8_t*)malloc(st.size) : NULL;
	size_t got = 0;
	while (buf && got < st.size) {
		size_t n = _KeReadFile(fd, buf + got, st.size - got);
		if (!n)
			break;
		got += n;
	}
	_KeCloseFile(fd);
	if (!buf || got != st.size) {
		free(buf);
		return NULL;
	}
	*size = got;
	return buf;
}

/*
 * The camera has its own thread. read() is what keeps the camera's
 * transfers going (the driver has no thread), and the networks take
 * longer than the controller's transfer ring lasts: reading only between
 * tracking runs starved the stream and the camera dropped data. The
 * capture thread reads back to back into three buffers; the tracker
 * always takes the newest whole frame and the others are recycled.
 */
#define CAP_BUFS 3

typedef struct {
	int fd;
	AuVideoMode mode;
	uint32_t cap;
	uint8_t* buf[CAP_BUFS];
	int width[CAP_BUFS], height[CAP_BUFS];
	/* buffer roles, under 'lock' */
	volatile int lock;
	int latest;	 /* newest whole frame, -1 for none */
	int reading; /* the tracker's, -1 for none */
	int writing; /* the capture thread's */
	/* statistics */
	volatile uint32_t captured, flagged, opened;
} camera_t;

static camera_t cam;

static void cam_lock(void) {
	while (__atomic_exchange_n(&cam.lock, 1, __ATOMIC_ACQUIRE))
		xe_cpu_yield();
}

static void cam_unlock(void) {
	__atomic_store_n(&cam.lock, 0, __ATOMIC_RELEASE);
}

/* the MJPEG mode closest to 640x480: enough pixels for a hand at arm's
 * length, cheap to decode */
static int camera_open(void) {
	int fd = _KeOpenFile((char*)AU_VIDEO_DEVICE, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return -1;
	AuVideoInfo info;
	AuVideoMode mode;
	memset(&info, 0, sizeof(info));
	memset(&mode, 0, sizeof(mode));
	if (_KeFileIoControl(fd, AU_VIDEO_IOCODE_GET_INFO, &info) < 0)
		goto fail;
	int best = -1, best_cost = 1 << 30;
	for (uint32_t i = 0; i < info.modes; i++) {
		AuVideoMode m;
		memset(&m, 0, sizeof(m));
		m.index = i;
		if (_KeFileIoControl(fd, AU_VIDEO_IOCODE_GET_MODE, &m) < 0 || m.fourcc != AU_VIDEO_FMT_MJPEG ||
			m.width < 320)
			continue;
		int cost = abs((int)m.width - 640) + abs((int)m.height - 480);
		if (cost < best_cost) {
			best_cost = cost;
			best = (int)i;
			mode = m;
		}
	}
	if (best < 0) {
		_KePrint("[handctl]: %s has no MJPEG mode \r\n", info.name);
		goto fail;
	}
	AuVideoStart st;
	memset(&st, 0, sizeof(st));
	st.mode = (uint32_t)best;
	if (_KeFileIoControl(fd, AU_VIDEO_IOCODE_START, &st) < 0) {
		_KePrint("[handctl]: mode %d did not start \r\n", best);
		goto fail;
	}
	uint32_t cap = (uint32_t)sizeof(AuVideoFrame) + (st.max_frame_bytes ? st.max_frame_bytes : mode.max_frame_bytes);
	/* bigger buffers for a bigger mode: only once the tracker let go */
	if (cap > cam.cap) {
		for (;;) {
			cam_lock();
			if (cam.reading < 0)
				break;
			cam_unlock();
			_KeProcessSleep(1);
		}
		for (int i = 0; i < CAP_BUFS; i++) {
			free(cam.buf[i]);
			cam.buf[i] = (uint8_t*)malloc(cap);
		}
		cam.cap = cap;
		cam.latest = -1;
		cam_unlock();
		for (int i = 0; i < CAP_BUFS; i++) {
			if (!cam.buf[i]) {
				cam.cap = 0;
				goto fail;
			}
			memset(cam.buf[i], 0, cap);
		}
	}
	cam.mode = mode;
	cam.fd = fd;
	cam.opened++;
	_KePrint("[handctl]: camera %s, MJPEG %dx%d \r\n", info.name, mode.width, mode.height);
	return 0;
fail:
	_KeCloseFile(fd);
	return -1;
}

static void camera_close(void) {
	if (cam.fd >= 0) {
		_KeFileIoControl(cam.fd, AU_VIDEO_IOCODE_STOP, NULL);
		_KeCloseFile(cam.fd);
	}
	cam.fd = -1;
}

static void* capture_thread(void* arg) {
	(void)arg;
	int misses = 0, waiting_logged = 0;
	for (;;) {
		if (cam.fd < 0) {
			if (camera_open() < 0) {
				if (!waiting_logged)
					_KePrint("[handctl]: waiting for %s \r\n", AU_VIDEO_DEVICE);
				waiting_logged = 1;
				_KeProcessSleep(2000);
				continue;
			}
			waiting_logged = 0;
			misses = 0;
		}
		int w = cam.writing;
		size_t len = _KeReadFile(cam.fd, cam.buf[w], cam.cap);
		if (len < sizeof(AuVideoFrame)) {
			/* a second without frames, five times: the camera is gone or stuck */
			if (++misses >= 5) {
				_KePrint("[handctl]: no frames, reopening the camera \r\n");
				camera_close();
			}
			continue;
		}
		misses = 0;
		cam.captured++;
		if (((AuVideoFrame*)cam.buf[w])->flags & AU_VIDEO_FRAME_ERROR)
			cam.flagged++;
		cam.width[w] = cam.mode.width;
		cam.height[w] = cam.mode.height;
		/* publish; write next into the buffer nobody holds */
		cam_lock();
		cam.latest = w;
		for (int i = 0; i < CAP_BUFS; i++)
			if (i != cam.latest && i != cam.reading) {
				cam.writing = i;
				break;
			}
		cam_unlock();
	}
	return NULL;
}

static int inject_fd = -1;

static void inject(float x, float y, uint8_t buttons) {
	if (inject_fd < 0)
		return;
	InputsrvEvent ev;
	memset(&ev, 0, sizeof(ev));
	ev.type = INPUTSRV_ABS;
	ev.buttons = buttons;
	ev.maxx = ev.maxy = INJECT_RANGE;
	ev.x = (int32_t)(x * (INJECT_RANGE - 1));
	ev.y = (int32_t)(y * (INJECT_RANGE - 1));
	_KeFileIoControl(inject_fd, INPUTSRV_IOC_INJECT, &ev);
}

/* ------------------------------------------------------------------
 * main
 * ------------------------------------------------------------------ */

int main(int argc, char* argv[]) {
	int dry = 0, verbose = 0, profile = 0;
	long frames_max = 0;
	/* init passes the first argument as argv[0]; other loaders pass the
	 * program */
	int first = (argc > 0 && argv[0] && (strstr(argv[0], ".exe") || strstr(argv[0], "handctl"))) ? 1 : 0;
	for (int i = first; i < argc; i++) {
		if (!strcmp(argv[i], "--dry"))
			dry = 1;
		else if (!strcmp(argv[i], "--verbose"))
			verbose = 1;
		else if (!strcmp(argv[i], "--profile"))
			profile = 1;
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc)
			frames_max = atoi(argv[++i]);
	}

	size_t n1 = 0, n2 = 0;
	void* palm_img = load_file(MODEL_PALM, &n1);
	void* lm_img = load_file(MODEL_LANDMARKS, &n2);
	NetraNet* palm = palm_img ? NetraLoad(palm_img, n1) : NULL;
	NetraNet* lm = lm_img ? NetraLoad(lm_img, n2) : NULL;
	HtTracker* tracker = (palm && lm) ? HtCreate(palm, lm) : NULL;
	if (!tracker) {
		_KePrint("[handctl]: models %s / %s missing or invalid \r\n", MODEL_PALM, MODEL_LANDMARKS);
		return 1;
	}
	pool_start();
	NetraSetThreads(palm, pool.workers + 1, pool_run);
	NetraSetThreads(lm, pool.workers + 1, pool_run);
	if (profile) {
		NetraSetClock(palm, now_us);
		NetraSetClock(lm, now_us);
	}
	if (!dry) {
		inject_fd = _KeOpenFile((char*)"/dev/inputsrv", FILE_OPEN_READ_ONLY);
		if (inject_fd < 0)
			_KePrint("[handctl]: no /dev/inputsrv (daemons group needed): tracking only \r\n");
	}
	_KePrint("[handctl]: ready, %d threads%s \r\n", pool.workers + 1, inject_fd < 0 ? ", dry run" : "");

	cam.fd = -1;
	cam.latest = -1;
	cam.reading = -1;
	cam.writing = 0;
	pthread_t cap_th;
	if (pthread_create(&cap_th, NULL, capture_thread, NULL) != 0) {
		_KePrint("[handctl]: no capture thread \r\n");
		return 1;
	}

	HgState gs;
	HgInit(&gs);
	uint8_t last_buttons = 0;
	long frames = 0;
	uint32_t* rgb = NULL;
	size_t rgb_px = 0;

	/* statistics */
	uint64_t st_t0 = now_us(), st_dec = 0, st_trk = 0, st_det = 0;
	uint32_t st_frames = 0, st_present = 0, st_detects = 0;
	uint32_t st_cap0 = 0, st_flag0 = 0, last_opened = 0;
	uint64_t last_frame_us = now_us();

	for (;;) {
		/* the newest frame, or wait for one */
		cam_lock();
		int b = cam.latest;
		if (b >= 0) {
			cam.reading = b;
			cam.latest = -1;
		}
		cam_unlock();
		if (b < 0) {
			/* no frames for a while: let go of the buttons */
			if (last_buttons && now_us() - last_frame_us > 500000) {
				inject(gs.last_x, gs.last_y, 0);
				last_buttons = 0;
			}
			_KeProcessSleep(1);
			continue;
		}
		last_frame_us = now_us();
		if (cam.opened != last_opened) {
			last_opened = cam.opened;
			HtReset(tracker);
		}
		AuVideoFrame* f = (AuVideoFrame*)cam.buf[b];
		int W = cam.width[b], H = cam.height[b];
		if ((size_t)W * H > rgb_px) {
			free(rgb);
			rgb_px = (size_t)W * H;
			rgb = (uint32_t*)malloc(rgb_px * 4);
			if (!rgb) {
				_KePrint("[handctl]: out of memory \r\n");
				return 1;
			}
			memset(rgb, 0, rgb_px * 4);
		}

		uint64_t t0 = now_us();
		int dec = ChJpegDecode((const uint8_t*)(f + 1), f->bytes, rgb, W, W, H, 0);
		cam_lock();
		cam.reading = -1;
		cam_unlock();
		if (dec == CH_JPEG_EINVAL)
			continue;
		uint64_t t1 = now_us();
		HtResult r;
		if (HtProcess(tracker, rgb, W, H, W, &r) != 0) {
			_KePrint("[handctl]: engine error \r\n");
			return 1;
		}
		uint64_t t2 = now_us();
		HgOutput g;
		HgUpdate(&gs, &r, W, H, (double)t2 / 1e6, &g);

		/* pointer: a move or a button change; then the scroll steps */
		uint8_t buttons = 0;
		if (g.buttons & HG_BTN_LEFT)
			buttons |= INPUTSRV_BTN_LEFT;
		if (g.buttons & HG_BTN_RIGHT)
			buttons |= INPUTSRV_BTN_RIGHT;
		if (g.move || buttons != last_buttons)
			inject(g.x, g.y, buttons);
		for (int k = 0; k < (g.scroll > 0 ? g.scroll : -g.scroll); k++) {
			inject(g.x, g.y, g.scroll > 0 ? INPUTSRV_BTN_SCROLL_UP : INPUTSRV_BTN_SCROLL_DOWN);
			inject(g.x, g.y, buttons);
		}
		last_buttons = buttons;

		st_frames++;
		st_dec += t1 - t0;
		st_trk += t2 - t1;
		if (r.detected) {
			st_detects++;
			st_det += t2 - t1;
		}
		if (r.present)
			st_present++;
		/* _KePrint carries at most five arguments: one line, several calls */
		if (verbose) {
			_KePrint("[handctl]: %s score %d pinch %d/%d ", HgPoseName(g.pose), (int)(r.score * 100),
					 (int)(g.pinch * 100), (int)(g.pinch_r * 100));
			_KePrint("cursor %d,%d buttons %x scroll %d \r\n", (int)(g.x * 1000), (int)(g.y * 1000),
					 buttons, g.scroll);
		}
		uint64_t now = now_us();
		if (now - st_t0 >= STATS_US) {
			uint32_t n = st_frames ? st_frames : 1;
			uint32_t tracked = st_frames - st_detects;
			uint32_t secs_ms = (uint32_t)((now - st_t0) / 1000);
			uint32_t cap = cam.captured, flag = cam.flagged;
			_KePrint("[handctl]: camera %d fps (%d flagged), tracking %d fps, hand in %d%% of frames, ",
					 (int)((cap - st_cap0) * 1000u / secs_ms), (int)(flag - st_flag0),
					 (int)(st_frames * 1000u / secs_ms), st_present * 100 / n);
			_KePrint("decode %d ms, landmarks %d ms, detect+landmarks %d ms (%d times), ",
					 (int)(st_dec / n / 1000), tracked ? (int)((st_trk - st_det) / tracked / 1000) : 0,
					 st_detects ? (int)(st_det / st_detects / 1000) : 0, st_detects);
			_KePrint("pose %s pinch %d%%%s \r\n", HgPoseName(g.pose), (int)(g.pinch * 100),
					 inject_fd < 0 ? ", NOT injecting" : "");
			st_cap0 = cap;
			st_flag0 = flag;
			if (profile) {
				/* landmark model, per run: conv, depthwise, fc, add, other */
				uint64_t p[NETRA_OP_COUNT];
				NetraProfile(lm, p);
				uint64_t runs = st_frames ? st_frames : 1, other = 0;
				for (int k = 0; k < NETRA_OP_COUNT; k++)
					if (k != NETRA_OP_CONV_2D && k != NETRA_OP_DEPTHWISE_CONV_2D &&
						k != NETRA_OP_FULLY_CONNECTED && k != NETRA_OP_ADD)
						other += p[k];
				_KePrint("[handctl]: landmarks per run: conv %d us, depthwise %d us, fc %d us, ",
						 (int)(p[NETRA_OP_CONV_2D] / runs), (int)(p[NETRA_OP_DEPTHWISE_CONV_2D] / runs),
						 (int)(p[NETRA_OP_FULLY_CONNECTED] / runs));
				_KePrint("add %d us, other %d us \r\n", (int)(p[NETRA_OP_ADD] / runs), (int)(other / runs));
				NetraProfile(palm, p);
			}
			st_t0 = now;
			st_dec = st_trk = st_det = 0;
			st_frames = st_present = st_detects = 0;
		}
		if (frames_max && ++frames >= frames_max)
			break;
	}
	return 0;
}
