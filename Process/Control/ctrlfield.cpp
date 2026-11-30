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
 * ctrlfield.cpp -- single line text field with keyboard input, used for
 * Wi-Fi passwords, addresses and names. The Chitralekha text box has no
 * key handling of its own, this widget keeps its text and caret itself.
 */

#include "ctrl.h"
#include <stdlib.h>
#include <string.h>

#define CONTROL_FIELD_HEIGHT 32

/**
 * @brief ControlFieldPaint -- draw the field, its text and the caret
 */
void ControlFieldPaint(ChWidget* wid, ChWindow* win) {
	ControlField* f = (ControlField*)wid;
	ChCanvas* c = win->canv;
	uint32_t border = f->focused ? CONTROL_COLOR_ACCENT : (wid->hover ? 0xFFB8BEC6 : CONTROL_COLOR_CARD_BORDER);
	ControlFillRect(c, wid->x, wid->y, wid->w, wid->h, CONTROL_COLOR_CARD);
	ControlFillRounded(c, wid->x, wid->y, wid->w, wid->h, 6, border);
	if (f->focused)
		ControlFillRounded(c, wid->x + 1, wid->y + 1, wid->w - 2, wid->h - 2, 5, border);
	int inset = f->focused ? 2 : 1;
	ControlFillRounded(c, wid->x + inset, wid->y + inset, wid->w - inset * 2, wid->h - inset * 2, 6 - inset,
					   CONTROL_COLOR_CARD);

	char shown[CONTROL_FIELD_MAX];
	size_t n = strlen(f->text);
	if (f->secret) {
		for (size_t i = 0; i < n; i++)
			shown[i] = '*';
		shown[n] = 0;
	} else {
		memcpy(shown, f->text, n + 1);
	}

	/* keep the end of a long text visible */
	int avail = wid->w - 24;
	const char* view = shown;
	while (*view && ControlTextWidth(view, CONTROL_FONT_BODY) > avail)
		view++;

	int baseline = wid->y + wid->h / 2 + 5;
	int tx = wid->x + 10;
	int tw = 0;
	if (n)
		tw = ControlDrawText(c, view, tx, baseline, CONTROL_FONT_BODY, CONTROL_COLOR_TEXT);
	else if (f->placeholder[0])
		ControlDrawText(c, f->placeholder, tx, baseline, CONTROL_FONT_BODY, 0xFFA0A7AF);
	if (f->focused)
		ControlFillRect(c, tx + tw + 1, wid->y + 8, 2, wid->h - 16, CONTROL_COLOR_ACCENT);
}

/**
 * @brief ControlFieldMouse -- mouse handler, focus is moved by the page view
 */
static void ControlFieldMouse(ChWidget* wid, ChWindow* win, int x, int y, int button) {
	(void)x;
	(void)y;
	(void)button;
	if (wid->hover != wid->hoverPainted) {
		wid->hoverPainted = wid->hover;
		ControlFieldPaint(wid, win);
	}
}

/**
 * @brief ControlFieldDestroy -- release a field
 */
static void ControlFieldDestroy(ChWidget* wid, ChWindow* win) {
	(void)win;
	free(wid);
}

/**
 * @brief ControlCreateField -- create a text field at page coordinates
 */
ControlField* ControlCreateField(int x, int y, int w, const char* placeholder, bool secret) {
	ControlField* f = (ControlField*)malloc(sizeof(ControlField));
	memset(f, 0, sizeof(ControlField));
	f->base.x = x;
	f->base.y = y;
	f->base.w = w;
	f->base.h = CONTROL_FIELD_HEIGHT;
	f->base.visible = true;
	f->base.ChPaintHandler = ControlFieldPaint;
	f->base.ChMouseEvent = ControlFieldMouse;
	f->base.ChDestroy = ControlFieldDestroy;
	f->secret = secret;
	if (placeholder)
		strncpy(f->placeholder, placeholder, sizeof(f->placeholder) - 1);
	return f;
}

/**
 * @brief ControlFieldSetText -- replace the text of a field
 */
void ControlFieldSetText(ControlField* field, const char* text) {
	strncpy(field->text, text ? text : "", CONTROL_FIELD_MAX - 1);
	field->text[CONTROL_FIELD_MAX - 1] = 0;
}

/**
 * @brief ControlFieldKey -- apply one typed character
 * @return true when the text changed or Enter was handled
 */
bool ControlFieldKey(ControlField* field, int c) {
	size_t n = strlen(field->text);
	if (c == '\b') {
		if (!n)
			return false;
		field->text[n - 1] = 0;
		return true;
	}
	if (c == '\n' || c == '\r') {
		if (field->OnEnter)
			field->OnEnter(field);
		return true;
	}
	if (c < 32 || c > 126)
		return false;
	if (field->numericDots && !((c >= '0' && c <= '9') || c == '.'))
		return false;
	if (n + 1 >= CONTROL_FIELD_MAX)
		return false;
	field->text[n] = (char)c;
	field->text[n + 1] = 0;
	return true;
}
