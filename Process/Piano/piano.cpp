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
#include <sys/_ketime.h>
#include <sys/iocodes.h>
#include <sys/mman.h>
#include <chitralekha.h>
#include <widgets/base.h>
#include <widgets/window.h>
#include <color.h>
#include <draw.h>
#include <Drivers/midi.h>
#include "synth.h"

/*
 * Piano -- plays MIDI input from /dev/midi (and the mouse or the computer
 * keyboard) through the engine in synth.cpp, which streams to /dev/sound.
 */

#define PN_WIN_W	   760
#define PN_WIN_H	   378
#define PN_HEADER_H	   120
#define PN_FIRST_NOTE  36 /* C2 */
#define PN_LAST_NOTE   96 /* C7: 61 keys */
#define PN_WHITE_KEYS  36
#define PN_WHITE_W	   20
#define PN_BLACK_W	   12
#define PN_KB_H		   206
#define PN_BLACK_H	   124
#define PN_FELT_H	   4
#define PN_FRAME_MS	   20 //16
#define PN_PC_VELOCITY 100

#define PN_BG		   0xFF1C1D22
#define PN_PANEL_TOP   0xFF2C2F38
#define PN_PANEL_BOT   0xFF1F2128
#define PN_TEXT		   0xFFE8E8EC
#define PN_TEXT_DIM	   0xFF9A9CA6
#define PN_ACCENT	   0xFF4FA3E0
#define PN_ACCENT_DARK 0xFF2A6FA8
#define PN_FELT		   0xFF8E1F2B
#define PN_WHITE_TOP   0xFFFFFFFF
#define PN_WHITE_BOT   0xFFE2E2E6
#define PN_BLACK_TOP   0xFF3A3A40
#define PN_BLACK_BOT   0xFF0C0C0E
#define PN_KEY_EDGE	   0xFF8C8C94

typedef struct {
	ChWidget base;
	int mouseNote;
	uint8_t shown[PN_KEYS];
} PnKeyboard;

typedef struct {
	ChWidget base;
	int32_t midiDevices;
	uint32_t voices, sustain, lastNote, lastVel, volume, soundOk, pad;
	uint32_t cardValid, cardLateUsb, cardLatePlayer, cardMaxGapMs, cardQueuedMs;
	int octave;
} PnHeader;

static ChitralekhaApp* app;
static ChWindow* mainWin;
static PnKeyboard* keyboard;
static PnHeader* header;

/* layout tables, filled once: O(1) hit tests and painting per key */
static int pn_key_x[PN_KEYS];
static uint8_t pn_is_black[PN_KEYS];
static uint8_t pn_white_note[PN_WHITE_KEYS];

/* computer keyboard: set 1 scancode -> semitone above the octave base + 1 */
static uint8_t pn_pc_map[128];
static int pn_pc_note[128];
static int pn_pc_base = 60;

static const char* pn_names[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};

static void PnNoteName(int note, char* out) {
	const char* n = pn_names[note % 12];
	int o = note / 12 - 1;
	int i = 0;
	while (*n)
		out[i++] = *n++;
	if (o < 0) {
		out[i++] = '-';
		o = -o;
	}
	out[i++] = (char)('0' + o);
	out[i] = 0;
}

static void PnLayoutInit() {
	static const uint8_t black[12] = {0, 1, 0, 1, 0, 0, 1, 0, 1, 0, 1, 0};
	int white = 0;
	for (int n = PN_FIRST_NOTE; n <= PN_LAST_NOTE; n++) {
		pn_is_black[n] = black[n % 12];
		if (pn_is_black[n]) {
			pn_key_x[n] = white * PN_WHITE_W - PN_BLACK_W / 2;
		} else {
			pn_key_x[n] = white * PN_WHITE_W;
			pn_white_note[white++] = (uint8_t)n;
		}
	}
	/* A W S E D F T G Y H U J K O L P ; -- the usual two-row layout */
	static const uint8_t sc[] = {0x1e,
								 0x11,
								 0x1f,
								 0x12,
								 0x20,
								 0x21,
								 0x14,
								 0x22,
								 0x15,
								 0x23,
								 0x16,
								 0x24,
								 0x25,
								 0x18,
								 0x26,
								 0x19,
								 0x27};
	for (unsigned i = 0; i < sizeof(sc); i++)
		pn_pc_map[sc[i]] = (uint8_t)(i + 1);
	for (int i = 0; i < 128; i++)
		pn_pc_note[i] = -1;
}

