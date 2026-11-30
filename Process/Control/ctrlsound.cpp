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
 * ctrlsound.cpp -- Sound page: master volume, mute, list of output devices.
 * Volume and mute are kernel wide (/dev/sound SOUND_SET_VOLUME,
 * SOUND_MUTE_*), every application and every card follows them.
 */

#include "ctrl.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/_kefile.h>
#include <sys/iocodes.h>
#include <sys/ctrlsettings.h>

#define SOUND_MAX_CARDS	   8
#define SOUND_SAVE_DELAY   700

typedef struct _sound_card_entry_ {
	char name[32];
	int cardID;
	struct _sound_card_entry_* next;
} SoundCardEntry;

static ControlPage soundPage;
static int soundFd = -1;
static ChSlider* soundVolume;
static ChOnOffButton* soundMute;
static int soundLevel = 100;
static bool soundMuted;
static char soundCards[SOUND_MAX_CARDS][32];
static int soundCardCount;
static bool soundSavePending;
static uint64_t soundChangedAt;

/* layout, page coordinates, set by ControlSoundPaint */
static int soundVolumeRowY;
static int soundPercentX;

/**
 * @brief ControlSoundOpen -- open /dev/sound once
 */
static bool ControlSoundOpen() {
	if (soundFd < 0)
		soundFd = _KeOpenFile((char*)"/dev/sound", FILE_OPEN_READ_ONLY);
	return soundFd >= 0;
}

/**
 * @brief ControlSoundReadState -- volume, mute and the card list from the kernel
 */
static void ControlSoundReadState() {
	soundCardCount = 0;
	if (!ControlSoundOpen())
		return;
	XEFileIOControl ioctl;
	memset(&ioctl, 0, sizeof(ioctl));
	ioctl.syscall_magic = AURORA_SYSCALL_MAGIC;
	ioctl.uint_1 = 100;
	_KeFileIoControl(soundFd, SOUND_GET_VOLUME, &ioctl);
	soundLevel = ioctl.uint_1 > 100 ? 100 : (int)ioctl.uint_1;
	soundMuted = ioctl.uint_2 != 0;

	memset(&ioctl, 0, sizeof(ioctl));
	ioctl.syscall_magic = AURORA_SYSCALL_MAGIC;
	int total = _KeFileIoControl(soundFd, SOUND_GET_CARD_TOTALNUM, &ioctl);
	if (total <= 0)
		return;
	if (total > SOUND_MAX_CARDS)
		total = SOUND_MAX_CARDS;
	/* the kernel writes one extra link after the last entry */
	SoundCardEntry* list = (SoundCardEntry*)malloc(sizeof(SoundCardEntry) * (size_t)(total + 1));
	if (!list)
		return;
	memset(list, 0, sizeof(SoundCardEntry) * (size_t)(total + 1));
	ioctl.uint_1 = (uint32_t)total;
	ioctl.ulong_1 = (uint64_t)list;
	if (_KeFileIoControl(soundFd, SOUND_GET_CARD_LIST, &ioctl) == 0) {
		for (int i = 0; i < total; i++) {
			strncpy(soundCards[i], list[i].name, sizeof(soundCards[i]) - 1);
			soundCards[i][sizeof(soundCards[i]) - 1] = 0;
		}
		soundCardCount = total;
	}
	free(list);
}

/**
 * @brief ControlSoundApplyVolume -- send the level to the kernel
 */
static void ControlSoundApplyVolume(int level) {
	if (!ControlSoundOpen())
		return;
	XEFileIOControl ioctl;
	memset(&ioctl, 0, sizeof(ioctl));
	ioctl.syscall_magic = AURORA_SYSCALL_MAGIC;
	ioctl.uint_1 = (uint32_t)level;
	_KeFileIoControl(soundFd, SOUND_SET_VOLUME, &ioctl);
}

/**
 * @brief ControlSoundApplyMute -- send the mute switch to the kernel
 */
static void ControlSoundApplyMute(bool mute) {
	if (!ControlSoundOpen())
		return;
	XEFileIOControl ioctl;
	memset(&ioctl, 0, sizeof(ioctl));
	ioctl.syscall_magic = AURORA_SYSCALL_MAGIC;
	_KeFileIoControl(soundFd, mute ? SOUND_MUTE_ENABLE : SOUND_MUTE_DISABLE, &ioctl);
}

/**
 * @brief ControlSoundDrawPercent -- the number beside the slider, drawn
 * straight into the page canvas while the slider moves
 */
static void ControlSoundDrawPercent(ChCanvas* canv) {
	char text[8];
	snprintf(text, sizeof(text), "%d%%", soundLevel);
	int right = ControlCardX() + ControlCardW(&soundPage) - 16;
	ControlFillRect(canv, soundPercentX, soundVolumeRowY + 8, right - soundPercentX + 2, 30, CONTROL_COLOR_CARD);
	ControlDrawTextRight(canv, text, right, soundVolumeRowY + 29, CONTROL_FONT_BODY,
						 soundMuted ? CONTROL_COLOR_TEXT_DIM : CONTROL_COLOR_TEXT);
}

/**
 * @brief ControlSoundVolumeAction -- the slider moved
 */
