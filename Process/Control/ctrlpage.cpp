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

#include "ctrl.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <font.h>
#include <draw.h>

/* Chitralekha's window corner mask, defaultwindow.cpp */
extern void _apply_rounded_corner(uint32_t* backbuff, int radius, int winw, int winh);

/* extra vertical reach for hit testing thin widgets such as sliders */
#define CONTROL_HIT_SLOP 6

/* ------------------------------------------------------------------ */
/*  drawing helpers                                                    */
/* ------------------------------------------------------------------ */

/**
 * @brief ControlDrawImage -- copy ARGB pixels (top row first) into the
 * canvas, clipped
 * @param blend -- true to mix by the alpha of each pixel, false to copy
 */
void ControlDrawImage(ChCanvas* canv, int x, int y, int w, int h, const uint32_t* pixels, bool blend) {
	if (!canv || !canv->buffer || !pixels || w <= 0 || h <= 0)
		return;
	int cw = (int)canv->canvasWidth;
	int ch = (int)canv->canvasHeight;
	int x0 = x < 0 ? -x : 0, y0 = y < 0 ? -y : 0;
	int x1 = x + w > cw ? cw - x : w;
	int y1 = y + h > ch ? ch - y : h;
	for (int row = y0; row < y1; row++) {
		uint32_t* dst = canv->buffer + (uint64_t)(y + row) * cw + x;
		const uint32_t* src = pixels + (uint64_t)row * w;
		for (int col = x0; col < x1; col++) {
			uint32_t p = src[col];
			uint32_t a = p >> 24;
			if (!blend || a == 255) {
				dst[col] = p | 0xFF000000u;
				continue;
			}
			if (a == 0)
				continue;
			uint32_t d = dst[col];
			uint32_t ia = 255 - a;
			uint32_t rb = (((p & 0x00FF00FFu) * a + (d & 0x00FF00FFu) * ia) >> 8) & 0x00FF00FFu;
			uint32_t g = (((p & 0x0000FF00u) * a + (d & 0x0000FF00u) * ia) >> 8) & 0x0000FF00u;
			dst[col] = 0xFF000000u | rb | g;
		}
	}
}

/**
 * @brief ControlFillRect -- fill a rectangle, clipped to the canvas
 */
void ControlFillRect(ChCanvas* canv, int x, int y, int w, int h, uint32_t color) {
	if (!canv || !canv->buffer)
		return;
	int cw = (int)canv->canvasWidth;
	int ch = (int)canv->canvasHeight;
	if (x < 0) {
		w += x;
		x = 0;
	}
	if (y < 0) {
		h += y;
		y = 0;
	}
	if (x + w > cw)
		w = cw - x;
	if (y + h > ch)
		h = ch - y;
	if (w <= 0 || h <= 0)
		return;
	for (int row = 0; row < h; row++) {
		uint32_t* dst = canv->buffer + (uint64_t)(y + row) * cw + x;
		for (int col = 0; col < w; col++)
			dst[col] = color;
	}
}

/**
 * @brief ControlCornerInset -- how far a rounded corner cuts into one row
 * @param r -- corner radius
 * @param dy -- row distance from the top (or bottom) edge
 */
static int ControlCornerInset(int r, int dy) {
	if (dy >= r)
		return 0;
	float d = (float)(r - dy) - 0.5f;
	float s = (float)(r * r) - d * d;
	if (s < 0)
		s = 0;
	int inset = r - (int)(sqrtf(s) + 0.5f);
	return inset < 0 ? 0 : inset;
}

/**
 * @brief ControlFillRounded -- fill a rectangle with rounded corners
 */
void ControlFillRounded(ChCanvas* canv, int x, int y, int w, int h, int r, uint32_t color) {
	if (r * 2 > h)
		r = h / 2;
	if (r * 2 > w)
		r = w / 2;
	for (int row = 0; row < h; row++) {
		int dy = row < r ? row : (h - 1 - row);
		int inset = ControlCornerInset(r, dy);
		ControlFillRect(canv, x + inset, y + row, w - inset * 2, 1, color);
	}
}

/**
 * @brief ControlDrawCard -- white rounded panel with a thin border
 */
void ControlDrawCard(ChCanvas* canv, int x, int y, int w, int h) {
	ControlFillRounded(canv, x, y, w, h, CONTROL_CARD_RADIUS, CONTROL_COLOR_CARD_BORDER);
	ControlFillRounded(canv, x + 1, y + 1, w - 2, h - 2, CONTROL_CARD_RADIUS - 1, CONTROL_COLOR_CARD);
}

/**
 * @brief ControlDrawText -- draw text with its baseline at the given y
 * @return width of the text in pixels
 */