/* key under a point of the keyboard widget, -1 for none */
static int PnHitNote(int rx, int ry) {
	ry -= PN_FELT_H;
	if (rx < 0 || ry < 0 || rx >= PN_WHITE_KEYS * PN_WHITE_W || ry >= PN_KB_H - PN_FELT_H)
		return -1;
	int note = pn_white_note[rx / PN_WHITE_W];
	if (ry < PN_BLACK_H) {
		for (int n = note - 1; n <= note + 1; n += 2) {
			if (n >= PN_FIRST_NOTE && n <= PN_LAST_NOTE && pn_is_black[n] && rx >= pn_key_x[n] &&
				rx < pn_key_x[n] + PN_BLACK_W)
				return n;
		}
	}
	return note;
}

/* ------------------------------------------------------------------ */

static void PnKeyboardPaint(ChWidget* wid, ChWindow* win) {
	PnKeyboard* kb = (PnKeyboard*)wid;
	ChCanvas* c = win->canv;
	int x0 = wid->x, y0 = wid->y;
	int top = y0 + PN_FELT_H;
	int h = PN_KB_H - PN_FELT_H;
	for (int n = 0; n < PN_KEYS; n++)
		kb->shown[n] = g_pn.key[n];

	ChDrawRect(c, x0 - 4, y0 - 4, PN_WHITE_KEYS * PN_WHITE_W + 8, PN_KB_H + 8, 0xFF101114);
	ChDrawRect(c, x0, y0, PN_WHITE_KEYS * PN_WHITE_W, PN_FELT_H, PN_FELT);

	ChFontSetSize(app->baseFont, 10);
	for (int w = 0; w < PN_WHITE_KEYS; w++) {
		int n = pn_white_note[w];
		int x = x0 + pn_key_x[n];
		if (kb->shown[n])
			ChColorDrawVerticalGradient(c, x, top, PN_WHITE_W - 1, h, 0xFFCFE6F8, PN_ACCENT);
		else
			ChColorDrawVerticalGradient(c, x, top, PN_WHITE_W - 1, h, PN_WHITE_TOP, PN_WHITE_BOT);
		ChDrawRect(c, x + PN_WHITE_W - 1, top, 1, h, PN_KEY_EDGE);
		ChDrawRect(
			c, x, top + h - 3, PN_WHITE_W - 1, 3, kb->shown[n] ? PN_ACCENT_DARK : 0xFFC4C4CA);
		if (n % 12 == 0) {
			char name[6];
			PnNoteName(n, name);
			int tw = (int)ChFontGetWidth(app->baseFont, name);
			ChFontDrawText(c,
						   app->baseFont,
						   name,
						   x + (PN_WHITE_W - 1 - tw) / 2,
						   top + h - 10,
						   10,
						   kb->shown[n] ? WHITE : PN_TEXT_DIM);
		}
	}
	for (int n = PN_FIRST_NOTE; n <= PN_LAST_NOTE; n++) {
		if (!pn_is_black[n])
			continue;
		int x = x0 + pn_key_x[n];
		ChDrawRect(c, x - 1, top, PN_BLACK_W + 2, PN_BLACK_H + 1, 0xFF050506);
		if (kb->shown[n])
			ChColorDrawVerticalGradient(
				c, x, top, PN_BLACK_W, PN_BLACK_H, PN_ACCENT, PN_ACCENT_DARK);
		else
			ChColorDrawVerticalGradient(
				c, x, top, PN_BLACK_W, PN_BLACK_H, PN_BLACK_TOP, PN_BLACK_BOT);
		ChDrawRect(c,
				   x + 2,
				   top + PN_BLACK_H - 8,
				   PN_BLACK_W - 4,
				   2,
				   kb->shown[n] ? 0xFF9CCBF0 : 0xFF4A4A52);
	}
}

