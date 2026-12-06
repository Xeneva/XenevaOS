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

#include "screenshot.h"
#include <string.h>
#include <sys/mman.h>
#include <sys/_kefile.h>
#include <_xeneva.h>
#include "deodxr.h"
#include "window.h"
#include "_fastcpy.h"

/* the capture a client has not acknowledged yet (0: none) */
static uint16_t shotKey;

void DeodhaiScreenshotDone(uint32_t key) {
	if (!shotKey || key != shotKey)
		return;
	_KeUnmapSharedMem(shotKey);
	shotKey = 0;
}

void DeodhaiScreenshotRequest(ChCanvas* canv, Cursor* cur, int postbox_fd, PostEvent* req) {
	PostEvent r;
	memset(&r, 0, sizeof(PostEvent));
	r.type = DEODHAI_REPLY_SCREENSHOT;
	r.to_id = req->from_id;
	r.from_id = POSTBOX_ROOT_ID;

	DeodhaiScreenshotDone(shotKey); /* a capture nobody took */

	uint32_t w = canv ? canv->canvasWidth : 0, h = canv ? canv->canvasHeight : 0;
	size_t bytes = (size_t)w * h * sizeof(uint32_t);
	if (canv && canv->buffer && bytes) {
		uint16_t key = DeodhaiAllocShmKey();
		int id = _KeCreateSharedMem(key, bytes, 0);
		uint32_t* dst = id >= 0 ? (uint32_t*)_KeObtainSharedMem((uint16_t)id, NULL, 0) : NULL;
		if (dst) {
			_fastcpy(dst, canv->buffer, bytes);
			/* the frame without the pointer: its saved backdrop, the
			 * pixels CursorStoreBack took before drawing it */
			if (cur && cur->cursorBack) {
				for (int row = 0; row < 24; row++) {
					int y = cur->ypos + row;
					if (y < 0 || y >= (int)h)
						continue;
					for (int col = 0; col < 24; col++) {
						int x = cur->xpos + col;
						if (x < 0 || x >= (int)w)
							continue;
						dst[(size_t)y * w + x] = cur->cursorBack[row * 24 + col];
					}
				}
			}
			shotKey = key;
			r.dword = key;
			r.dword2 = w;
			r.dword3 = h;
		}
	}
	_KeFileIoControl(postbox_fd, POSTBOX_PUT_EVENT, &r);
}
