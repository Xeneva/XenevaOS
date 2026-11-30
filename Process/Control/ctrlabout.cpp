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
 * ctrlabout.cpp -- About page: kernel, processor, memory and storage.
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <stdlib.h>
#include <sys/utsname.h>

#define ABOUT_MAX_CPUS	 16
#define ABOUT_MAX_DISKS	 8
#define ABOUT_INFO_ROW	 38
#define ABOUT_REFRESH_MS 2000
#define ABOUT_LOGO_PATH	 "/icons/GoIcon.bmp"
#define ABOUT_LOGO_MAX	 128
#define ABOUT_LOGO_RED	 0xFFC8102E
#define ABOUT_LOGO_DEEP	 0xFF8E1A22

typedef struct _about_disk_ {
	char name[40];
	char mount[32];
	uint64_t bytes;
} AboutDisk;

static ControlPage aboutPage;
static struct utsname aboutName;
static int aboutCores;
static XEMemStats aboutMem;
static AboutDisk aboutDisks[ABOUT_MAX_DISKS];
static int aboutDiskCount;
static uint64_t aboutLastRefresh;
static uint32_t* aboutLogo;
static int aboutLogoW, aboutLogoH;
static bool aboutLogoTried;

/**
 * @brief ControlAboutSize -- bytes as a short readable size
 */
static void ControlAboutSize(uint64_t bytes, char* out, int cap) {
	const char* unit[] = { "B", "KB", "MB", "GB", "TB" };
	int u = 0;
	uint64_t whole = bytes, frac = 0;
	while (whole >= 1024 && u < 4) {
		frac = (whole % 1024) * 10 / 1024;
		whole /= 1024;
		u++;
	}
	if (u >= 2 && whole < 100)
		snprintf(out, cap, "%u.%u %s", (unsigned)whole, (unsigned)frac, unit[u]);
	else
		snprintf(out, cap, "%u %s", (unsigned)whole, unit[u]);
}

/**
 * @brief ControlAboutMix -- colour between lo (t = 0) and hi (t = 255),
 * RGB only
 */
static uint32_t ControlAboutMix(uint32_t lo, uint32_t hi, uint32_t t) {
	uint32_t it = 255 - t;
	uint32_t r = (((lo >> 16) & 0xFF) * it + ((hi >> 16) & 0xFF) * t) / 255;
	uint32_t g = (((lo >> 8) & 0xFF) * it + ((hi >> 8) & 0xFF) * t) / 255;
	uint32_t b = ((lo & 0xFF) * it + (hi & 0xFF) * t) / 255;
	return (r << 16) | (g << 8) | b;
}

/**
 * @brief ControlAboutLoadLogo -- read the XenevaOS bird (32 bit BMP with
 * alpha) into ARGB pixels, top row first
 */