int ControlDrawText(ChCanvas* canv, const char* text, int x, int baseline, int size, uint32_t color) {
	ChFont* font = control.app->baseFont;
	if (!font || !text || !text[0])
		return 0;
	ChFontSetSize(font, size);
	ChRect clip;
	clip.x = 0;
	clip.y = 0;
	clip.w = (int)canv->canvasWidth;
	clip.h = (int)canv->canvasHeight;
	if (baseline < 0 || baseline - size > clip.h)
		return 0;
	ChFontDrawTextClipped(canv, font, (char*)text, x, baseline, color, &clip);
	return (int)ChFontGetWidth(font, (char*)text);
}

/**
 * @brief ControlTextWidth -- width of text at a size
 */
int ControlTextWidth(const char* text, int size) {
	ChFont* font = control.app->baseFont;
	if (!font || !text || !text[0])
		return 0;
	ChFontSetSize(font, size);
	return (int)ChFontGetWidth(font, (char*)text);
}

/**
 * @brief ControlDrawTextRight -- draw text that ends at the given x
 */
void ControlDrawTextRight(ChCanvas* canv, const char* text, int right, int baseline, int size, uint32_t color) {
	ControlDrawText(canv, text, right - ControlTextWidth(text, size), baseline, size, color);
}

/**
 * @brief ControlCardX -- left edge of cards on every page
 */
int ControlCardX() {
	return CONTROL_PAGE_MARGIN;
}

/**
 * @brief ControlCardW -- width of cards on a page
 */
int ControlCardW(ControlPage* page) {
	return page->width - CONTROL_PAGE_MARGIN * 2;
}

/**
 * @brief ControlDrawPageHeader -- page title and subtitle
 * @return y below the header
 */
int ControlDrawPageHeader(ChCanvas* canv, ControlPage* page) {
	int y = CONTROL_PAGE_MARGIN;
	ControlDrawText(canv, page->title, CONTROL_PAGE_MARGIN, y + 22, CONTROL_FONT_TITLE, CONTROL_COLOR_TEXT);
	y += 30;
	if (page->subtitle) {
		ControlDrawText(canv, page->subtitle, CONTROL_PAGE_MARGIN, y + 16, CONTROL_FONT_SMALL + 1,
						CONTROL_COLOR_TEXT_DIM);
		y += 24;
	}
	return y + 12;
}

/**
 * @brief ControlDrawSection -- small heading above a card
 * @return y where the card starts
 */
int ControlDrawSection(ChCanvas* canv, const char* title, int y) {
	ControlDrawText(canv, title, CONTROL_PAGE_MARGIN + 4, y + 14, CONTROL_FONT_SECTION, CONTROL_COLOR_TEXT_DIM);
	return y + 24;
}

/**
 * @brief ControlDrawRowLabel -- label of a card row, with an optional
 * second line
 */
void ControlDrawRowLabel(ChCanvas* canv, int y, const char* label, const char* detail) {
	int x = ControlCardX() + 16;
	if (detail && detail[0]) {
		ControlDrawText(canv, label, x, y + 21, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT);
		ControlDrawText(canv, detail, x, y + 38, CONTROL_FONT_SMALL, CONTROL_COLOR_TEXT_DIM);
	} else {
		ControlDrawText(canv, label, x, y + 29, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT);
	}
}

/**
 * @brief ControlDrawDivider -- thin line between card rows
 */
void ControlDrawDivider(ChCanvas* canv, int y) {
	int w = (int)canv->canvasWidth - CONTROL_PAGE_MARGIN * 2 - 32;
	ControlFillRect(canv, ControlCardX() + 16, y, w, 1, CONTROL_COLOR_DIVIDER);
}

/**
 * @brief ControlDrawSignal -- four rising bars, level 0..4 filled
 */
void ControlDrawSignal(ChCanvas* canv, int x, int baseline, int level, uint32_t color) {
	for (int i = 0; i < 4; i++) {
		int h = 4 + i * 3;
		uint32_t c = i < level ? color : CONTROL_COLOR_CARD_BORDER;
		ControlFillRect(canv, x + i * 5, baseline - h, 3, h, c);
	}
}

/* ------------------------------------------------------------------ */
/*  widget helpers                                                     */
/* ------------------------------------------------------------------ */

/**
 * @brief ControlButtonPaint -- rounded button painter
 */
