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
 * ctrlappearance.cpp -- Appearance page: the desktop wallpaper and the 3D
 * space.
 *
 * Wallpapers are the JPEG pictures in the root of the system image and in
 * the WALLPAPR folder of the settings disk. Their thumbnails are decoded on
 * the worker thread and appear as they become ready.
 *
 * A choice is saved to the shared settings (desktop.wallpaper,
 * desktop.space3d), where DeodhaiXR reads it at start, and sent to the
 * running DeodhaiXR through its root postbox, which fades to the new
 * wallpaper or switches the 3D space at once.
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/_keipcpostbox.h>
#include <sys/iocodes.h>
#include <sys/ctrlsettings.h>
#include <nanojpg.h>

#define APPEAR_MAX_WALLPAPERS 32
#define APPEAR_PATH_MAX		  96
#define APPEAR_NAME_MAX		  32
#define APPEAR_THUMB_W		  152
#define APPEAR_THUMB_H		  96
#define APPEAR_GAP			  14
#define APPEAR_LABEL_H		  24
#define APPEAR_CARD_PAD		  16
#define APPEAR_MIN_W		  640
#define APPEAR_MIN_H		  400
#define APPEAR_MAX_FILE		  (16u << 20)
#define APPEAR_USER_DIR		  "WALLPAPR"

#define APPEAR_THUMB_PENDING 0
#define APPEAR_THUMB_READY	 1
#define APPEAR_THUMB_FAILED	 -1

typedef struct _appear_wallpaper_ {
	char path[APPEAR_PATH_MAX];
	char name[APPEAR_NAME_MAX];
	uint32_t* thumb;
	int state;
} AppearWallpaper;

static ControlPage appearPage;
static AppearWallpaper appearList[APPEAR_MAX_WALLPAPERS];
static int appearCount;
static bool appearScanned;
static char appearCurrent[APPEAR_PATH_MAX];
static ChOnOffButton* appearSpace;
static bool appearSpaceOn = true;
static int appearHover = -1;
static bool appearJobRunning;
static int appearShownReady;

/* grid layout, page coordinates, set by ControlAppearancePaint */
static int appearGridX, appearGridY, appearCols;
static int appearVisible[APPEAR_MAX_WALLPAPERS];
static int appearVisibleCount;

/* friendly names for the pictures shipped with the system */
static const struct {
	const char* file;
	const char* name;
} appearKnownNames[] = {
	{ "XE1_2.jpg", "Terraces" },
	{ "XE1_3.jpg", "Evening Field" },
	{ "XEArch.jpg", "Glass Towers" },
	{ "snow.jpg", "Snow Peak" },
};

/**
 * @brief ControlAppearanceSameText -- case insensitive string compare
 */
static bool ControlAppearanceSameText(const char* a, const char* b) {
	while (*a && *b) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
			return false;
		a++;
		b++;
	}
	return *a == *b;
}

/**
 * @brief ControlAppearanceIsJpeg -- whether a file name ends in .jpg or .jpeg
 */
static bool ControlAppearanceIsJpeg(const char* name) {
	const char* dot = strrchr(name, '.');
	if (!dot)
		return false;
	return ControlAppearanceSameText(dot, ".jpg") || ControlAppearanceSameText(dot, ".jpeg");
}

/**
 * @brief ControlAppearanceNameOf -- the label shown under a thumbnail
 */
static void ControlAppearanceNameOf(const char* file, char* out, int cap) {
	for (size_t i = 0; i < sizeof(appearKnownNames) / sizeof(appearKnownNames[0]); i++) {
		if (ControlAppearanceSameText(file, appearKnownNames[i].file)) {
			snprintf(out, cap, "%s", appearKnownNames[i].name);
			return;
		}
	}
	/* file name without the extension, '_' as a space, first letter upper */
	int n = 0;
	for (const char* p = file; *p && *p != '.' && n < cap - 1; p++)
		out[n++] = (*p == '_') ? ' ' : *p;
	out[n] = 0;
	if (n && islower((unsigned char)out[0]))
		out[0] = (char)toupper((unsigned char)out[0]);
}

