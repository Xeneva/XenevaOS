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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/iocodes.h>
#include <sys/_keipcpostbox.h>
#include <chitralekha.h>
#include <widgets/base.h>
#include <widgets/window.h>
#include <media/mjpeg.h>
#include <Drivers/video.h>

/*
 * Camera -- live view of a USB camera (/dev/video0).
 *
 *   camera.exe                 window with the picture
 *   camera.exe --test [N]      no window: read N frames (default 60), decode
 *                              them and report on the serial log
 *   camera.exe --dump          with --test: also hex dump the first good
 *                              frame as it came from the camera
 *   camera.exe --mode M        use camera mode M (see --test's list)
 */

/* the terminal (stdout) and the serial log */
#define CamLog(...)             \
	do {                        \
		printf(__VA_ARGS__);    \
		fflush(stdout);         \
		_KePrint(__VA_ARGS__);  \
	} while (0)

static ChitralekhaApp* app;
static ChWindow* mainWin;
static int cam_fd = -1;
static AuVideoMode cam_mode;
static AuVideoStart cam_start;
static uint8_t* cam_buf;
static uint32_t cam_cap;
static int view_w = 640;
static int view_h = 480;

/* a mode the viewer can show: MJPEG or YUYV, the largest that fits the
 * view, MJPEG first; otherwise the smallest */
static int CameraPickMode(uint32_t count) {
	int best = -1, fallback = -1;
	uint32_t best_area = 0, fallback_area = 0xFFFFFFFF;
	bool best_mjpeg = false;
	for (uint32_t i = 0; i < count; i++) {
		AuVideoMode m;
		memset(&m, 0, sizeof(m));
		m.index = i;
		if (_KeFileIoControl(cam_fd, AU_VIDEO_IOCODE_GET_MODE, &m) < 0)
			continue;
		if (m.fourcc != AU_VIDEO_FMT_MJPEG && m.fourcc != AU_VIDEO_FMT_YUYV)
			continue;
		uint32_t area = (uint32_t)m.width * m.height;
		bool mjpeg = m.fourcc == AU_VIDEO_FMT_MJPEG;
		if (m.width <= view_w && m.height <= view_h) {
			if (best < 0 || (mjpeg && !best_mjpeg) || (mjpeg == best_mjpeg && area > best_area)) {
				best = (int)i;
				best_area = area;
				best_mjpeg = mjpeg;
			}
		} else if (area < fallback_area) {
			fallback = (int)i;
			fallback_area = area;
		}
	}
	return best >= 0 ? best : fallback;
}

