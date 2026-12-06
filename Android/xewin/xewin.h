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

/*
 * xewin -- a XenevaOS desktop window for Linux (Android NDK) programs.
 *
 * The program asks DeodhaiXR, XenevaOS's compositor, for a window the way
 * every XenevaOS application does (a CREATEWIN message through
 * /dev/postbox), maps the window's shared pixel buffer and draws into it:
 * 32-bit 0xAARRGGBB pixels, width * height, no padding. xewin_update tells
 * the compositor which part changed. The few XenevaOS calls this needs
 * are reached through the kernel's native gate (Linux syscall numbers
 * from 0x8000, KernelAA64/Hal/systable.c AuXenevaGateCall).
 *
 * The window has no chrome of its own: the program draws its title bar
 * and decides what a click there does (xewin_move, xewin_close).
 */

#ifndef XEWIN_H
#define XEWIN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct xewin xewin_t;

enum {
	XEWIN_EVENT_NONE = 0,
	XEWIN_EVENT_MOUSE,	/* x, y in the window; buttons: bit 0 left */
	XEWIN_EVENT_LEAVE,	/* the pointer left the window */
	XEWIN_EVENT_KEY,	/* key: XenevaOS key code */
	XEWIN_EVENT_CLOSED, /* the compositor closed the window */
};

typedef struct {
	int type;
	int x, y;
	int buttons;
	int key;
} xewin_event_t;

/* a window of w x h pixels at (x, y) on the screen; NULL when the
 * compositor does not answer */
xewin_t* xewin_create(const char* title, int x, int y, int w, int h);
uint32_t* xewin_pixels(xewin_t* win);
int xewin_width(xewin_t* win);
int xewin_height(xewin_t* win);
/* the rectangle's pixels are ready to be shown */
void xewin_update(xewin_t* win, int x, int y, int w, int h);
/* the next event, 0 when there is none */
int xewin_poll(xewin_t* win, xewin_event_t* ev);
/* move the window to (x, y) on the screen; its position now */
void xewin_move(xewin_t* win, int x, int y);
void xewin_position(xewin_t* win, int* x, int* y);
void xewin_close(xewin_t* win);

#ifdef __cplusplus
}
#endif

#endif