/**
 * @brief ControlAppearanceAddDir -- add the JPEG files of one directory
 */
static void ControlAppearanceAddDir(const char* dir) {
	int dirfd = _KeOpenDir((char*)dir);
	if (dirfd < 0)
		return;
	XEDirectoryEntry dirent;
	memset(&dirent, 0, sizeof(dirent));
	int prevIndex = -1;
	for (int guard = 0; guard < 256 && appearCount < APPEAR_MAX_WALLPAPERS; guard++) {
		if (dirent.index == -1)
			break;
		prevIndex = dirent.index;
		dirent.flags = 0;
		memset(dirent.filename, 0, sizeof(dirent.filename));
		int code = _KeReadDir(dirfd, &dirent);
		if (dirent.index == -1)
			break;
		if (code == -1 && dirent.index == prevIndex)
			break;
		if (code == -1 || !dirent.filename[0] || (dirent.flags & FILE_DIRECTORY))
			continue;
		dirent.filename[sizeof(dirent.filename) - 1] = 0;
		if (!ControlAppearanceIsJpeg(dirent.filename))
			continue;
		AppearWallpaper* wp = &appearList[appearCount];
		memset(wp, 0, sizeof(AppearWallpaper));
		const char* sep = (dir[0] == '/' && dir[1] == 0) ? "" : "/";
		snprintf(wp->path, sizeof(wp->path), "%s%s%s", dir, sep, dirent.filename);
		ControlAppearanceNameOf(dirent.filename, wp->name, sizeof(wp->name));
		wp->state = APPEAR_THUMB_PENDING;
		appearCount++;
	}
	_KeCloseFile(dirfd);
}

/**
 * @brief ControlAppearanceScan -- build the wallpaper list
 */
static void ControlAppearanceScan() {
	ControlAppearanceAddDir("/");
	char root[16], dir[48];
	if (ControlSettingsStorageRoot(root, sizeof(root)) == 0) {
		snprintf(dir, sizeof(dir), "%s/%s", root, APPEAR_USER_DIR);
		ControlAppearanceAddDir(dir);
	}
	appearScanned = true;
}

/**
 * @brief ControlAppearanceAlloc -- allocator for the JPEG decoder
 */
static void* ControlAppearanceAlloc(uint32_t size) {
	return malloc(size);
}

/**
 * @brief ControlAppearanceFree -- release for the JPEG decoder
 */
static void ControlAppearanceFree(void* p) {
	free(p);
}

/**
 * @brief ControlAppearanceMakeThumb -- decode one picture into a
 * APPEAR_THUMB_W x APPEAR_THUMB_H thumbnail, centre cropped, each thumbnail
 * pixel the average of the picture pixels it covers
 * @return the thumbnail, NULL when the file is not a usable wallpaper
 */
