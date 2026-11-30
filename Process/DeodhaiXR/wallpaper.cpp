/**
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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
 * wallpaper.cpp -- desktop wallpaper decode and the 2D cross fade.
 */

#include "wallpaper.h"
#include "surface.h"
#include "backdirty.h"
#include "deodxr.h"
#include "compose3d.h"
#include "nanojpg.h"
#include <string.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/_ketime.h>

#define DEODHAI_WALLPAPER_MAX_FILE (16u << 20)

extern void _set_always_on_top_update(bool update);

/* 2D fade, back surface from fadeFrom to fadeTo */
static uint32_t* fadeFrom;
static uint32_t* fadeTo;
static size_t fadeBytes;
static uint64_t fadeStart;
static bool fadeActive;
static int fadeW, fadeH;

/* panorama of the boot wallpaper, handed to the 3D compositor once it exists */
static uint32_t* startupPano;
static int startupPanoW, startupPanoH;

/**
 * @brief DeodhaiWallpaperMap -- anonymous memory for an image
 */
static uint32_t* DeodhaiWallpaperMap(size_t bytes) {
	if (!bytes)
		return NULL;
	return (uint32_t*)_KeMemMap(NULL, bytes, 0, 0, MEMMAP_NO_FILEDESC, 0);
}

/**
 * @brief DeodhaiWallpaperAlloc -- allocator for the JPEG decoder
 */
static void* DeodhaiWallpaperAlloc(uint32_t size) {
	return malloc(size);
}

/**
 * @brief DeodhaiWallpaperFree -- release for the JPEG decoder
 */
static void DeodhaiWallpaperFree(void* p) {
	free(p);
}

/**
 * @brief DeodhaiWallpaperPixel -- one decoded pixel as opaque ARGB
 */
static inline uint32_t DeodhaiWallpaperPixel(const uint8_t* img, size_t index, int comps) {
	if (comps == 1) {
		uint32_t v = img[index];
		return 0xFF000000u | (v << 16) | (v << 8) | v;
	}
	const uint8_t* p = img + index * 3;
	return 0xFF000000u | ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
}

/**
 * @brief DeodhaiWallpaperDecode -- read a JPEG file into a screen sized
 * image (cover fit) and, for a panorama, a full resolution texture
 */
bool DeodhaiWallpaperDecode(const char* path, int w, int h, DeodhaiWallpaper* out) {
	memset(out, 0, sizeof(DeodhaiWallpaper));
	if (!path || !path[0] || w <= 0 || h <= 0)
		return false;
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0) {
		_KePrint("[deodhaiXR]: wallpaper %s not found\r\n", path);
		return false;
	}
	XEFileStatus stat;
	memset(&stat, 0, sizeof(XEFileStatus));
	_KeFileStat(fd, &stat);
	if (stat.size == 0 || stat.size > DEODHAI_WALLPAPER_MAX_FILE) {
		_KeCloseFile(fd);
		return false;
	}
	size_t alloc = ((size_t)stat.size + 4095) & ~(size_t)4095;
	uint8_t* data = (uint8_t*)_KeMemMap(NULL, alloc, 0, 0, MEMMAP_NO_FILEDESC, 0);
	if (!data) {
		_KeCloseFile(fd);
		return false;
	}
	memset(data, 0, alloc);
	_KeReadFile(fd, data, (size_t)stat.size);
	_KeCloseFile(fd);

	bool ok = false;
	Jpeg::Decoder* dec = new Jpeg::Decoder(data, (uint32_t)alloc, DeodhaiWallpaperAlloc, DeodhaiWallpaperFree);
	if (dec && dec->GetResult() == Jpeg::Decoder::OK) {
		int iw = dec->GetWidth(), ih = dec->GetHeight();
		int comps = dec->IsColor() ? 3 : 1;
		const uint8_t* img = dec->GetImage();
		uint32_t* flat = (iw > 0 && ih > 0 && img) ? DeodhaiWallpaperMap((size_t)w * (size_t)h * 4) : NULL;
		if (flat) {
			/* source pixels per screen pixel, 16.16: the smaller ratio covers
			 * the whole screen, the other axis is cropped around the centre */
			uint64_t stepX = ((uint64_t)iw << 16) / (uint64_t)w;
			uint64_t stepY = ((uint64_t)ih << 16) / (uint64_t)h;
			uint64_t step = stepX < stepY ? stepX : stepY;
			if (!step)
				step = 1;
			int srcW = (int)((step * (uint64_t)w) >> 16);
			int srcH = (int)((step * (uint64_t)h) >> 16);
			int ox = (iw - srcW) / 2, oy = (ih - srcH) / 2;
			if (ox < 0)
				ox = 0;
			if (oy < 0)
				oy = 0;
			for (int y = 0; y < h; y++) {
				int sy = oy + (int)(((uint64_t)y * step + (step >> 1)) >> 16);
				if (sy >= ih)
					sy = ih - 1;
				uint32_t* row = flat + (size_t)y * (size_t)w;
				size_t base = (size_t)sy * (size_t)iw;
				for (int x = 0; x < w; x++) {
					int sx = ox + (int)(((uint64_t)x * step + (step >> 1)) >> 16);
					if (sx >= iw)
						sx = iw - 1;
					row[x] = DeodhaiWallpaperPixel(img, base + (size_t)sx, comps);
				}
			}
			out->flat = flat;
			ok = true;
			if ((float)iw >= (float)ih * DEODHAI_WALLPAPER_PANO_RATIO) {
				uint32_t* pano = DeodhaiWallpaperMap((size_t)iw * (size_t)ih * 4);
				if (pano) {
					for (size_t i = 0; i < (size_t)iw * (size_t)ih; i++)
						pano[i] = DeodhaiWallpaperPixel(img, i, comps);
					out->pano = pano;
					out->panoW = iw;
					out->panoH = ih;
				}
			}
		}
	} else {
		_KePrint("[deodhaiXR]: wallpaper %s is not a usable JPEG\r\n", path);
	}
	delete dec;
	_KeMemUnmap(data, alloc);
	return ok;
}

