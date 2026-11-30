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
 * ctrl.h -- Control, the XenevaOS settings application.
 *
 * The window is split in two: a Chitralekha sidebar on the left lists the
 * settings pages, the page view on the right shows the selected page.
 *
 * Every page draws into its own offscreen canvas, as tall as its content.
 * The page view copies the visible slice of that canvas into the window,
 * which gives scrolling and clipping for free, and blends two canvases while
 * the selection changes, which gives the slide animation.
 *
 * Widgets on a page (on/off buttons, sliders, buttons, text fields) are
 * ordinary Chitralekha widgets whose x/y are page coordinates. The page view
 * forwards mouse events to them with the coordinates translated and with the
 * window canvas switched to the page canvas, so their own painters work
 * unchanged.
 */

#ifndef __CONTROL_H__
#define __CONTROL_H__

#include <stdint.h>
#include <_xeneva.h>
#include <chitralekha.h>
#include <widgets/base.h>
#include <widgets/window.h>
#include <widgets/button.h>
#include <widgets/onoff.h>
#include <widgets/slider.h>
#include <widgets/sidebar.h>

/* window geometry */
#define CONTROL_WIN_WIDTH	   780
#define CONTROL_WIN_HEIGHT	   540
#define CONTROL_TITLEBAR	   26
#define CONTROL_SIDEBAR_WIDTH  190

/* page layout */
#define CONTROL_PAGE_MARGIN	   24
#define CONTROL_ROW_HEIGHT	   48
#define CONTROL_CARD_RADIUS	   8
#define CONTROL_SCROLL_STEP	   48
#define CONTROL_SCROLLBAR_W	   6
#define CONTROL_MAX_CHILDREN   96
#define CONTROL_PAGE_MAX_H	   4096

/* page change animation */
#define CONTROL_ANIM_MS		   220
#define CONTROL_ANIM_SHIFT	   56

/* colours */
#define CONTROL_COLOR_PAGE		   0xFFF4F5F7
#define CONTROL_COLOR_CARD		   0xFFFFFFFF
#define CONTROL_COLOR_CARD_BORDER  0xFFE2E5E9
#define CONTROL_COLOR_DIVIDER	   0xFFEDEFF2
#define CONTROL_COLOR_TEXT		   0xFF1F2328
#define CONTROL_COLOR_TEXT_DIM	   0xFF66707A
#define CONTROL_COLOR_ACCENT	   0xFF2F6FEB
#define CONTROL_COLOR_ACCENT_DARK  0xFF2459C4
#define CONTROL_COLOR_ACCENT_LIGHT 0xFFE7EFFD
#define CONTROL_COLOR_DANGER	   0xFFD1342F
#define CONTROL_COLOR_SUCCESS	   0xFF1F9D55
#define CONTROL_COLOR_HOVER		   0xFFF2F4F7
#define CONTROL_COLOR_SIDEBAR	   0xFFEBEDF0
#define CONTROL_COLOR_SIDEBAR_HOV  0xFFDDE1E6
#define CONTROL_COLOR_SCROLLBAR	   0xFFC4C9D0

/* text sizes */
#define CONTROL_FONT_TITLE	  22
#define CONTROL_FONT_SECTION  13
#define CONTROL_FONT_BODY	  14
#define CONTROL_FONT_SMALL	  12

/* ChButton.styleFlags bit read by the Control button painter */
#define CONTROL_BUTTON_PRIMARY (1 << 8)

/* ControlPage.flags */
#define CONTROL_PAGE_BUILT	(1 << 0)
#define CONTROL_PAGE_TICKS	(1 << 1) /* wants ControlPageTick while visible */

struct _control_page_;

/* a widget placed on a page */
typedef struct _control_child_ {
	ChWidget* widget;
	bool hidden;
} ControlChild;

typedef struct _control_page_ {
	const char* title;
	const char* subtitle;
	uint32_t flags;

	/* page canvas, page coordinates */
	ChCanvas* canvas;
	int width;
	int contentHeight;
	int scrollY;

	ControlChild children[CONTROL_MAX_CHILDREN];
	int childCount;

	/* create widgets, once */
	void (*Build)(struct _control_page_* page);
	/* draw everything that is not a widget, returns the content height */
	int (*Paint)(struct _control_page_* page, ChCanvas* canv);
	/* the page became visible / stopped being visible */
	void (*Enter)(struct _control_page_* page);
	void (*Leave)(struct _control_page_* page);
	/* periodic refresh while visible, every ~100 ms */
	void (*Tick)(struct _control_page_* page, uint64_t nowMs);
	/* a click (button 1 press) on page content that is not a widget,
	 * page coordinates, returns true when the page changed */
	bool (*Click)(struct _control_page_* page, int x, int y);
	/* pointer movement over page content, for hover effects */
	bool (*Hover)(struct _control_page_* page, int x, int y);
	/* a key not consumed by a text field */
	void (*Key)(struct _control_page_* page, int c);
} ControlPage;

