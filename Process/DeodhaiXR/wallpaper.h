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
 * wallpaper.h -- the desktop wallpaper: JPEG decode into a screen sized
 * image (cover fit, centred crop) and the cross fade from the old
 * wallpaper to the new one.
 *
 * The wallpaper lives in the back surface (DeoGetBackSurface). In 2D the
 * fade runs here, one blend of the back surface per frame. In 3D the
 * compositor fades its own rendered panorama (compose3d.cpp), this module
 * only hands it the new images.
 *
 * A wallpaper at least DEODHAI_WALLPAPER_PANO_RATIO times wider than tall
 * is also used as a full 360 degree panorama for the 3D space.
 */

#ifndef __DEODHAI_WALLPAPER_H__
#define __DEODHAI_WALLPAPER_H__

#include <stdint.h>
#include <stddef.h>
#include <chitralekha.h>

#define DEODHAI_WALLPAPER_FADE_MS	 450
#define DEODHAI_WALLPAPER_PANO_RATIO 2.5f

/**
 * @brief DeodhaiWallpaper -- a decoded wallpaper
 */
typedef struct _deodhai_wallpaper_ {
	uint32_t* flat;	 /* screen sized, opaque, W x H */
	uint32_t* pano;	 /* full resolution texture when the image is a panorama, else NULL */
	int panoW;
	int panoH;
} DeodhaiWallpaper;

/**
 * @brief DeodhaiWallpaperDecode -- read a JPEG file into a screen sized
 * image and, for a panorama, a full resolution texture
 * @param path -- file to read
 * @param w -- screen width
 * @param h -- screen height
 * @param out -- receives the images, owned by the caller
 * @return true on success
 */
extern bool DeodhaiWallpaperDecode(const char* path, int w, int h, DeodhaiWallpaper* out);

/**
 * @brief DeodhaiWallpaperBlend -- out = a + (b - a) * alpha / 256 per pixel
 * @param out -- destination, may be a
 * @param a -- start image
 * @param b -- end image
 * @param count -- number of pixels
 * @param alpha -- 0 gives a, 256 gives b
 */
extern void DeodhaiWallpaperBlend(uint32_t* out, const uint32_t* a, const uint32_t* b, size_t count, int alpha);

/**
 * @brief DeodhaiWallpaperEase -- fade progress for a start time,
 * 0 at the start, 256 once DEODHAI_WALLPAPER_FADE_MS have passed
 * @param start -- start time in milliseconds
 * @param now -- current time in milliseconds
 */
extern int DeodhaiWallpaperEase(uint64_t start, uint64_t now);

/**
 * @brief DeodhaiWallpaperDrawStartup -- decode the boot wallpaper straight
 * into the back surface, no fade
 * @param canv -- compositor canvas
 * @param path -- file to read
 * @return true when the wallpaper was drawn
 */
extern bool DeodhaiWallpaperDrawStartup(ChCanvas* canv, const char* path);

/**
 * @brief DeodhaiWallpaperStartup3D -- give the boot wallpaper's panorama to
 * the 3D compositor, after Deodhai3DInitialise
 * @return true when the boot wallpaper is a panorama
 */
extern bool DeodhaiWallpaperStartup3D();

/**
 * @brief DeodhaiWallpaperApply -- switch to a new wallpaper with a fade
 * @param canv -- compositor canvas
 * @param path -- file to read
 * @return true when the file was usable
 */
extern bool DeodhaiWallpaperApply(ChCanvas* canv, const char* path);

/**
 * @brief DeodhaiWallpaperStep -- advance the 2D fade, once per frame
 * before composing
 */
extern void DeodhaiWallpaperStep();

/**
 * @brief DeodhaiWallpaperFading -- whether a 2D fade is running
 */
extern bool DeodhaiWallpaperFading();

#endif