static uint32_t* ControlAppearanceMakeThumb(const char* path) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return NULL;
	XEFileStatus stat;
	memset(&stat, 0, sizeof(stat));
	_KeFileStat(fd, &stat);
	if (stat.size == 0 || stat.size > APPEAR_MAX_FILE) {
		_KeCloseFile(fd);
		return NULL;
	}
	uint8_t* data = (uint8_t*)malloc((size_t)stat.size + 64);
	if (!data) {
		_KeCloseFile(fd);
		return NULL;
	}
	memset(data, 0, (size_t)stat.size + 64);
	_KeReadFile(fd, data, (size_t)stat.size);
	_KeCloseFile(fd);

	uint32_t* thumb = NULL;
	Jpeg::Decoder* dec =
		new Jpeg::Decoder(data, (uint32_t)stat.size + 64, ControlAppearanceAlloc, ControlAppearanceFree);
	if (dec && dec->GetResult() == Jpeg::Decoder::OK) {
		int iw = dec->GetWidth(), ih = dec->GetHeight();
		int comps = dec->IsColor() ? 3 : 1;
		const uint8_t* img = dec->GetImage();
		if (img && iw >= APPEAR_MIN_W && ih >= APPEAR_MIN_H)
			thumb = (uint32_t*)malloc((size_t)APPEAR_THUMB_W * APPEAR_THUMB_H * 4);
		if (thumb) {
			/* the largest centred region with the thumbnail's shape */
			int srcW = iw, srcH = (int)((int64_t)iw * APPEAR_THUMB_H / APPEAR_THUMB_W);
			if (srcH > ih) {
				srcH = ih;
				srcW = (int)((int64_t)ih * APPEAR_THUMB_W / APPEAR_THUMB_H);
			}
			int ox = (iw - srcW) / 2, oy = (ih - srcH) / 2;
			for (int ty = 0; ty < APPEAR_THUMB_H; ty++) {
				int y0 = oy + ty * srcH / APPEAR_THUMB_H;
				int y1 = oy + (ty + 1) * srcH / APPEAR_THUMB_H;
				if (y1 <= y0)
					y1 = y0 + 1;
				for (int tx = 0; tx < APPEAR_THUMB_W; tx++) {
					int x0 = ox + tx * srcW / APPEAR_THUMB_W;
					int x1 = ox + (tx + 1) * srcW / APPEAR_THUMB_W;
					if (x1 <= x0)
						x1 = x0 + 1;
					uint32_t r = 0, g = 0, b = 0, n = 0;
					for (int sy = y0; sy < y1 && sy < ih; sy++) {
						const uint8_t* row = img + (size_t)sy * iw * comps;
						for (int sx = x0; sx < x1 && sx < iw; sx++) {
							const uint8_t* p = row + (size_t)sx * comps;
							if (comps == 1) {
								r += p[0];
								g += p[0];
								b += p[0];
							} else {
								r += p[0];
								g += p[1];
								b += p[2];
							}
							n++;
						}
					}
					if (!n)
						n = 1;
					thumb[ty * APPEAR_THUMB_W + tx] = 0xFF000000u | ((r / n) << 16) | ((g / n) << 8) | (b / n);
				}
			}
		}
	}
	delete dec;
	free(data);
	return thumb;
}

/**
 * @brief ControlAppearanceThumbJob -- worker job, decodes every pending
 * thumbnail
 */
static void ControlAppearanceThumbJob(void* arg) {
	(void)arg;
	for (int i = 0; i < appearCount; i++) {
		AppearWallpaper* wp = &appearList[i];
		if (__atomic_load_n(&wp->state, __ATOMIC_ACQUIRE) != APPEAR_THUMB_PENDING)
			continue;
		uint32_t* thumb = ControlAppearanceMakeThumb(wp->path);
		wp->thumb = thumb;
		__atomic_store_n(&wp->state, thumb ? APPEAR_THUMB_READY : APPEAR_THUMB_FAILED, __ATOMIC_RELEASE);
	}
}

/**
 * @brief ControlAppearanceQueueThumbs -- start the thumbnail job when
 * there is work and the worker is free
 */
static void ControlAppearanceQueueThumbs() {
	if (appearJobRunning)
		return;
	bool pending = false;
	for (int i = 0; i < appearCount && !pending; i++)
		pending = __atomic_load_n(&appearList[i].state, __ATOMIC_ACQUIRE) == APPEAR_THUMB_PENDING;
	if (pending && ControlWorkerSubmit(ControlAppearanceThumbJob, NULL))
		appearJobRunning = true;
}

/**
 * @brief ControlAppearanceReadyCount -- thumbnails decoded or rejected so far
 */
static int ControlAppearanceReadyCount() {
	int n = 0;
	for (int i = 0; i < appearCount; i++)
		if (__atomic_load_n(&appearList[i].state, __ATOMIC_ACQUIRE) != APPEAR_THUMB_PENDING)
			n++;
	return n;
}

/**
 * @brief ControlAppearanceDefaultWallpaper -- the picture DeodhaiXR shows
 * when no wallpaper was chosen
 */