static void ControlButtonPaint(ChWidget* wid, ChWindow* win) {
	ChButton* b = (ChButton*)wid;
	bool primary = (b->styleFlags & CONTROL_BUTTON_PRIMARY) != 0;
	bool disabled = (b->styleFlags & CH_BUTTON_DISABLED) != 0;
	uint32_t fill, border, text;
	if (primary) {
		fill = wid->clicked ? CONTROL_COLOR_ACCENT_DARK : CONTROL_COLOR_ACCENT;
		if (wid->hover && !wid->clicked)
			fill = 0xFF3B7BF0;
		border = fill;
		text = 0xFFFFFFFF;
	} else {
		fill = wid->clicked ? CONTROL_COLOR_DIVIDER : (wid->hover ? CONTROL_COLOR_HOVER : CONTROL_COLOR_CARD);
		border = CONTROL_COLOR_CARD_BORDER;
		text = CONTROL_COLOR_TEXT;
	}
	if (disabled) {
		fill = CONTROL_COLOR_HOVER;
		border = CONTROL_COLOR_CARD_BORDER;
		text = CONTROL_COLOR_TEXT_DIM;
	}
	ControlFillRect(win->canv, wid->x, wid->y, wid->w, wid->h, CONTROL_COLOR_CARD);
	ControlFillRounded(win->canv, wid->x, wid->y, wid->w, wid->h, 6, border);
	ControlFillRounded(win->canv, wid->x + 1, wid->y + 1, wid->w - 2, wid->h - 2, 5, fill);
	int tw = ControlTextWidth(b->title, CONTROL_FONT_SMALL + 1);
	ControlDrawText(win->canv, b->title, wid->x + (wid->w - tw) / 2, wid->y + wid->h / 2 + 5,
					CONTROL_FONT_SMALL + 1, text);
}

/**
 * @brief ControlCreateButton -- Chitralekha button at page coordinates
 */
ChButton* ControlCreateButton(const char* text, int x, int y, int w, int h, bool primary) {
	ChButton* b = ChCreateButton(0, 0, w, h, (char*)text);
	b->base.x = x;
	b->base.y = y;
	b->base.visible = true;
	b->base.ChPaintHandler = ControlButtonPaint;
	b->styleFlags = primary ? CONTROL_BUTTON_PRIMARY : 0;
	return b;
}

/**
 * @brief ControlButtonSetText -- change a button label
 */
void ControlButtonSetText(ChButton* button, const char* text) {
	if (button->title && strcmp(button->title, text) == 0)
		return;
	char* t = (char*)malloc(strlen(text) + 1);
	if (!t)
		return;
	strcpy(t, text);
	free(button->title);
	button->title = t;
}

/**
 * @brief ControlCreateSwitch -- Chitralekha on/off button at page coordinates
 */
ChOnOffButton* ControlCreateSwitch(int x, int y, bool on) {
	ChOnOffButton* sw = ChCreateOnOffButton(x, y, on ? CH_ONOFF_VALUE_ON : CH_ONOFF_VALUE_OFF);
	sw->wid.visible = true;
	return sw;
}

/**
 * @brief ControlSwitchSet -- change an on/off button without an action
 */
void ControlSwitchSet(ChOnOffButton* sw, bool on) {
	sw->value = on ? CH_ONOFF_VALUE_ON : CH_ONOFF_VALUE_OFF;
}

/**
 * @brief ControlCreateSlider -- horizontal Chitralekha slider, 0..100
 */
ChSlider* ControlCreateSlider(int x, int y, int length) {
	/* ChCreateSlider adds the title bar height to y */
	ChSlider* s = ChCreateSlider(CHITRALEKHA_SLIDER_HORIZONTAL, x, y - CONTROL_TITLEBAR, length);
	s->type = CHITRALEKHA_SLIDER_HORIZONTAL;
	s->base.visible = true;
	ChSliderSetMin(s, 0);
	ChSliderSetMax(s, 100);
	ChSliderSetStepSize(s, 1);
	s->useCustomColor = true;
	s->customColor1 = 0xFF5B8FF2;
	s->customColor2 = CONTROL_COLOR_ACCENT;
	s->outlineColor = CONTROL_COLOR_CARD_BORDER;
	return s;
}

/**
 * @brief ControlSliderSet -- move a slider to a percentage
 */
void ControlSliderSet(ChSlider* slider, int percent) {
	if (percent < 0)
		percent = 0;
	if (percent > 100)
		percent = 100;
	int travel = slider->base.w - 15;
	slider->thumbX = travel * percent / 100;
	slider->lastThumbX = slider->thumbX;
	slider->progressPixel = slider->thumbX + 7;
	slider->currentVal = (float)percent;
}

/**
 * @brief ControlSliderGet -- percentage from the thumb position. The
 * Chitralekha slider moves its value by steps, the thumb position is
 * the reliable figure, so the value is derived from it and the slider is
 * repainted to match.
 */