static void ControlSoundVolumeAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	soundLevel = ControlSliderGet(soundVolume);
	ControlSoundApplyVolume(soundLevel);
	ControlSoundDrawPercent(win->canv);
	ControlSettingsSetInt(CONTROL_KEY_SOUND_VOLUME, soundLevel);
	soundSavePending = true;
	soundChangedAt = ControlNowMs();
}

/**
 * @brief ControlSoundMuteAction -- the mute switch flipped
 */
static void ControlSoundMuteAction(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	soundMuted = ChOnOffGetValue(soundMute) != 0;
	ControlSoundApplyMute(soundMuted);
	ControlSettingsSetInt(CONTROL_KEY_SOUND_MUTE, soundMuted ? 1 : 0);
	ControlSaveSettings();
	ControlPageRender(&soundPage);
}

/**
 * @brief ControlSoundPaint -- everything on the page except the widgets
 */
static int ControlSoundPaint(ControlPage* page, ChCanvas* canv) {
	int x = ControlCardX();
	int w = ControlCardW(page);
	int y = ControlDrawPageHeader(canv, page);

	y = ControlDrawSection(canv, "Output", y);
	ControlDrawCard(canv, x, y, w, CONTROL_ROW_HEIGHT * 2);
	soundVolumeRowY = y;
	ControlDrawRowLabel(canv, y, "Volume", NULL);
	int sliderX = x + 110;
	int sliderW = w - 110 - 76;
	if (sliderW < 80)
		sliderW = 80;
	soundVolume->base.x = sliderX;
	soundVolume->base.y = y + 19;
	soundVolume->base.w = sliderW;
	soundVolume->bound.x = sliderX;
	soundVolume->bound.y = y + 14;
	soundVolume->bound.w = sliderW;
	soundVolume->bound.h = 20;
	soundPercentX = sliderX + sliderW + 12;
	if (control.captured != (ChWidget*)soundVolume)
		ControlSliderSet(soundVolume, soundLevel);
	ControlSoundDrawPercent(canv);

	ControlDrawDivider(canv, y + CONTROL_ROW_HEIGHT);
	ControlDrawRowLabel(canv, y + CONTROL_ROW_HEIGHT, "Mute", soundMuted ? "All sound is off" : NULL);
	soundMute->wid.x = x + w - 16 - soundMute->wid.w;
	soundMute->wid.y = y + CONTROL_ROW_HEIGHT + (CONTROL_ROW_HEIGHT - soundMute->wid.h) / 2;
	y += CONTROL_ROW_HEIGHT * 2 + 20;

	y = ControlDrawSection(canv, "Output devices", y);
	int rows = soundCardCount ? soundCardCount : 1;
	ControlDrawCard(canv, x, y, w, rows * CONTROL_ROW_HEIGHT);
	if (!soundCardCount) {
		ControlDrawRowLabel(canv, y, "No sound card found", NULL);
	} else {
		for (int i = 0; i < soundCardCount; i++) {
			char detail[24];
			snprintf(detail, sizeof(detail), "Card %d", i);
			if (i)
				ControlDrawDivider(canv, y + i * CONTROL_ROW_HEIGHT);
			ControlDrawRowLabel(canv, y + i * CONTROL_ROW_HEIGHT, soundCards[i], detail);
		}
	}
	y += rows * CONTROL_ROW_HEIGHT + 16;

	const char* status = ControlSaveStatus();
	if (status[0]) {
		ControlDrawText(canv, status, x + 4, y + 14, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	return y + CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlSoundBuild -- create the page widgets
 */
static void ControlSoundBuild(ControlPage* page) {
	soundVolume = ControlCreateSlider(0, 0, 200);
	soundVolume->base.ChActionHandler = ControlSoundVolumeAction;
	ControlPageAdd(page, (ChWidget*)soundVolume);
	soundMute = ControlCreateSwitch(0, 0, false);
	soundMute->wid.ChActionHandler = ControlSoundMuteAction;
	ControlPageAdd(page, (ChWidget*)soundMute);
}

/**
 * @brief ControlSoundEnter -- read the current state when the page opens
 */
static void ControlSoundEnter(ControlPage* page) {
	(void)page;
	ControlSoundReadState();
	ControlSwitchSet(soundMute, soundMuted);
}

/**
 * @brief ControlSoundTick -- save the volume once the slider rests
 */
static void ControlSoundTick(ControlPage* page, uint64_t now) {
	if (soundSavePending && now - soundChangedAt >= SOUND_SAVE_DELAY && !control.captured) {
		soundSavePending = false;
		ControlSaveSettings();
		ControlPageRefresh(page);
	}
}

/**
 * @brief ControlSoundLeave -- flush a pending save when the page closes
 */
static void ControlSoundLeave(ControlPage* page) {
	(void)page;
	if (soundSavePending) {
		soundSavePending = false;
		ControlSaveSettings();
	}
}

/**
 * @brief ControlSoundPage -- the Sound page
 */
ControlPage* ControlSoundPage() {
	ControlPageInit(&soundPage);
	soundPage.title = "Sound";
	soundPage.subtitle = "Volume for every application and output device";
	soundPage.flags = CONTROL_PAGE_TICKS;
	soundPage.Build = ControlSoundBuild;
	soundPage.Paint = ControlSoundPaint;
	soundPage.Enter = ControlSoundEnter;
	soundPage.Leave = ControlSoundLeave;
	soundPage.Tick = ControlSoundTick;
	return &soundPage;
}
