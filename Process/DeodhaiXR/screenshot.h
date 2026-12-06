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
 * screenshot.h -- the composed frame for a client (Process/Screenshot).
 *
 * DEODHAI_MESSAGE_SCREENSHOT asks for the frame as it is on screen: the
 * compose canvas after this frame's pass, the same pixels in 2D and in the
 * 3D space (the GPU renders into that canvas too), without the cursor.
 * They go into a new shared memory segment; the reply carries its key and
 * size:
 *
 *   DEODHAI_REPLY_SCREENSHOT  dword = key (0: none), dword2 = width,
 *                             dword3 = height (32-bit XRGB, pitch = width)
 *
 * The segment lives while it is mapped. DeodhaiXR keeps its own mapping
 * until the client says DEODHAI_MESSAGE_SCREENSHOT_DONE (dword = key), so
 * the client can attach in between. One capture is held at a time: a new
 * request drops the one a client never acknowledged.
 */

#ifndef __DEODHAI_SCREENSHOT_H__
#define __DEODHAI_SCREENSHOT_H__

#include <stdint.h>
#include <chitralekha.h>
#include <sys/_keipcpostbox.h>
#include "cursor.h"

/*
 * DeodhaiScreenshotRequest -- copy the frame for a client and reply
 * @param canv -- the compose canvas (this frame composed)
 * @param cur -- the cursor drawn into it (its saved backdrop is put back)
 * @param postbox_fd -- DeodhaiXR's postbox
 * @param req -- the request (from_id: who to answer)
 */
extern void DeodhaiScreenshotRequest(ChCanvas* canv, Cursor* cur, int postbox_fd, PostEvent* req);

/*
 * DeodhaiScreenshotDone -- the client has the frame mapped: drop ours
 * @param key -- the segment's key from the reply
 */
extern void DeodhaiScreenshotDone(uint32_t key);

#endif