/* global application state */
typedef struct _control_app_ {
	ChitralekhaApp* app;
	ChWindow* win;
	ChSidebar* sidebar;
	ChWidget* view;

	int viewX, viewY, viewW, viewH;

	ControlPage* pages[16];
	int pageCount;
	ControlPage* current;

	/* animation */
	ControlPage* previous;
	uint32_t* previousPixels; /* snapshot of the old page's visible slice */
	uint64_t animStart;
	bool animating;

	/* the child that holds the pointer (slider drag, button press) */
	ChWidget* captured;
	ChWidget* hovered;
	/* the text field that receives keys */
	ChWidget* focusedField;
	bool scrollDrag;
	int scrollDragY;
	int scrollDragStart;
} ControlApp;

extern ControlApp control;

/* ctrl.cpp */
uint64_t ControlNowMs();
void ControlSelectPage(ControlPage* page);

/* ctrlpage.cpp */
ChWidget* ControlCreateView(int x, int y, int w, int h);
void ControlPageInit(ControlPage* page);
void ControlPageAdd(ControlPage* page, ChWidget* widget);
void ControlPageShowChild(ControlPage* page, ChWidget* widget, bool show);
void ControlPageRender(ControlPage* page);
void ControlPageRefresh(ControlPage* page);
void ControlViewPresent();
void ControlViewStep(uint64_t nowMs);
void ControlViewScrollTo(int y);
void ControlViewKey(int c);
void ControlViewFocusField(ChWidget* field);

/* drawing helpers, all clipped to the canvas */
void ControlFillRect(ChCanvas* canv, int x, int y, int w, int h, uint32_t color);
void ControlDrawImage(ChCanvas* canv, int x, int y, int w, int h, const uint32_t* pixels, bool blend);
void ControlFillRounded(ChCanvas* canv, int x, int y, int w, int h, int r, uint32_t color);
void ControlDrawCard(ChCanvas* canv, int x, int y, int w, int h);
int ControlDrawText(ChCanvas* canv, const char* text, int x, int baseline, int size, uint32_t color);
int ControlTextWidth(const char* text, int size);
void ControlDrawTextRight(ChCanvas* canv, const char* text, int right, int baseline, int size, uint32_t color);
int ControlDrawPageHeader(ChCanvas* canv, ControlPage* page);
int ControlDrawSection(ChCanvas* canv, const char* title, int y);
void ControlDrawRowLabel(ChCanvas* canv, int y, const char* label, const char* detail);
void ControlDrawDivider(ChCanvas* canv, int y);
void ControlDrawSignal(ChCanvas* canv, int x, int baseline, int level, uint32_t color);
int ControlCardX();
int ControlCardW(ControlPage* page);

/* widget helpers */
ChButton* ControlCreateButton(const char* text, int x, int y, int w, int h, bool primary);
void ControlButtonSetText(ChButton* button, const char* text);
ChOnOffButton* ControlCreateSwitch(int x, int y, bool on);
void ControlSwitchSet(ChOnOffButton* sw, bool on);
ChSlider* ControlCreateSlider(int x, int y, int length);
void ControlSliderSet(ChSlider* slider, int percent);
int ControlSliderGet(ChSlider* slider);

/* ctrlfield.cpp */
#define CONTROL_FIELD_MAX 64
typedef struct _control_field_ {
	ChWidget base;
	char text[CONTROL_FIELD_MAX];
	char placeholder[40];
	bool secret;
	bool focused;
	bool numericDots; /* only digits and dots, for addresses */
	void (*OnEnter)(struct _control_field_* field);
} ControlField;

ControlField* ControlCreateField(int x, int y, int w, const char* placeholder, bool secret);
void ControlFieldSetText(ControlField* field, const char* text);
bool ControlFieldKey(ControlField* field, int c);
void ControlFieldFocus(ControlField* field);

/* ctrlworker.cpp, runs blocking jobs off the window thread */
typedef void (*ControlJobFn)(void* arg);
bool ControlWorkerStart();
bool ControlWorkerSubmit(ControlJobFn fn, void* arg);
bool ControlWorkerBusy();

/* pages */
ControlPage* ControlSoundPage();
ControlPage* ControlNetworkPage();
ControlPage* ControlWifiPage();
ControlPage* ControlBluetoothPage();
ControlPage* ControlTimePage();
ControlPage* ControlAboutPage();
ControlPage* ControlPowerPage();
ControlPage* ControlAppearancePage();

/* ctrltime.cpp, used by other pages for timestamps */
void ControlFormatClock(char* out, int cap, bool withSeconds);

/* requests to Init over /pipe/init (power, netmngr with the network group) */
bool ControlInitRequest(const char* message);
bool ControlStartNetManager(const char* ifname);

/* settings save with a status line on the page */
void ControlSaveSettings();
const char* ControlSaveStatus();

#endif