int ControlSliderGet(ChSlider* slider) {
	int travel = slider->base.w - 15;
	if (travel <= 0)
		return 0;
	int percent = slider->thumbX * 100 / travel;
	if (percent < 0)
		percent = 0;
	if (percent > 100)
		percent = 100;
	slider->progressPixel = slider->thumbX + 7;
	if (slider->progressPixel > slider->base.w)
		slider->progressPixel = slider->base.w;
	slider->currentVal = (float)percent;
	if (slider->base.ChPaintHandler)
		slider->base.ChPaintHandler((ChWidget*)slider, control.win);
	return percent;
}

/* ------------------------------------------------------------------ */
/*  pages                                                              */
/* ------------------------------------------------------------------ */

/**
 * @brief ControlPageInit -- reset a page structure
 */
void ControlPageInit(ControlPage* page) {
	memset(page, 0, sizeof(ControlPage));
}

/**
 * @brief ControlPageAdd -- place a widget on a page
 */
void ControlPageAdd(ControlPage* page, ChWidget* widget) {
	if (!widget || page->childCount >= CONTROL_MAX_CHILDREN)
		return;
	widget->visible = true;
	page->children[page->childCount].widget = widget;
	page->children[page->childCount].hidden = false;
	page->childCount++;
}

/**
 * @brief ControlPageShowChild -- show or hide a widget on a page
 */
void ControlPageShowChild(ControlPage* page, ChWidget* widget, bool show) {
	for (int i = 0; i < page->childCount; i++) {
		if (page->children[i].widget == widget) {
			page->children[i].hidden = !show;
			if (!show) {
				widget->hover = false;
				widget->clicked = false;
				widget->hoverPainted = false;
			}
			if (!show && control.hovered == widget)
				control.hovered = NULL;
			if (!show && control.captured == widget)
				control.captured = NULL;
			return;
		}
	}
}

/* canvases replaced while a page canvas is active, freed once none is */
#define CONTROL_RETIRED_MAX 8
static ChCanvas* ctrlRetired[CONTROL_RETIRED_MAX];
static int ctrlRetiredCount;
static int ctrlCanvasDepth;

/**
 * @brief ControlCanvasFree -- release a page canvas and its pixels
 */
static void ControlCanvasFree(ChCanvas* c) {
	ChDeAllocateBuffer(c);
	free(c);
}

/**
 * @brief ControlCanvasRelease -- free a replaced page canvas, or keep it
 * until the event that may still draw into it has finished
 */
static void ControlCanvasRelease(ChCanvas* c) {
	if (ctrlCanvasDepth == 0) {
		ControlCanvasFree(c);
		return;
	}
	if (ctrlRetiredCount < CONTROL_RETIRED_MAX)
		ctrlRetired[ctrlRetiredCount++] = c;
}

/**
 * @brief ControlPageCanvas -- make sure the page canvas is at least the
 * given height
 */
static bool ControlPageCanvas(ControlPage* page, int height) {
	if (height < control.viewH)
		height = control.viewH;
	if (height > CONTROL_PAGE_MAX_H)
		height = CONTROL_PAGE_MAX_H;
	if (page->canvas && (int)page->canvas->canvasHeight >= height && (int)page->canvas->canvasWidth == page->width)
		return true;
	height = (height + 127) & ~127;
	if (height > CONTROL_PAGE_MAX_H)
		height = CONTROL_PAGE_MAX_H;
	if (page->canvas) {
		ControlCanvasRelease(page->canvas);
		page->canvas = NULL;
	}
	ChCanvas* c = (ChCanvas*)malloc(sizeof(ChCanvas));
	if (!c)
		return false;
	memcpy(c, control.win->canv, sizeof(ChCanvas));
	c->canvasWidth = (uint32_t)page->width;
	c->canvasHeight = (uint32_t)height;
	c->buffer = NULL;
	c->bufferSz = 0;
	if (!ChAllocateBuffer(c)) {
		free(c);
		return false;
	}
	page->canvas = c;
	return true;
}

/* window buffer saved while a page canvas is active, see ControlCanvasEnter */
static uint32_t* ctrlSavedBuffer;

/**
 * @brief ControlCanvasEnter -- route Chitralekha painting to a page canvas.
 * ChWindowUpdate copies the canvas into the window buffer whenever the two
 * differ, so the window buffer points at the page canvas too while it is
 * active: widget updates in page coordinates then copy nothing.
 */
static ChCanvas* ControlCanvasEnter(ControlPage* page, uint32_t* savedColor) {
	ChCanvas* saved = control.win->canv;
	*savedColor = control.win->color;
	if (ctrlCanvasDepth++ == 0)
		ctrlSavedBuffer = control.win->buffer;
	control.win->canv = page->canvas;
	control.win->buffer = page->canvas->buffer;
	/* sliders clear their track with the window colour, cards are white */
	control.win->color = CONTROL_COLOR_CARD;
	return saved;
}