/**
 * @brief DeodhaiWallpaperBlend -- out = a + (b - a) * alpha / 256 per pixel
 */
void DeodhaiWallpaperBlend(uint32_t* out, const uint32_t* a, const uint32_t* b, size_t count, int alpha) {
	if (alpha <= 0) {
		if (out != a)
			memcpy(out, (void*)a, count * 4);
		return;
	}
	if (alpha >= 256) {
		if (out != b)
			memcpy(out, (void*)b, count * 4);
		return;
	}
	uint32_t ia = (uint32_t)(256 - alpha), ib = (uint32_t)alpha;
	for (size_t i = 0; i < count; i++) {
		uint32_t pa = a[i], pb = b[i];
		uint32_t rb = (((pa & 0x00FF00FFu) * ia + (pb & 0x00FF00FFu) * ib) >> 8) & 0x00FF00FFu;
		uint32_t g = (((pa & 0x0000FF00u) * ia + (pb & 0x0000FF00u) * ib) >> 8) & 0x0000FF00u;
		out[i] = 0xFF000000u | rb | g;
	}
}

/**
 * @brief DeodhaiWallpaperEase -- smooth fade progress, 0..256
 */
int DeodhaiWallpaperEase(uint64_t start, uint64_t now) {
	if (now <= start)
		return 0;
	uint64_t t = ((now - start) * 256) / DEODHAI_WALLPAPER_FADE_MS;
	if (t >= 256)
		return 256;
	/* smoothstep: t * t * (3 - 2t), in 1/256 units */
	return (int)((t * t * (768 - 2 * t)) >> 16);
}

/**
 * @brief DeodhaiWallpaperFadeRelease -- end the 2D fade and free its images
 */
static void DeodhaiWallpaperFadeRelease() {
	if (fadeFrom)
		_KeMemUnmap(fadeFrom, fadeBytes);
	if (fadeTo)
		_KeMemUnmap(fadeTo, fadeBytes);
	fadeFrom = fadeTo = NULL;
	fadeActive = false;
}

/**
 * @brief DeodhaiWallpaperDrawStartup -- decode the boot wallpaper into the
 * back surface, no fade
 */
