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
 * maximize.h -- maximize and restore of application windows.
 *
 * The maximize button sends DEODHAI_MESSAGE_WINDOW_MAXIMIZE. The window is
 * resized for real to the work area through the same buffer exchange that
 * edge dragging uses (resize.h): DESTROY_BUFFER to the client, the client
 * unmaps and answers BUFFER_DESTROYED, a new buffer of the new size is
 * created and the client gets REINIT_BUFFER. The old buffer is released
 * on every change, in both directions, so a restored window holds only a
 * buffer of its restored size.
 *
 * The work area is the screen minus the Namdapha bar ("switcher" window).
 * While the size changes, the window is drawn scaled from its old to its
 * new rectangle.
 */

#ifndef __DEODHAI_MAXIMIZE_H__
#define __DEODHAI_MAXIMIZE_H__

#include "window.h"
#include "deodxr.h"

/* Window::maxPending: what the outstanding resize request is for */
#define MAXIMIZE_PENDING_NONE	 0
#define MAXIMIZE_PENDING_RESTORE 1
#define MAXIMIZE_PENDING_MAXIMIZE 2

/**
 * @brief DeodhaiMaximizeWorkArea -- the screen area a maximized window
 * fills: the whole screen minus the edge the Namdapha bar sits on
 * @param aotList -- first always-on-top window
 * @param screenW -- screen width
 * @param screenH -- screen height
 * @param out -- receives the work area
 */
void DeodhaiMaximizeWorkArea(Window* aotList, int screenW, int screenH, Rect* out);

/**
 * @brief DeodhaiMaximizeToggle -- maximize a window to the work area, or
 * restore a maximized window to the rectangle it had before
 * @param win -- window to change
 * @param postbox -- compositor postbox
 * @param area -- work area from DeodhaiMaximizeWorkArea
 * @param animate -- draw the scaling animation
 * @return true when the change was started
 */
bool DeodhaiMaximizeToggle(Window* win, int postbox, const Rect* area, bool animate);

/**
 * @brief DeodhaiMaximizeResizeDone -- the client answered the resize
 * request: record the maximize state the request was for
 * @param win -- window whose buffer was replaced
 */
void DeodhaiMaximizeResizeDone(Window* win);

/**
 * @brief DeodhaiMaximizeAnimWindow -- the window being animated, it is
 * left out of the normal compose pass while this returns it
 * @return window, or NULL when no animation runs
 */
Window* DeodhaiMaximizeAnimWindow();

/**
 * @brief DeodhaiMaximizeStep -- advance the animation for this frame
 * @param now -- current time in milliseconds
 * @param cur -- receives the rectangle to draw the window in
 * @param dirty -- receives the screen area to repaint: last frame's
 * rectangle joined with this frame's
 * @return true while the animation runs, false on the frame it ends
 * (dirty then holds the last rectangle drawn)
 */
bool DeodhaiMaximizeStep(uint64_t now, Rect* cur, Rect* dirty);

/**
 * @brief DeodhaiMaximizeForget -- drop the animation of a window that
 * is being closed
 * @param win -- window being closed
 */
void DeodhaiMaximizeForget(Window* win);

#endif