/**
 * @brief ControlCanvasLeave -- restore the window canvas
 */
static void ControlCanvasLeave(ChCanvas* saved, uint32_t savedColor) {
	control.win->canv = saved;
	control.win->color = savedColor;
	if (--ctrlCanvasDepth == 0) {
		control.win->buffer = ctrlSavedBuffer;
		for (int i = 0; i < ctrlRetiredCount; i++)
			ControlCanvasFree(ctrlRetired[i]);
		ctrlRetiredCount = 0;
	} else {
		control.win->buffer = saved->buffer;
	}
}

/**
 * @brief ControlPageRender -- draw a whole page into its canvas
 */
void ControlPageRender(ControlPage* page) {
	if (!page->width)
		page->width = control.viewW;
	if (!ControlPageCanvas(page, page->contentHeight))
		return;
	for (int pass = 0; pass < 2; pass++) {
		ChCanvas* canv = page->canvas;
		ControlFillRect(canv, 0, 0, (int)canv->canvasWidth, (int)canv->canvasHeight, CONTROL_COLOR_PAGE);
		int h = page->Paint ? page->Paint(page, canv) : control.viewH;
		page->contentHeight = h;
		if (h > (int)canv->canvasHeight && (int)canv->canvasHeight < CONTROL_PAGE_MAX_H) {
			if (!ControlPageCanvas(page, h))
				return;
			continue;
		}
		break;
	}
	uint32_t savedColor;
	ChCanvas* saved = ControlCanvasEnter(page, &savedColor);
	for (int i = 0; i < page->childCount; i++) {
		ChWidget* w = page->children[i].widget;
		if (page->children[i].hidden || !w->ChPaintHandler)
			continue;
		if (w->y + w->h > (int)page->canvas->canvasHeight)
			continue;
		w->ChPaintHandler(w, control.win);
	}
	ControlCanvasLeave(saved, savedColor);

	int maxScroll = page->contentHeight - control.viewH;
	if (maxScroll < 0)
		maxScroll = 0;
	if (page->scrollY > maxScroll)
		page->scrollY = maxScroll;
	if (page->scrollY < 0)
		page->scrollY = 0;
}

/* ------------------------------------------------------------------ */
/*  page view                                                          */
/* ------------------------------------------------------------------ */

/**
 * @brief ControlScrollThumb -- geometry of the scroll thumb, view coordinates
 * @return false when the page fits and has no scroll bar
 */
static bool ControlScrollThumb(ControlPage* page, int* y, int* h) {
	int content = page->contentHeight;
	int vh = control.viewH;
	if (content <= vh)
		return false;
	int th = vh * vh / content;
	if (th < 32)
		th = 32;
	int range = content - vh;
	*h = th;
	*y = page->scrollY * (vh - th) / range;
	return true;
}

/**
 * @brief ControlViewRoundCorners -- the page view covers the bottom right
 * window corner, its rounding is put back in the window canvas before the
 * canvas is copied to the window
 */
static void ControlViewRoundCorners() {
	ChWindow* win = control.win;
	if (win->canv && win->canv->buffer && win->info && (int)win->canv->canvasWidth == win->info->width)
		_apply_rounded_corner(win->canv->buffer, 8, win->info->width, win->info->height);
}

/**
 * @brief ControlViewBlit -- copy the visible slice of the current page into
 * the window canvas
 */
static void ControlViewBlit() {
	ControlPage* page = control.current;
	ChCanvas* dst = control.win->canv;
	if (!page || !page->canvas || !dst->buffer)
		return;
	int dw = (int)dst->canvasWidth;
	int sw = (int)page->canvas->canvasWidth;
	int sh = (int)page->canvas->canvasHeight;
	int w = control.viewW < sw ? control.viewW : sw;
	for (int y = 0; y < control.viewH; y++) {
		uint32_t* out = dst->buffer + (uint64_t)(control.viewY + y) * dw + control.viewX;
		int sy = page->scrollY + y;
		if (sy >= sh) {
			for (int x = 0; x < control.viewW; x++)
				out[x] = CONTROL_COLOR_PAGE;
			continue;
		}
		memcpy(out, page->canvas->buffer + (uint64_t)sy * sw, (size_t)w * 4);
	}
	int ty, th;
	if (ControlScrollThumb(page, &ty, &th)) {
		ControlFillRounded(dst, control.viewX + control.viewW - CONTROL_SCROLLBAR_W - 3, control.viewY + ty,
						   CONTROL_SCROLLBAR_W, th, 3, CONTROL_COLOR_SCROLLBAR);
	}
	ControlViewRoundCorners();
}