static void ControlAboutLoadLogo() {
	if (aboutLogoTried)
		return;
	aboutLogoTried = true;
	int fd = _KeOpenFile((char*)ABOUT_LOGO_PATH, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return;
	XEFileStatus stat;
	memset(&stat, 0, sizeof(stat));
	_KeFileStat(fd, &stat);
	if (stat.size < 54 || stat.size > (1u << 20)) {
		_KeCloseFile(fd);
		return;
	}
	uint8_t* file = (uint8_t*)malloc((size_t)stat.size);
	if (!file) {
		_KeCloseFile(fd);
		return;
	}
	size_t got = _KeReadFile(fd, file, (size_t)stat.size);
	_KeCloseFile(fd);

	uint32_t offset = 0;
	int32_t w = 0, h = 0;
	uint16_t bpp = 0;
	if (got >= 54 && file[0] == 'B' && file[1] == 'M') {
		memcpy(&offset, file + 10, 4);
		memcpy(&w, file + 18, 4);
		memcpy(&h, file + 22, 4);
		memcpy(&bpp, file + 28, 2);
	}
	bool topDown = h < 0;
	if (topDown)
		h = -h;
	size_t pitch = (size_t)w * 4;
	if (bpp != 32 || w <= 0 || h <= 0 || w > ABOUT_LOGO_MAX || h > ABOUT_LOGO_MAX || offset >= got ||
		pitch * (size_t)h > got - offset) {
		free(file);
		return;
	}
	aboutLogo = (uint32_t*)malloc(pitch * (size_t)h);
	if (aboutLogo) {
		/* the art is white with grey shading for a dark bar: dye it the
		 * dock's red, the shading becoming the mix of deep and bright red */
		for (int row = 0; row < h; row++) {
			int src = topDown ? row : h - 1 - row;
			const uint8_t* in = file + offset + (size_t)src * pitch;
			uint32_t* out = aboutLogo + (size_t)row * w;
			for (int col = 0; col < w; col++) {
				const uint8_t* p = in + col * 4;
				uint32_t a = p[3] + (p[3] >> 1);
				if (a > 255)
					a = 255;
				uint32_t lum = (p[2] * 77 + p[1] * 150 + p[0] * 29) >> 8;
				out[col] = (a << 24) | ControlAboutMix(ABOUT_LOGO_DEEP, ABOUT_LOGO_RED, lum);
			}
		}
		aboutLogoW = w;
		aboutLogoH = h;
	}
	free(file);
}

/**
 * @brief ControlAboutRead -- collect system information
 */
static void ControlAboutRead() {
	memset(&aboutName, 0, sizeof(aboutName));
	uname(&aboutName);

	static XECpuStats cpus[ABOUT_MAX_CPUS];
	int n = _KeGetCPUStats(cpus, ABOUT_MAX_CPUS);
	aboutCores = 0;
	for (int i = 0; i < n; i++)
		if (cpus[i].online & XE_CPU_ONLINE)
			aboutCores++;
	if (!aboutCores && n > 0)
		aboutCores = n;

	memset(&aboutMem, 0, sizeof(aboutMem));
	_KeGetMemStats(&aboutMem, NULL, 0);

	aboutDiskCount = 0;
	for (int i = 0; i < XE_MAX_STORAGE_DEVICE && aboutDiskCount < ABOUT_MAX_DISKS; i++) {
		XEVDiskInfo disk;
		memset(&disk, 0, sizeof(disk));
		if (_KeGetStorageDiskInfo((uint8_t)i, &disk) == -1)
			break;
		disk.diskname[sizeof(disk.diskname) - 1] = 0;
		AboutDisk* d = &aboutDisks[aboutDiskCount++];
		memset(d, 0, sizeof(AboutDisk));
		snprintf(d->name, sizeof(d->name), "%s", disk.diskname[0] ? disk.diskname : "Disk");
		d->bytes = disk.maxBlocks * disk.blocksSize;
		XEVDiskPartitionInfo part;
		memset(&part, 0, sizeof(part));
		if (_KeGetStoragePartitionInfo((uint8_t)i, 0, &part) != -1) {
			part.mountedName[sizeof(part.mountedName) - 1] = 0;
			snprintf(d->mount, sizeof(d->mount), "%s", part.mountedName);
		}
	}
}

/**
 * @brief ControlAboutRow -- label on the left, value on the right
 */
static void ControlAboutRow(ChCanvas* canv, int y, const char* label, const char* value, bool divider) {
	int x = ControlCardX();
	int right = x + ControlCardW(&aboutPage) - 16;
	if (divider)
		ControlDrawDivider(canv, y);
	ControlDrawText(canv, label, x + 16, y + 24, CONTROL_FONT_BODY - 1, CONTROL_COLOR_TEXT);
	ControlDrawTextRight(canv, value, right, y + 24, CONTROL_FONT_BODY - 1, CONTROL_COLOR_TEXT_DIM);
}

/**
 * @brief ControlAboutPaint -- the whole page
 */
static int ControlAboutPaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int y = ControlDrawPageHeader(canv, page);
	char text[96], a[24], b[24];

	/* banner: the bird, or a plain accent tile when the icon is missing */
	ControlDrawCard(canv, x, y, w, 84);
	int textX = x + 82;
	if (aboutLogo) {
		ControlDrawImage(canv, x + 18, y + (84 - aboutLogoH) / 2, aboutLogoW, aboutLogoH, aboutLogo, true);
		textX = x + 18 + aboutLogoW + 14;
	} else {
		ControlFillRounded(canv, x + 18, y + 18, 48, 48, 12, CONTROL_COLOR_ACCENT);
	}
	ControlDrawText(canv, "XenevaOS", textX, y + 38, 20, CONTROL_COLOR_TEXT);
	snprintf(text, sizeof(text), "%s %s", aboutName.sysname[0] ? aboutName.sysname : "XenevaOS",
			 aboutName.osrelease);
	ControlDrawText(canv, text, textX, y + 60, CONTROL_FONT_SMALL + 1, CONTROL_COLOR_TEXT_DIM);
	y += 84 + 20;

	/* system */
	y = ControlDrawSection(canv, "System", y);
	ControlDrawCard(canv, x, y, w, ABOUT_INFO_ROW * 5);
	snprintf(text, sizeof(text), "Aurora %s", aboutName.release);
	ControlAboutRow(canv, y, "Kernel", text, false);
	ControlAboutRow(canv, y + ABOUT_INFO_ROW, "Architecture", aboutName.machine[0] ? aboutName.machine : "Unknown",
					true);
	snprintf(text, sizeof(text), "%d %s", aboutCores, aboutCores == 1 ? "core" : "cores");
	ControlAboutRow(canv, y + ABOUT_INFO_ROW * 2, "Processor", text, true);
	ControlAboutSize(aboutMem.used_bytes, a, sizeof(a));
	ControlAboutSize(aboutMem.total_bytes, b, sizeof(b));
	snprintf(text, sizeof(text), "%s used of %s", a, b);
	ControlAboutRow(canv, y + ABOUT_INFO_ROW * 3, "Memory", text, true);
	uint64_t up = ControlNowMs() / 1000;
	if (up >= 3600)
		snprintf(text, sizeof(text), "%u h %u min", (unsigned)(up / 3600), (unsigned)(up / 60 % 60));
	else
		snprintf(text, sizeof(text), "%u min %u s", (unsigned)(up / 60), (unsigned)(up % 60));
	ControlAboutRow(canv, y + ABOUT_INFO_ROW * 4, "Running for", text, true);
	y += ABOUT_INFO_ROW * 5 + 20;

	/* storage */
	y = ControlDrawSection(canv, "Storage", y);
	int rows = aboutDiskCount ? aboutDiskCount : 1;
	ControlDrawCard(canv, x, y, w, ABOUT_INFO_ROW * rows);
	if (!aboutDiskCount)
		ControlAboutRow(canv, y, "Storage", "No disk found", false);
	for (int i = 0; i < aboutDiskCount; i++) {
		const char* m = aboutDisks[i].mount;
		const char* slash = (m[0] && m[0] != '/') ? "/" : "";
		if (aboutDisks[i].bytes) {
			ControlAboutSize(aboutDisks[i].bytes, a, sizeof(a));
			if (m[0])
				snprintf(text, sizeof(text), "%s, mounted at %s%s", a, slash, m);
			else
				snprintf(text, sizeof(text), "%s", a);
		} else if (m[0]) {
			snprintf(text, sizeof(text), "Mounted at %s%s", slash, m);
		} else {
			snprintf(text, sizeof(text), "Not mounted");
		}
		ControlAboutRow(canv, y + ABOUT_INFO_ROW * i, aboutDisks[i].name, text, i != 0);
	}
	y += ABOUT_INFO_ROW * rows + 20;

	ControlDrawText(canv, "Copyright (C) Xeneva Private Limited", x + 4, y + 14,
					CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
	y += 24;
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlAboutEnter -- refresh the information when the page opens
 */
static void ControlAboutEnter(ControlPage* page) {
	(void)page;
	ControlAboutLoadLogo();
	ControlAboutRead();
	aboutLastRefresh = ControlNowMs();
}

/**
 * @brief ControlAboutTick -- keep memory use and uptime current
 */
static void ControlAboutTick(ControlPage* page, uint64_t now) {
	if (now - aboutLastRefresh < ABOUT_REFRESH_MS)
		return;
	aboutLastRefresh = now;
	memset(&aboutMem, 0, sizeof(aboutMem));
	_KeGetMemStats(&aboutMem, NULL, 0);
	ControlPageRefresh(page);
}

/**
 * @brief ControlAboutPage -- the About page
 */
ControlPage* ControlAboutPage() {
	ControlPageInit(&aboutPage);
	aboutPage.title = "About";
	aboutPage.subtitle = "This device and the system it runs";
	aboutPage.flags = CONTROL_PAGE_TICKS;
	aboutPage.Paint = ControlAboutPaint;
	aboutPage.Enter = ControlAboutEnter;
	aboutPage.Tick = ControlAboutTick;
	return &aboutPage;
}