static const char* ControlAppearanceDefaultWallpaper() {
	ChCanvas* canv = control.win ? control.win->canv : NULL;
	if (canv && canv->screenWidth == 1920 && canv->screenHeight == 1080)
		return "/XEArch.jpg";
	if (canv && canv->screenWidth == 640 && canv->screenHeight == 480)
		return "/snow.jpg";
	return "/XE1_2.jpg";
}

/**
 * @brief ControlAppearanceSend -- post a message to DeodhaiXR's root postbox
 * @param type -- DEODHAI_MESSAGE_SET_WALLPAPER or DEODHAI_MESSAGE_SET_SPACE3D
 * @param value -- dword of the message
 * @param text -- charValue3 of the message, may be NULL
 */
static void ControlAppearanceSend(uint8_t type, uint32_t value, const char* text) {
	if (!control.app)
		return;
	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	e.type = type;
	e.dword = value;
	e.to_id = POSTBOX_ROOT_ID;
	e.from_id = control.app->currentID;
	if (text) {
		strncpy(e.charValue3, text, sizeof(e.charValue3) - 1);
		e.charValue3[sizeof(e.charValue3) - 1] = 0;
	}
	_KeFileIoControl(control.app->postboxfd, POSTBOX_PUT_EVENT, &e);
}

/**
 * @brief ControlAppearanceSelect -- make a picture the wallpaper
 */
static void ControlAppearanceSelect(int index) {
	AppearWallpaper* wp = &appearList[index];
	if (ControlAppearanceSameText(wp->path, appearCurrent))
		return;
	snprintf(appearCurrent, sizeof(appearCurrent), "%s", wp->path);
	ControlSettingsSet(CONTROL_KEY_WALLPAPER, wp->path);
	ControlSaveSettings();
	ControlAppearanceSend(DEODHAI_MESSAGE_SET_WALLPAPER, 0, wp->path);
}

/**
 * @brief ControlAppearanceSpaceAction -- the 3D space switch flipped
 */
static void ControlAppearanceSpaceAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	appearSpaceOn = ChOnOffGetValue(appearSpace) != 0;
	ControlSettingsSetInt(CONTROL_KEY_SPACE3D, appearSpaceOn ? 1 : 0);
	ControlSaveSettings();
	ControlAppearanceSend(DEODHAI_MESSAGE_SET_SPACE3D, appearSpaceOn ? 1 : 0, NULL);
	ControlPageRender(&appearPage);
}

/**
 * @brief ControlAppearanceTileAt -- the visible tile under a page point
 * @return index into appearList, -1 when none
 */
static int ControlAppearanceTileAt(int px, int py) {
	if (appearCols <= 0)
		return -1;
	for (int v = 0; v < appearVisibleCount; v++) {
		int tx = appearGridX + (v % appearCols) * (APPEAR_THUMB_W + APPEAR_GAP);
		int ty = appearGridY + (v / appearCols) * (APPEAR_THUMB_H + APPEAR_LABEL_H + APPEAR_GAP);
		if (px >= tx && px < tx + APPEAR_THUMB_W && py >= ty && py < ty + APPEAR_THUMB_H + APPEAR_LABEL_H)
			return appearVisible[v];
	}
	return -1;
}

/**
 * @brief ControlAppearanceDrawTile -- one thumbnail with its label
 */