static void PnKeyboardMouse(ChWidget* wid, ChWindow* win, int x, int y, int button) {
	PnKeyboard* kb = (PnKeyboard*)wid;
	if (button == DEODHAI_MOUSE_MSG_SCROLL_UP || button == DEODHAI_MOUSE_MSG_SCROLL_DOWN)
		return;
	int rx = x - win->info->x - wid->x;
	int ry = y - win->info->y - wid->y;
	int want = (button && !wid->KillFocus) ? PnHitNote(rx, ry) : -1;
	if (want == kb->mouseNote)
		return;
	if (kb->mouseNote >= 0)
		PianoSend(AU_MIDI_NOTE_OFF, (uint8_t)kb->mouseNote, 0);
	if (want >= 0) {
		/* nearer the front edge plays louder, as on a real key */
		int vel = 50 + (ry * 77) / PN_KB_H;
		PianoSend(AU_MIDI_NOTE_ON, (uint8_t)want, (uint8_t)(vel > 127 ? 127 : vel));
	}
	kb->mouseNote = want;
}

static void PnMouseRelease() {
	if (keyboard && keyboard->mouseNote >= 0) {
		PianoSend(AU_MIDI_NOTE_OFF, (uint8_t)keyboard->mouseNote, 0);
		keyboard->mouseNote = -1;
	}
}

/* ------------------------------------------------------------------ */

static void PnText(ChWindow* win, const char* s, int x, int y, int size, uint32_t col) {
	ChFontSetSize(app->baseFont, size);
	ChFontDrawText(win->canv, app->baseFont, (char*)s, x, y, size, col);
}