/**
 * @brief ControlViewPresent -- show the current page in the window
 */
void ControlViewPresent() {
	/* inside a widget event the page view presents once the event is done */
	if (control.animating || ctrlCanvasDepth > 0)
		return;
	ControlViewBlit();
	ChWindowUpdate(control.win, control.viewX, control.viewY, control.viewW, control.viewH, 0, 1);
}

/**
 * @brief ControlPageRefresh -- redraw a page after its content changed
 */
void ControlPageRefresh(ControlPage* page) {
	if (!page)
		return;
	ControlPageRender(page);
	if (page == control.current)
		ControlViewPresent();
}

/**
 * @brief ControlViewScrollTo -- scroll the current page
 */
void ControlViewScrollTo(int y) {
	ControlPage* page = control.current;
	if (!page)
		return;
	int maxScroll = page->contentHeight - control.viewH;
	if (maxScroll < 0)
		maxScroll = 0;
	if (y > maxScroll)
		y = maxScroll;
	if (y < 0)
		y = 0;
	if (y == page->scrollY)
		return;
	page->scrollY = y;
	ControlViewPresent();
}

/**
 * @brief ControlBlendPixel -- mix two pixels, a = 0..256 weight of b
 */
static inline uint32_t ControlBlendPixel(uint32_t a, uint32_t b, uint32_t w) {
	uint32_t iw = 256 - w;
	uint32_t rb = (((a & 0x00FF00FF) * iw + (b & 0x00FF00FF) * w) >> 8) & 0x00FF00FF;
	uint32_t g = (((a & 0x0000FF00) * iw + (b & 0x0000FF00) * w) >> 8) & 0x0000FF00;
	return 0xFF000000 | rb | g;
}

/**
 * @brief ControlViewSnapshot -- keep the visible view pixels for the start
 * of a page change animation
 */
static void ControlViewSnapshot() {
	size_t sz = (size_t)control.viewW * control.viewH * 4;
	if (!control.previousPixels) {
		control.previousPixels = (uint32_t*)malloc(sz);
		if (!control.previousPixels)
			return;
	}
	ChCanvas* src = control.win->canv;
	int sw = (int)src->canvasWidth;
	for (int y = 0; y < control.viewH; y++)
		memcpy(control.previousPixels + (uint64_t)y * control.viewW,
			   src->buffer + (uint64_t)(control.viewY + y) * sw + control.viewX, (size_t)control.viewW * 4);
}

/**
 * @brief ControlViewBeginTransition -- start the slide from the pixels on
 * screen to the current page
 */
void ControlViewBeginTransition() {
	ControlViewSnapshot();
	if (!control.previousPixels) {
		control.animating = false;
		return;
	}
	/* the clock starts with the first frame, see ControlViewStep */
	control.animStart = 0;
	control.animating = true;
}

/**
 * @brief ControlViewStep -- draw one frame of the page change animation:
 * the new page slides in from the right while it fades over the old one
 */
void ControlViewStep(uint64_t nowMs) {
	if (!control.animating)
		return;
	ControlPage* page = control.current;
	if (!control.animStart)
		control.animStart = nowMs;
	uint64_t elapsed = nowMs - control.animStart;
	if (elapsed >= CONTROL_ANIM_MS || !page || !page->canvas) {
		control.animating = false;
		ControlViewPresent();
		return;
	}
	float t = (float)elapsed / (float)CONTROL_ANIM_MS;
	float inv = 1.0f - t;
	float e = 1.0f - inv * inv * inv;
	int shift = (int)((1.0f - e) * CONTROL_ANIM_SHIFT);
	uint32_t weight = (uint32_t)(e * 256.0f);

	ChCanvas* dst = control.win->canv;
	int dw = (int)dst->canvasWidth;
	int sw = (int)page->canvas->canvasWidth;
	int sh = (int)page->canvas->canvasHeight;
	for (int y = 0; y < control.viewH; y++) {
		uint32_t* out = dst->buffer + (uint64_t)(control.viewY + y) * dw + control.viewX;
		uint32_t* old = control.previousPixels + (uint64_t)y * control.viewW;
		int sy = page->scrollY + y;
		uint32_t* row = sy < sh ? page->canvas->buffer + (uint64_t)sy * sw : NULL;
		for (int x = 0; x < control.viewW; x++) {
			int nx = x - shift;
			uint32_t np = (row && nx >= 0 && nx < sw) ? row[nx] : CONTROL_COLOR_PAGE;
			out[x] = ControlBlendPixel(old[x], np, weight);
		}
	}
	ControlViewRoundCorners();
	ChWindowUpdate(control.win, control.viewX, control.viewY, control.viewW, control.viewH, 0, 1);
}