static void ControlAppearanceDrawTile(ChCanvas* canv, int index, int tx, int ty) {
	AppearWallpaper* wp = &appearList[index];
	bool selected = ControlAppearanceSameText(wp->path, appearCurrent);
	if (selected)
		ControlFillRounded(canv, tx - 4, ty - 4, APPEAR_THUMB_W + 8, APPEAR_THUMB_H + 8, 9, CONTROL_COLOR_ACCENT);
	else if (index == appearHover)
		ControlFillRounded(canv, tx - 3, ty - 3, APPEAR_THUMB_W + 6, APPEAR_THUMB_H + 6, 8,
						   CONTROL_COLOR_SCROLLBAR);
	int state = __atomic_load_n(&wp->state, __ATOMIC_ACQUIRE);
	if (state == APPEAR_THUMB_READY && wp->thumb) {
		ControlDrawImage(canv, tx, ty, APPEAR_THUMB_W, APPEAR_THUMB_H, wp->thumb, false);
	} else {
		ControlFillRect(canv, tx, ty, APPEAR_THUMB_W, APPEAR_THUMB_H, CONTROL_COLOR_HOVER);
		const char* wait = "Loading";
		ControlDrawText(canv, wait, tx + (APPEAR_THUMB_W - ControlTextWidth(wait, CONTROL_FONT_SMALL)) / 2,
						ty + APPEAR_THUMB_H / 2 + 4, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
	}
	if (selected) {
		/* a white tick in an accent circle, top right */
		int cx = tx + APPEAR_THUMB_W - 16, cy = ty + 16;
		ControlFillRounded(canv, cx - 10, cy - 10, 20, 20, 10, CONTROL_COLOR_ACCENT);
		for (int i = 0; i < 4; i++)
			ControlFillRect(canv, cx - 5 + i, cy - 1 + i, 2, 2, 0xFFFFFFFF);
		for (int i = 0; i < 7; i++)
			ControlFillRect(canv, cx - 2 + i, cy + 2 - i, 2, 2, 0xFFFFFFFF);
	}
	char label[APPEAR_NAME_MAX];
	snprintf(label, sizeof(label), "%s", wp->name);
	while (label[0] && ControlTextWidth(label, CONTROL_FONT_SMALL) > APPEAR_THUMB_W)
		label[strlen(label) - 1] = 0;
	ControlDrawText(canv, label, tx + 2, ty + APPEAR_THUMB_H + 18, CONTROL_FONT_SMALL,
					selected ? CONTROL_COLOR_ACCENT : CONTROL_COLOR_TEXT);
}

/**
 * @brief ControlAppearancePaint -- everything on the page except the switch
 */
static int ControlAppearancePaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int y = ControlDrawPageHeader(canv, page);

	/* wallpaper grid, pictures that failed to decode are left out */
	y = ControlDrawSection(canv, "Wallpaper", y);
	appearVisibleCount = 0;
	for (int i = 0; i < appearCount; i++)
		if (__atomic_load_n(&appearList[i].state, __ATOMIC_ACQUIRE) != APPEAR_THUMB_FAILED)
			appearVisible[appearVisibleCount++] = i;
	appearCols = (w - APPEAR_CARD_PAD * 2 + APPEAR_GAP) / (APPEAR_THUMB_W + APPEAR_GAP);
	if (appearCols < 1)
		appearCols = 1;
	int rows = (appearVisibleCount + appearCols - 1) / appearCols;
	int rowH = APPEAR_THUMB_H + APPEAR_LABEL_H;
	int cardH = rows ? APPEAR_CARD_PAD * 2 + rows * rowH + (rows - 1) * APPEAR_GAP : CONTROL_ROW_HEIGHT;
	ControlDrawCard(canv, x, y, w, cardH);
	if (!appearVisibleCount) {
		ControlDrawRowLabel(canv, y, appearScanned ? "No pictures found" : "Looking for pictures", NULL);
	} else {
		int gridW = appearCols * APPEAR_THUMB_W + (appearCols - 1) * APPEAR_GAP;
		appearGridX = x + (w - gridW) / 2;
		appearGridY = y + APPEAR_CARD_PAD;
		for (int v = 0; v < appearVisibleCount; v++) {
			int tx = appearGridX + (v % appearCols) * (APPEAR_THUMB_W + APPEAR_GAP);
			int ty = appearGridY + (v / appearCols) * (rowH + APPEAR_GAP);
			ControlAppearanceDrawTile(canv, appearVisible[v], tx, ty);
		}
	}
	y += cardH + 10;
	ControlDrawText(canv, "JPEG pictures in the WALLPAPR folder of the storage disk are listed here too.", x + 4,
					y + 12, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
	y += 30;

	/* desktop */
	y = ControlDrawSection(canv, "Desktop", y);
	ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT + 8);
	ControlDrawRowLabel(canv, y + 4, "3D space",
						appearSpaceOn ? "Windows float in a space you can turn around in"
									  : "Windows sit flat on the wallpaper");
	appearSpace->wid.x = x + w - 16 - appearSpace->wid.w;
	appearSpace->wid.y = y + 4 + (CONTROL_ROW_HEIGHT - appearSpace->wid.h) / 2;
	y += CONTROL_ROW_HEIGHT + 8 + 10;
	ControlDrawText(canv, "Ctrl+3 also switches the 3D space.", x + 4, y + 12, CONTROL_FONT_SMALL,
					CONTROL_COLOR_TEXT_DIM);
	y += 24;

	const char* status = ControlSaveStatus();
	if (status[0]) {
		ControlDrawText(canv, status, x + 4, y + 14, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlAppearanceBuild -- create the page widgets
 */
static void ControlAppearanceBuild(ControlPage* page) {
	appearSpace = ControlCreateSwitch(0, 0, appearSpaceOn);
	appearSpace->wid.ChActionHandler = ControlAppearanceSpaceAction;
	ControlPageAdd(page, (ChWidget*)appearSpace);
}

/**
 * @brief ControlAppearanceEnter -- read the saved choices and list the
 * pictures when the page opens
 */
static void ControlAppearanceEnter(ControlPage* page) {
	(void)page;
	const char* chosen = ControlSettingsGet(CONTROL_KEY_WALLPAPER, NULL);
	snprintf(appearCurrent, sizeof(appearCurrent), "%s",
			 (chosen && chosen[0]) ? chosen : ControlAppearanceDefaultWallpaper());
	appearSpaceOn = ControlSettingsGetInt(CONTROL_KEY_SPACE3D, 1) != 0;
	ControlSwitchSet(appearSpace, appearSpaceOn);
	appearHover = -1;
	if (!appearScanned)
		ControlAppearanceScan();
	appearShownReady = ControlAppearanceReadyCount();
	ControlAppearanceQueueThumbs();
}

/**
 * @brief ControlAppearanceTick -- show thumbnails as the worker finishes them
 */
static void ControlAppearanceTick(ControlPage* page, uint64_t now) {
	(void)now;
	if (appearJobRunning && !ControlWorkerBusy())
		appearJobRunning = false;
	ControlAppearanceQueueThumbs();
	int ready = ControlAppearanceReadyCount();
	if (ready != appearShownReady) {
		appearShownReady = ready;
		ControlPageRefresh(page);
	}
}

/**
 * @brief ControlAppearanceClick -- a click on a thumbnail chooses it
 */
static bool ControlAppearanceClick(ControlPage* page, int px, int py) {
	(void)page;
	int i = ControlAppearanceTileAt(px, py);
	if (i < 0)
		return false;
	ControlAppearanceSelect(i);
	return true;
}

/**
 * @brief ControlAppearanceHover -- outline the thumbnail under the pointer
 */
static bool ControlAppearanceHover(ControlPage* page, int px, int py) {
	(void)page;
	int i = (px < 0) ? -1 : ControlAppearanceTileAt(px, py);
	if (i == appearHover)
		return false;
	appearHover = i;
	return true;
}

/**
 * @brief ControlAppearancePage -- the Appearance page
 */
ControlPage* ControlAppearancePage() {
	ControlPageInit(&appearPage);
	appearPage.title = "Appearance";
	appearPage.subtitle = "Wallpaper and the 3D desktop";
	appearPage.flags = CONTROL_PAGE_TICKS;
	appearPage.Build = ControlAppearanceBuild;
	appearPage.Paint = ControlAppearancePaint;
	appearPage.Enter = ControlAppearanceEnter;
	appearPage.Tick = ControlAppearanceTick;
	appearPage.Click = ControlAppearanceClick;
	appearPage.Hover = ControlAppearanceHover;
	return &appearPage;
}