static void PnHeaderPaint(ChWidget* wid, ChWindow* win) {
	PnHeader* hd = (PnHeader*)wid;
	ChCanvas* c = win->canv;
	char line[160];
	char name[8];
	hd->midiDevices = __atomic_load_n(&g_pn.midiDevices, __ATOMIC_ACQUIRE);
	hd->voices = PnLoad(&g_pn.voices);
	hd->sustain = PnLoad(&g_pn.sustain);
	hd->lastNote = PnLoad(&g_pn.lastNote);
	hd->lastVel = PnLoad(&g_pn.lastVel);
	hd->volume = PnLoad(&g_pn.volume);
	hd->soundOk = PnLoad(&g_pn.soundOk);
	hd->pad = PnLoad(&g_pn.pad);
	hd->cardValid = PnLoad(&g_pn.cardValid);
	hd->cardLateUsb = PnLoad(&g_pn.cardLateUsb);
	hd->cardLatePlayer = PnLoad(&g_pn.cardLatePlayer);
	hd->cardMaxGapMs = PnLoad(&g_pn.cardMaxGapMs);
	hd->cardQueuedMs = PnLoad(&g_pn.cardQueuedMs);
	hd->octave = pn_pc_base;

	ChColorDrawVerticalGradient(c, wid->x, wid->y, wid->w, wid->h, PN_PANEL_TOP, PN_PANEL_BOT);
	ChDrawRect(c, wid->x, wid->y + wid->h - 1, wid->w, 1, 0xFF3A3D48);
	PnText(win, "Piano", wid->x + 18, wid->y + 32, 24, PN_TEXT);

	if (hd->midiDevices > 0)
		snprintf(line,
				 sizeof(line),
				 "MIDI  %d device%s connected",
				 hd->midiDevices,
				 hd->midiDevices == 1 ? "" : "s");
	else if (hd->midiDevices == 0)
		snprintf(line, sizeof(line), "MIDI  no device, play with the mouse or keys A-K");
	else
		snprintf(line, sizeof(line), "MIDI  unavailable (no /dev/midi)");
	PnText(win, line, wid->x + 20, wid->y + 56, 12, hd->midiDevices > 0 ? PN_ACCENT : PN_TEXT_DIM);

	/* the sound card: late USB = the device was refilled too late, late
	 * player = this app rendered too late, gap = longest wait between refills */
	if (hd->cardValid == 2)
		snprintf(line,
				 sizeof(line),
				 "Sound  %s %d Hz   late USB %d   late player %d   gap %d ms   %d ms queued",
				 g_pn.cardName,
				 (int)PnLoad(&g_pn.cardRate),
				 (int)hd->cardLateUsb,
				 (int)hd->cardLatePlayer,
				 (int)hd->cardMaxGapMs,
				 (int)hd->cardQueuedMs);
	else if (hd->cardValid == 1)
		snprintf(line, sizeof(line), "Sound  %s", g_pn.cardName);
	else
		snprintf(line, sizeof(line), "Sound  no card");
	PnText(win,
		   line,
		   wid->x + 20,
		   wid->y + 76,
		   12,
		   (hd->cardValid == 2 && (hd->cardLateUsb || hd->cardLatePlayer)) ? 0xFFE0A050
																		   : PN_TEXT_DIM);
	/* USB detail: where "late USB" comes from */
	if (hd->cardValid == 2 && PnLoad(&g_pn.usbTds)) {
		snprintf(line,
				 sizeof(line),
				 "USB  %d TDs   missed %d   skipped %d   orphan %d (cc %d)   errors %d (cc %d)   "
				 "restarts %d",
				 (int)PnLoad(&g_pn.usbTds),
				 (int)PnLoad(&g_pn.usbMissed),
				 (int)PnLoad(&g_pn.usbSkipped),
				 (int)PnLoad(&g_pn.usbOrphan),
				 (int)PnLoad(&g_pn.usbOrphanCc),
				 (int)PnLoad(&g_pn.usbErrors),
				 (int)PnLoad(&g_pn.usbErrorCc),
				 (int)PnLoad(&g_pn.usbRestarts));
		PnText(win, line, wid->x + 20, wid->y + 94, 12, PN_TEXT_DIM);
	}
	/* the device as it is driven: compare adapters with this */
	if (hd->cardValid == 2 && PnLoad(&g_pn.devUac)) {
		static const char* syncName[4] = {"no sync", "async", "adaptive", "sync"};
		snprintf(line,
				 sizeof(line),
				 "Device  UAC%d  %s speed  %d us interval  %s  %d ch  %d bit  %d byte packets  "
				 "ring %d ms",
				 (int)PnLoad(&g_pn.devUac),
				 PnLoad(&g_pn.devHighSpeed) ? "high" : "full",
				 (int)PnLoad(&g_pn.devIntervalUs),
				 syncName[PnLoad(&g_pn.devSync) & 3],
				 (int)PnLoad(&g_pn.devChannels),
				 (int)PnLoad(&g_pn.devBits),
				 (int)PnLoad(&g_pn.devMaxPacket),
				 (int)PnLoad(&g_pn.devRingMs));
		PnText(win, line, wid->x + 20, wid->y + 112, 12, PN_TEXT_DIM);
	}

	int rx = wid->x + wid->w - 250;
	if (hd->lastVel) {
		PnNoteName((int)hd->lastNote, name);
		snprintf(line, sizeof(line), "Note  %s   velocity %d", name, (int)hd->lastVel);
		PnText(win, line, rx, wid->y + 26, 12, PN_TEXT);
	}
	if (hd->pad)
		snprintf(line,
				 sizeof(line),
				 "Voices  %d   Volume  %d%%   Pad  %d%%",
				 (int)hd->voices,
				 (int)((hd->volume * 100) / 127),
				 (int)((hd->pad * 100) / 127));
	else
		snprintf(line,
				 sizeof(line),
				 "Voices  %d   Volume  %d%%   Pad  off",
				 (int)hd->voices,
				 (int)((hd->volume * 100) / 127));
	PnText(win, line, rx, wid->y + 44, 12, PN_TEXT_DIM);
	PnNoteName(pn_pc_base, name);
	snprintf(line, sizeof(line), "Keys from %s   Z/X octave   M pad", name);
	PnText(win, line, rx, wid->y + 62, 12, PN_TEXT_DIM);

	/* sustain pedal lamp */
	int lx = wid->x + 150, ly = wid->y + 24;
	ChDrawFilledCircle(c, lx, ly, 5, hd->sustain ? 0xFF6BD36B : 0xFF3E414C);
	PnText(win,
		   hd->soundOk ? "Sustain" : "Sustain   (no sound device)",
		   lx + 12,
		   ly + 5,
		   12,
		   hd->sustain ? PN_TEXT : PN_TEXT_DIM);
}