/**
 * @brief ControlChildAt -- the widget under a page point
 */
static ChWidget* ControlChildAt(ControlPage* page, int x, int y) {
	for (int i = page->childCount - 1; i >= 0; i--) {
		if (page->children[i].hidden)
			continue;
		ChWidget* w = page->children[i].widget;
		if (x >= w->x && x < w->x + w->w && y >= w->y - CONTROL_HIT_SLOP && y < w->y + w->h + CONTROL_HIT_SLOP)
			return w;
	}
	return NULL;
}

/**
 * @brief ControlIsField -- whether a widget is a Control text field
 */
extern void ControlFieldPaint(ChWidget* wid, ChWindow* win);
static bool ControlIsField(ChWidget* w) {
	return w && w->ChPaintHandler == ControlFieldPaint;
}

/**
 * @brief ControlIsDisabledButton -- a button drawn as disabled takes no input
 */
static bool ControlIsDisabledButton(ChWidget* w) {
	return w && w->ChPaintHandler == ControlButtonPaint && (((ChButton*)w)->styleFlags & CH_BUTTON_DISABLED);
}

/**
 * @brief ControlSetFieldFocus -- move keyboard focus to a field, or nowhere
 */
static void ControlSetFieldFocus(ControlPage* page, ChWidget* field) {
	if (control.focusedField == field)
		return;
	uint32_t savedColor;
	ChCanvas* saved = ControlCanvasEnter(page, &savedColor);
	if (control.focusedField) {
		((ControlField*)control.focusedField)->focused = false;
		control.focusedField->ChPaintHandler(control.focusedField, control.win);
	}
	control.focusedField = field;
	if (field) {
		((ControlField*)field)->focused = true;
		field->ChPaintHandler(field, control.win);
	}
	ControlCanvasLeave(saved, savedColor);
}

/**
 * @brief ControlViewFocusField -- give keyboard focus to a field of the
 * current page, NULL removes it
 */
void ControlViewFocusField(ChWidget* field) {
	if (!control.current || !control.current->canvas)
		return;
	ControlSetFieldFocus(control.current, field);
}

/**
 * @brief ControlDispatch -- hand one mouse event to a page widget
 */
static void ControlDispatch(ControlPage* page, ChWidget* w, int cx, int cy, int button) {
	if (!w->ChMouseEvent)
		return;
	uint32_t savedColor;
	ChCanvas* saved = ControlCanvasEnter(page, &savedColor);
	w->ChMouseEvent(w, control.win, control.win->info->x + cx, control.win->info->y + cy, button);
	ControlCanvasLeave(saved, savedColor);
}

/**
 * @brief ControlViewMouse -- mouse handler of the page view widget
 */