static const char* CameraFormatName(uint32_t fourcc) {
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

/**
 * @brief CameraOpen -- open /dev/video0, list its modes and start one
 * @param want -- mode index, or -1 to choose
 */
static bool CameraOpen(int want, bool verbose) {
	cam_fd = _KeOpenFile((char*)AU_VIDEO_DEVICE, FILE_OPEN_READ_ONLY);
	if (cam_fd < 0) {
		CamLog("[camera]: no %s \r\n", AU_VIDEO_DEVICE);
		return false;
	}
	AuVideoInfo info;
	memset(&info, 0, sizeof(info));
	if (_KeFileIoControl(cam_fd, AU_VIDEO_IOCODE_GET_INFO, &info) < 0 || !info.modes) {
		CamLog("[camera]: %s has no modes \r\n", AU_VIDEO_DEVICE);
		return false;
	}
	CamLog("[camera]: %s (%x:%x), %d modes, %s \r\n", info.name, info.vendor, info.product,
			 info.modes, info.transfer == AU_VIDEO_XFER_BULK ? "bulk" : "isochronous");
	if (verbose) {
		for (uint32_t i = 0; i < info.modes; i++) {
			AuVideoMode m;
			memset(&m, 0, sizeof(m));
			m.index = i;
			if (_KeFileIoControl(cam_fd, AU_VIDEO_IOCODE_GET_MODE, &m) < 0)
				continue;
			CamLog("[camera]:   mode %d: %s %dx%d, %d fps \r\n", i, CameraFormatName(m.fourcc),
					 m.width, m.height, m.interval ? 10000000 / m.interval : 0);
		}
	}
	int mode = want >= 0 && (uint32_t)want < info.modes ? want : CameraPickMode(info.modes);
	if (mode < 0) {
		CamLog("[camera]: no MJPEG or YUYV mode \r\n");
		return false;
	}
	memset(&cam_mode, 0, sizeof(cam_mode));
	cam_mode.index = (uint32_t)mode;
	_KeFileIoControl(cam_fd, AU_VIDEO_IOCODE_GET_MODE, &cam_mode);
	memset(&cam_start, 0, sizeof(cam_start));
	cam_start.mode = (uint32_t)mode;
	int sr = _KeFileIoControl(cam_fd, AU_VIDEO_IOCODE_START, &cam_start);
	if (sr < 0) {
		/* -1000 - n: the camera refused the format (USB error n),
		 * -2000: no USB bandwidth setting could be started */
		CamLog("[camera]: mode %d did not start (%d: %s) \r\n", mode, sr,
			   sr <= -2000 ? "stream not started" : (sr <= -1000 ? "format negotiation" : "error"));
		return false;
	}
	uint32_t frame = cam_start.max_frame_bytes ? cam_start.max_frame_bytes : cam_mode.max_frame_bytes;
	cam_cap = (uint32_t)sizeof(AuVideoFrame) + frame;
	cam_buf = (uint8_t*)malloc(cam_cap);
	if (!cam_buf)
		return false;
	/* touch it: the driver writes into it from the kernel */
	memset(cam_buf, 0, cam_cap);
	/* _KePrint carries at most five arguments */
	CamLog("[camera]: mode %d: %s %dx%d, ", mode, CameraFormatName(cam_mode.fourcc), cam_mode.width,
		   cam_mode.height);
	CamLog("interval %d, frames up to %d bytes \r\n", cam_start.interval, frame);
	return true;
}

static void CameraClose() {
	if (cam_fd >= 0) {
		_KeFileIoControl(cam_fd, AU_VIDEO_IOCODE_STOP, NULL);
		_KeCloseFile(cam_fd);
		cam_fd = -1;
	}
}

/* the smallest downscale that fits the view */
static int CameraScale(int w, int h) {
	int s = 0;
	while (s < 3 && ((w >> s) > view_w || (h >> s) > view_h))
		s++;
	return s;
}

/**
 * @brief CameraRender -- one frame into pixels
 * @return 0, or the decoder's error
 */
static int CameraRender(AuVideoFrame* f, uint32_t* dst, int stride, int w, int h) {
	const uint8_t* data = (const uint8_t*)(f + 1);
	if (cam_mode.fourcc == AU_VIDEO_FMT_MJPEG) {
		int iw = 0, ih = 0;
		if (ChJpegInfo(data, f->bytes, &iw, &ih) != CH_JPEG_OK)
			return CH_JPEG_EINVAL;
		return ChJpegDecode(data, f->bytes, dst, stride, w, h, CameraScale(iw, ih));
	}
	uint32_t need = (uint32_t)cam_mode.width * cam_mode.height * 2;
	if (f->bytes < need)
		return CH_JPEG_ETRUNCATED;
	ChYUYVToXRGB(data, cam_mode.width, cam_mode.height, cam_mode.width * 2, dst, stride, w, h,
				 CameraScale(cam_mode.width, cam_mode.height));
	return CH_JPEG_OK;
}

/* ------------------------------------------------------------------
 * Headless test
 * ------------------------------------------------------------------ */

static void CameraDump(AuVideoFrame* f) {
	const uint8_t* d = (const uint8_t*)(f + 1);
	static const char hex[] = "0123456789abcdef";
	char line[2 * 64 + 1];
	_KePrint("[camdump] begin %d \r\n", f->bytes);
	for (uint32_t off = 0; off < f->bytes; off += 64) {
		uint32_t n = f->bytes - off < 64 ? f->bytes - off : 64;
		for (uint32_t i = 0; i < n; i++) {
			line[i * 2] = hex[d[off + i] >> 4];
			line[i * 2 + 1] = hex[d[off + i] & 15];
		}
		line[n * 2] = 0;
		_KePrint("[camdump] %s\r\n", line);
	}
	_KePrint("[camdump] end \r\n");
}

static int CameraTest(int frames, bool dump) {
	uint32_t* pixels = (uint32_t*)malloc((size_t)view_w * view_h * 4);
	if (!pixels)
		return 1;
	int good = 0, errors = 0, timeouts = 0, decode_fail = 0;
	size_t t0 = _KeGetSystemTimerTick();
	uint32_t first_seq = 0, last_seq = 0;
	bool dumped = !dump;
	for (int i = 0; i < frames && timeouts < 5; i++) {
		size_t len = _KeReadFile(cam_fd, cam_buf, cam_cap);
		if (len < sizeof(AuVideoFrame)) {
			timeouts++;
			CamLog("[camera]: read %d: no frame \r\n", i);
			continue;
		}
		timeouts = 0;
		AuVideoFrame* f = (AuVideoFrame*)cam_buf;
		if (!good && !errors)
			first_seq = f->sequence;
		last_seq = f->sequence;
		if (f->flags & AU_VIDEO_FRAME_ERROR)
			errors++;
		size_t d0 = _KeGetSystemTimerTick();
		int r = CameraRender(f, pixels, view_w, view_w, view_h);
		size_t d1 = _KeGetSystemTimerTick();
		if (r == CH_JPEG_EINVAL)
			decode_fail++;
		else if (!(f->flags & AU_VIDEO_FRAME_ERROR))
			good++;
		/* average colour of the picture, a cheap "is it an image" check */
		uint64_t sr = 0, sg = 0, sb = 0;
		int n = 0;
		for (int y = 0; y < view_h; y += 8) {
			for (int x = 0; x < view_w; x += 8, n++) {
				uint32_t p = pixels[y * view_w + x];
				sr += (p >> 16) & 0xFF;
				sg += (p >> 8) & 0xFF;
				sb += p & 0xFF;
			}
		}
		CamLog("[camera]: frame %d seq %d: %d bytes, flags %x, ", i, f->sequence, f->bytes, f->flags);
		CamLog("decode %d (%d ms), avg %d/%d/%d \r\n", r, (int)(d1 - d0), (int)(sr / n),
			   (int)(sg / n), (int)(sb / n));
		if (!dumped && r == CH_JPEG_OK && !(f->flags & AU_VIDEO_FRAME_ERROR)) {
			CameraDump(f);
			dumped = true;
		}
	}
	size_t ms = _KeGetSystemTimerTick() - t0;
	uint32_t seen = last_seq - first_seq + 1;
	CamLog("[camera]: %d good, %d flagged, %d undecodable of %d read ", good, errors, decode_fail,
		   frames);
	CamLog("in %d ms; camera sent %d \r\n", (int)ms, seen);
	CamLog("[camera]: test %s \r\n", good ? "PASS" : "FAIL");
	free(pixels);
	return good ? 0 : 1;
}

/* ------------------------------------------------------------------
 * Window
 * ------------------------------------------------------------------ */

static void CameraWindowClose(ChWindow* win, ChWinGlobalControl* ctl) {
	(void)ctl;
	CameraClose();
	ChWindowCloseWindow(win);
}

static void CameraHandleMessage(PostEvent* e) {
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		int handle = e->dword4;
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* mouseWin = ChGetWindowByHandle(mainWin, handle);
			ChWindowHandleMouse(mouseWin, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* focWin = ChGetWindowByHandle(mainWin, e->dword2);
		ChWindowHandleFocus(focWin, e->dword, e->dword2);
		break;
	}
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

/* the view, dark until a frame arrives */
static uint32_t* CameraView(int* stride) {
	*stride = mainWin->canv->canvasWidth;
	return mainWin->canv->buffer + CHITRALEKHA_WINDOW_DEFAULT_PAD_Y * *stride +
		   CHITRALEKHA_WINDOW_DEFAULT_PAD_X;
}

static void CameraFill(uint32_t color) {
	int stride;
	uint32_t* v = CameraView(&stride);
	for (int y = 0; y < view_h; y++)
		for (int x = 0; x < view_w; x++)
			v[y * stride + x] = color;
}

/* fit the view to the screen: 640x480, or 320x240 on small screens */
static void CameraViewSize() {
	int fd = _KeOpenFile((char*)"/dev/graph", FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	_KeFileIoControl(fd, SCREEN_GETHEIGHT, &io);
	uint32_t sh = io.uint_1;
	_KeCloseFile(fd);
	if (sh && sh < 600) {
		view_w = 320;
		view_h = 240;
	}
}

static int CameraWindow(int want) {
	app = ChitralekhaStartApp(0, NULL);
	CameraViewSize();
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE, (char*)"Camera", 60, 40,
							 view_w + 2 * CHITRALEKHA_WINDOW_DEFAULT_PAD_X,
							 view_h + CHITRALEKHA_WINDOW_DEFAULT_PAD_Y + 1);
	mainWin->color = 0xFF202020;
	for (int i = 0; i < mainWin->GlobalControls->pointer; i++) {
		ChWinGlobalControl* ctl = (ChWinGlobalControl*)list_get_at(mainWin->GlobalControls, i);
		if (ctl->type == WINDOW_GLOBAL_CONTROL_CLOSE) {
			ctl->ChGlobalActionEvent = CameraWindowClose;
			break;
		}
	}
	ChWindowPaint(mainWin);
	bool have = CameraOpen(want, false);
	if (!have) {
		CameraFill(0xFF902020); /* red: no camera */
		ChWindowUpdate(mainWin, CHITRALEKHA_WINDOW_DEFAULT_PAD_X, CHITRALEKHA_WINDOW_DEFAULT_PAD_Y,
					   view_w, view_h, false, true);
	}

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	setjmp(mainWin->jump);
	size_t stat_t = _KeGetSystemTimerTick();
	int stat_frames = 0;
	for (;;) {
		while (_KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e) != POSTBOX_NO_EVENT)
			CameraHandleMessage(&e);
		if (cam_fd < 0) {
			_KePauseThread();
			continue;
		}
		size_t len = _KeReadFile(cam_fd, cam_buf, cam_cap);
		if (len < sizeof(AuVideoFrame))
			continue;
		AuVideoFrame* f = (AuVideoFrame*)cam_buf;
		/* a frame that lost data still decodes into a mostly right picture:
		 * show it, the next one replaces it */
		int stride;
		uint32_t* v = CameraView(&stride);
		if (CameraRender(f, v, stride, view_w, view_h) == CH_JPEG_EINVAL)
			continue;
		ChWindowUpdate(mainWin, CHITRALEKHA_WINDOW_DEFAULT_PAD_X, CHITRALEKHA_WINDOW_DEFAULT_PAD_Y,
					   view_w, view_h, false, true);
		stat_frames++;
		size_t now = _KeGetSystemTimerTick();
		if (now - stat_t >= 5000) {
			CamLog("[camera]: %d frames in %d ms \r\n", stat_frames, (int)(now - stat_t));
			stat_t = now;
			stat_frames = 0;
		}
	}
	return 0;
}

int main(int argc, char* argv[]) {
	int test = 0, want = -1;
	bool dump = false;
	/* Init passes the first argument as argv[0]; others pass the program */
	int first = (argc > 0 && argv[0] && (strstr(argv[0], ".exe") || strstr(argv[0], "camera"))) ? 1 : 0;
	for (int i = first; i < argc; i++) {
		if (!strcmp(argv[i], "--test")) {
			test = 60;
			if (i + 1 < argc && argv[i + 1][0] >= '0' && argv[i + 1][0] <= '9')
				test = atoi(argv[++i]);
		} else if (!strcmp(argv[i], "--dump")) {
			dump = true;
		} else if (!strcmp(argv[i], "--mode") && i + 1 < argc) {
			want = atoi(argv[++i]);
		}
	}
	if (!test)
		return CameraWindow(want);
	if (!CameraOpen(want, true)) {
		CamLog("[camera]: test FAIL \r\n");
		return 1;
	}
	int ret = CameraTest(test, dump);
	CameraClose();
	return ret;
}