static bool PnHeaderChanged() {
	return header->midiDevices != __atomic_load_n(&g_pn.midiDevices, __ATOMIC_ACQUIRE) ||
		   header->voices != PnLoad(&g_pn.voices) || header->sustain != PnLoad(&g_pn.sustain) ||
		   header->lastNote != PnLoad(&g_pn.lastNote) || header->lastVel != PnLoad(&g_pn.lastVel) ||
		   header->volume != PnLoad(&g_pn.volume) || header->soundOk != PnLoad(&g_pn.soundOk) ||
		   header->pad != PnLoad(&g_pn.pad) || header->cardValid != PnLoad(&g_pn.cardValid) ||
		   header->cardLateUsb != PnLoad(&g_pn.cardLateUsb) ||
		   header->cardLatePlayer != PnLoad(&g_pn.cardLatePlayer) ||
		   header->cardMaxGapMs != PnLoad(&g_pn.cardMaxGapMs) ||
		   header->cardQueuedMs != PnLoad(&g_pn.cardQueuedMs) || header->octave != pn_pc_base;
}

static void PnRepaint(ChWidget* wid, void (*paint)(ChWidget*, ChWindow*), int pad) {
	paint(wid, mainWin);
	ChWindowUpdate(mainWin, wid->x - pad, wid->y - pad, wid->w + 2 * pad, wid->h + 2 * pad, 0, 1);
}

/* the engine's key state moved: repaint what changed, at most once a frame */
static void PnRefresh() {
	bool keys = false;
	for (int n = PN_FIRST_NOTE; n <= PN_LAST_NOTE && !keys; n++)
		keys = keyboard->shown[n] != g_pn.key[n];
	if (keys)
		PnRepaint((ChWidget*)keyboard, PnKeyboardPaint, 4);
	if (PnHeaderChanged())
		PnRepaint((ChWidget*)header, PnHeaderPaint, 0);
}

/* ------------------------------------------------------------------ */

static void PnPcAllOff() {
	for (int i = 0; i < 128; i++) {
		if (pn_pc_note[i] >= 0)
			PianoSend(AU_MIDI_NOTE_OFF, (uint8_t)pn_pc_note[i], 0);
		pn_pc_note[i] = -1;
	}
	PianoSend(AU_MIDI_CONTROL_CHANGE, 64, 0);
}

static void PnHandleKey(int code) {
	if (code & ~0xFF)
		return; /* extended keys */
	int sc = code & 0x7F;
	bool released = (code & 0x80) != 0;
	if (sc == 0x39) { /* space: sustain pedal */
		PianoSend(AU_MIDI_CONTROL_CHANGE, 64, released ? 0 : 127);
		return;
	}
	if (!released && sc == 0x32) { /* M: the warm pad on / off (P plays a note) */
		static uint8_t padLevel = PN_PAD_DEFAULT_LEVEL;
		uint32_t cur = PnLoad(&g_pn.pad);
		if (cur)
			padLevel = (uint8_t)cur;
		PianoSend(AU_MIDI_CONTROL_CHANGE, 1, cur ? 0 : padLevel);
		return;
	}
	if (!released && (sc == 0x2c || sc == 0x2d)) { /* Z / X: octave */
		int base = pn_pc_base + (sc == 0x2c ? -12 : 12);
		if (base >= 24 && base <= 96) {
			PnPcAllOff();
			pn_pc_base = base;
		}
		return;
	}
	if (!pn_pc_map[sc])
		return;
	if (released) {
		if (pn_pc_note[sc] >= 0)
			PianoSend(AU_MIDI_NOTE_OFF, (uint8_t)pn_pc_note[sc], 0);
		pn_pc_note[sc] = -1;
		return;
	}
	if (pn_pc_note[sc] >= 0)
		return; /* typematic repeat */
	int note = pn_pc_base + pn_pc_map[sc] - 1;
	if (note > 127)
		return;
	pn_pc_note[sc] = note;
	PianoSend(AU_MIDI_NOTE_ON, (uint8_t)note, PN_PC_VELOCITY);
}