static void ControlViewMouse(ChWidget* wid, ChWindow* win, int x, int y, int button) {
	static int lastButton;
	ControlPage* page = control.current;
	if (!page || !page->canvas)
		return;
	int lx = x - win->info->x - control.viewX;
	int ly = y - win->info->y - control.viewY;
	bool inside = lx >= 0 && lx < control.viewW && ly >= 0 && ly < control.viewH;

	if (button == DEODHAI_MOUSE_MSG_SCROLL_UP || button == DEODHAI_MOUSE_MSG_SCROLL_DOWN) {
		if (inside && !control.animating)
			ControlViewScrollTo(page->scrollY +
								(button == DEODHAI_MOUSE_MSG_SCROLL_DOWN ? CONTROL_SCROLL_STEP : -CONTROL_SCROLL_STEP));
		return;
	}
	if (control.animating) {
		lastButton = button;
		return;
	}

	bool press = button && !lastButton;
	lastButton = button;

	/* scroll bar drag */
	int ty, th;
	bool hasBar = ControlScrollThumb(page, &ty, &th);
	if (control.scrollDrag) {
		if (!button) {
			control.scrollDrag = false;
			win->focusedWidget = NULL;
			return;
		}
		int range = page->contentHeight - control.viewH;
		int track = control.viewH - th;
		if (track > 0)
			ControlViewScrollTo(control.scrollDragStart + (ly - control.scrollDragY) * range / track);
		win->focusedWidget = wid;
		return;
	}
	if (press && hasBar && inside && lx >= control.viewW - CONTROL_SCROLLBAR_W - 8) {
		if (ly >= ty && ly < ty + th) {
			control.scrollDrag = true;
			control.scrollDragY = ly;
			control.scrollDragStart = page->scrollY;
			win->focusedWidget = wid;
		} else {
			ControlViewScrollTo(page->scrollY + (ly < ty ? -control.viewH : control.viewH));
		}
		return;
	}

	int cx = lx;
	int cy = ly + page->scrollY;
	ChWidget* target = control.captured;
	if (!target && inside)
		target = ControlChildAt(page, cx, cy);
	if (ControlIsDisabledButton(target))
		target = NULL;

	bool changed = false;
	if (control.hovered && control.hovered != target) {
		ChWidget* old = control.hovered;
		old->hover = false;
		old->KillFocus = true;
		ControlDispatch(page, old, cx, cy, 0);
		old->clicked = false;
		control.hovered = NULL;
		changed = true;
	}

	if (press) {
		ChWidget* field = ControlIsField(target) ? target : NULL;
		if (control.focusedField != field) {
			ControlSetFieldFocus(page, field);
			changed = true;
		}
	}

	if (target) {
		if (control.hovered != target)
			changed = true;
		target->hover = true;
		target->KillFocus = false;
		control.hovered = target;
		ChWidget* before = (ChWidget*)win->focusedWidget;
		ControlDispatch(page, target, cx, cy, button);
		/* a page action can rebuild the page and remove the target */
		if (control.current != page)
			return;
		if (button) {
			changed = true;
			/* a slider drag or a button press grabs the window focus,
			 * events keep coming through the page view instead */
			if (win->focusedWidget && win->focusedWidget != before && win->focusedWidget != wid)
				control.captured = target;
			if (control.captured)
				win->focusedWidget = wid;
		}
	} else if (inside) {
		if (press && page->Click)
			changed |= page->Click(page, cx, cy);
		else if (!button && page->Hover)
			changed |= page->Hover(page, cx, cy);
		if (changed && (page->Click || page->Hover))
			ControlPageRender(page);
	}

	if (!button) {
		if (control.captured)
			changed = true;
		control.captured = NULL;
	}
	if (changed && control.current == page)
		ControlViewPresent();
}

/**
 * @brief ControlViewMouseLeave -- the pointer left the window
 */
void ControlViewMouseLeave() {
	ControlPage* page = control.current;
	if (!page)
		return;
	bool changed = false;
	if (control.hovered) {
		control.hovered->hover = false;
		control.hovered->clicked = false;
		ControlDispatch(page, control.hovered, -1000, -1000, 0);
		control.hovered = NULL;
		changed = true;
	}
	if (page->Hover && page->Hover(page, -1, -1)) {
		ControlPageRender(page);
		changed = true;
	}
	if (changed)
		ControlViewPresent();
}

/**
 * @brief ControlViewKey -- a typed character for the focused field or the page
 */
void ControlViewKey(int c) {
	ControlPage* page = control.current;
	if (!page || c == 0)
		return;
	if (control.focusedField) {
		ControlField* f = (ControlField*)control.focusedField;
		if (c == '\t') {
			/* move to the next field on the page */
			int idx = -1;
			for (int i = 0; i < page->childCount; i++)
				if (page->children[i].widget == control.focusedField)
					idx = i;
			for (int n = 1; n <= page->childCount; n++) {
				int j = (idx + n) % page->childCount;
				ChWidget* w = page->children[j].widget;
				if (!page->children[j].hidden && ControlIsField(w)) {
					ControlSetFieldFocus(page, w);
					break;
				}
			}
			ControlViewPresent();
			return;
		}
		if (ControlFieldKey(f, c)) {
			uint32_t savedColor;
			ChCanvas* saved = ControlCanvasEnter(page, &savedColor);
			f->base.ChPaintHandler(&f->base, control.win);
			ControlCanvasLeave(saved, savedColor);
			if (control.current == page)
				ControlViewPresent();
		}
		return;
	}
	if (page->Key)
		page->Key(page, c);
}

/**
 * @brief ControlViewPaint -- paint handler of the page view widget, called
 * when the whole window repaints
 */
static void ControlViewPaint(ChWidget* wid, ChWindow* win) {
	(void)wid;
	(void)win;
	if (control.animating)
		return;
	ControlViewBlit();
}

/**
 * @brief ControlCreateView -- the widget that shows the current page
 */
ChWidget* ControlCreateView(int x, int y, int w, int h) {
	ChWidget* v = (ChWidget*)malloc(sizeof(ChWidget));
	memset(v, 0, sizeof(ChWidget));
	v->x = x;
	v->y = y;
	v->w = w;
	v->h = h;
	v->visible = true;
	v->ChPaintHandler = ControlViewPaint;
	v->ChMouseEvent = ControlViewMouse;
	control.viewX = x;
	control.viewY = y;
	control.viewW = w;
	control.viewH = h;
	return v;
}