bool DeodhaiWallpaperDrawStartup(ChCanvas* canv, const char* path) {
	int w = (int)canv->canvasWidth, h = (int)canv->canvasHeight;
	uint32_t* back = DeoGetBackSurface();
	if (!back)
		return false;
	DeodhaiWallpaper wp;
	if (!DeodhaiWallpaperDecode(path, w, h, &wp))
		return false;
	memcpy(back, wp.flat, (size_t)w * (size_t)h * 4);
	_KeMemUnmap(wp.flat, (size_t)w * (size_t)h * 4);
	if (startupPano)
		_KeMemUnmap(startupPano, (size_t)startupPanoW * (size_t)startupPanoH * 4);
	startupPano = wp.pano;
	startupPanoW = wp.panoW;
	startupPanoH = wp.panoH;
	return true;
}

/**
 * @brief DeodhaiWallpaperStartup3D -- give the boot wallpaper's panorama to
 * the 3D compositor
 * @return true when the boot wallpaper is a panorama
 */
bool DeodhaiWallpaperStartup3D() {
	if (!startupPano)
		return false;
	Deodhai3DSetWallpaper(NULL, startupPano, startupPanoW, startupPanoH, false);
	startupPano = NULL;
	return true;
}

/**
 * @brief DeodhaiWallpaperApply -- switch to a new wallpaper with a fade
 */
bool DeodhaiWallpaperApply(ChCanvas* canv, const char* path) {
	int w = (int)canv->canvasWidth, h = (int)canv->canvasHeight;
	size_t bytes = (size_t)w * (size_t)h * 4;
	DeodhaiWallpaper wp;
	if (!DeodhaiWallpaperDecode(path, w, h, &wp))
		return false;
	_KePrint("[deodhaiXR]: wallpaper %s\r\n", path);

	/* the 3D compositor keeps its own copy and, while active, fades itself */
	bool space = Deodhai3DEnabled();
	Deodhai3DSetWallpaper(wp.flat, wp.pano, wp.panoW, wp.panoH, space);
	if (space) {
		_KeMemUnmap(wp.flat, bytes);
		DeodhaiWallpaperFadeRelease();
		return true;
	}

	uint32_t* back = DeoGetBackSurface();
	if (!back) {
		_KeMemUnmap(wp.flat, bytes);
		return false;
	}
	if (fadeActive && (fadeW != w || fadeH != h))
		DeodhaiWallpaperFadeRelease();
	fadeW = w;
	fadeH = h;
	fadeBytes = bytes;
	if (!fadeFrom)
		fadeFrom = DeodhaiWallpaperMap(bytes);
	if (fadeTo)
		_KeMemUnmap(fadeTo, bytes);
	fadeTo = wp.flat;
	if (!fadeFrom) {
		/* no memory for the old picture: switch at once */
		memcpy(back, fadeTo, bytes);
		DeodhaiWallpaperFadeRelease();
		DeoBakeScreenBlur(w, h);
		BackDirtyAdd(0, 0, w, h);
		DeodhaiUpdateBits(true, false);
		_set_always_on_top_update(true);
		return true;
	}
	/* from what is on screen now, a fade in progress included */
	memcpy(fadeFrom, back, bytes);
	fadeStart = _KeGetCurrentMS();
	fadeActive = true;
	return true;
}

/**
 * @brief DeodhaiWallpaperStep -- advance the 2D fade, once per frame
 */
void DeodhaiWallpaperStep() {
	if (!fadeActive)
		return;
	/* 3D switched on meanwhile: its copy already holds the new wallpaper */
	if (Deodhai3DEnabled()) {
		DeodhaiWallpaperFadeRelease();
		return;
	}
	uint32_t* back = DeoGetBackSurface();
	if (!back) {
		DeodhaiWallpaperFadeRelease();
		return;
	}
	int a = DeodhaiWallpaperEase(fadeStart, _KeGetCurrentMS());
	DeodhaiWallpaperBlend(back, fadeFrom, fadeTo, (size_t)fadeW * (size_t)fadeH, a);
	if (a >= 256) {
		DeodhaiWallpaperFadeRelease();
		DeoBakeScreenBlur(fadeW, fadeH);
	}
	BackDirtyAdd(0, 0, fadeW, fadeH);
	DeodhaiUpdateBits(true, false);
	_set_always_on_top_update(true);
}

/**
 * @brief DeodhaiWallpaperFading -- whether a 2D fade is running
 */
bool DeodhaiWallpaperFading() {
	return fadeActive;
}