static void PnHandleMessage(PostEvent* e) {
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		int handle = e->dword4;
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* w = ChGetWindowByHandle(mainWin, handle);
			ChWindowHandleMouse(w, e->dword, e->dword2, e->dword3);
		} else if (e->dword5 == WINDOW_HANDLE_TYPE_POPUP) {
			ChWindow* pw = ChGetPopupWindowByHandle(mainWin, handle);
			ChPopupWindowHandleMouse(pw, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT:
		PnHandleKey((int)e->dword);
		break;
	case DEODHAI_REPLY_TOUCH_EVENT: {
		ChWindow* w = ChGetWindowByHandle(mainWin, e->dword4);
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL)
			ChWindowHandleTouch(w, e->dword, e->dword2, e->dword3);
		break;
	}
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* w = ChGetWindowByHandle(mainWin, e->dword2);
		ChWindowHandleFocus(w, e->dword, e->dword2);
		if (!e->dword) {
			PnPcAllOff();
			PnMouseRelease();
		}
		break;
	}
	case DEODHAI_REPLY_MOUSE_LEAVE:
		PnMouseRelease();
		break;
	case DEODHAI_REPLY_DESTROY_BUFFER:
		ChWindowHandleDestroyBuffer(mainWin);
		break;
	case DEODHAI_REPLY_REINIT_BUFFER:
		ChWindowHandleReinitBuffer(mainWin, e->dword);
		break;
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

static void PnClose(ChWindow* win, ChWinGlobalControl* ctl) {
	(void)ctl;
	PianoSynthStop();
	ChWindowCloseWindow(win);
}

/*
 * main -- piano entry
 */
int main(int argc, char* argv[]) {
	app = ChitralekhaStartApp(argc, argv);
	mainWin = ChCreateWindow(app,
							 WINDOW_FLAG_MOVABLE | WINDOW_FLAG_STYLE_KNOT,
							 (char*)"Piano",
							 100,
							 80,
							 PN_WIN_W,
							 PN_WIN_H);
	mainWin->color = PN_BG;
	for (int i = 0; i < (int)mainWin->GlobalControls->pointer; i++) {
		ChWinGlobalControl* ctl = (ChWinGlobalControl*)list_get_at(mainWin->GlobalControls, i);
		if (ctl->type == WINDOW_GLOBAL_CONTROL_CLOSE) {
			ctl->ChGlobalActionEvent = PnClose;
			break;
		}
	}
	ChWindowBroadcastIcon(app, (char*)"/icons/piano.bmp");

	PnLayoutInit();

	header = (PnHeader*)malloc(sizeof(PnHeader));
	memset(header, 0, sizeof(PnHeader));
	header->base.x = CHITRALEKHA_WINDOW_DEFAULT_PAD_X;
	header->base.y = CHITRALEKHA_WINDOW_DEFAULT_PAD_Y;
	header->base.w = PN_WIN_W - 2 * CHITRALEKHA_WINDOW_DEFAULT_PAD_X;
	header->base.h = PN_HEADER_H;
	header->base.visible = true;
	header->base.ChPaintHandler = PnHeaderPaint;
	ChWindowAddWidget(mainWin, (ChWidget*)header);

	keyboard = (PnKeyboard*)malloc(sizeof(PnKeyboard));
	memset(keyboard, 0, sizeof(PnKeyboard));
	keyboard->base.x = (PN_WIN_W - PN_WHITE_KEYS * PN_WHITE_W) / 2;
	keyboard->base.y = CHITRALEKHA_WINDOW_DEFAULT_PAD_Y + PN_HEADER_H + 14;
	keyboard->base.w = PN_WHITE_KEYS * PN_WHITE_W;
	keyboard->base.h = PN_KB_H;
	keyboard->base.visible = true;
	keyboard->base.ChPaintHandler = PnKeyboardPaint;
	keyboard->base.ChMouseEvent = PnKeyboardMouse;
	keyboard->mouseNote = -1;
	ChWindowAddWidget(mainWin, (ChWidget*)keyboard);

	PianoSynthStart();
	ChWindowPaint(mainWin);

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	setjmp(mainWin->jump);
	uint64_t nextFrame = 0;
	for (;;) {
		int err = _KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e);
		if (err != POSTBOX_NO_EVENT)
			PnHandleMessage(&e);
		/* a stream of mouse moves must not hold the key display back */
		uint64_t now = _KeGetCurrentMS();
		if (now >= nextFrame) {
			PnRefresh();
			nextFrame = now + PN_FRAME_MS;
		}
		if (err == POSTBOX_NO_EVENT)
			_KeProcessSleep(nextFrame > now ? nextFrame - now : 1);
	}
}
