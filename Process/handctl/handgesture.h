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

#ifndef __HANDGESTURE_H__
#define __HANDGESTURE_H__

#include <stdint.h>
#include "handtrack.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Hand gestures to pointer actions.
 *
 *   move        the knuckles of the index and middle finger steer the
 *               cursor (they stay put while the fingers pinch, so a click
 *               does not move it); the camera image is mirrored, and the
 *               middle of the view spans the whole screen
 *   left button thumb tip on the index tip: held while pinched, so a short
 *               pinch is a click and a held one drags
 *   right button thumb tip on the middle finger tip
 *   scroll      index and middle finger out, ring and little finger in:
 *               move the hand up or down
 *   pause       a fist: the cursor stays where it is (reposition the hand)
 *
 * Pinches are measured against the size of the hand (wrist to middle
 * finger base) with hysteresis, and every pose must hold for two frames.
 */

#define HG_POSE_NONE   0 /* no hand */
#define HG_POSE_POINT  1 /* moving the cursor */
#define HG_POSE_PINCH  2 /* left button down */
#define HG_POSE_RPINCH 3 /* right button down */
#define HG_POSE_SCROLL 4
#define HG_POSE_FIST   5

#define HG_BTN_LEFT	 0x01
#define HG_BTN_RIGHT 0x02

typedef struct {
	int pose;
	int move;		/* x, y are a new cursor position */
	float x, y;		/* 0..1 of the screen */
	uint8_t buttons;
	int scroll;		/* steps this frame: > 0 up, < 0 down */
	float pinch;	/* thumb-index distance / hand size, for tuning */
	float pinch_r;	/* thumb-middle */
} HgOutput;

typedef struct {
	/* one euro filters, x and y */
	float fx, fy, dx, dy;
	int filtered;
	double last_t;
	int pose;		/* current, after debouncing */
	int candidate;	/* pose seen last frame */
	int candidate_n;
	float scroll_ref;
	float last_x, last_y;
} HgState;

void HgInit(HgState* s);

/*
 * HgUpdate -- one frame
 * @param r -- the tracker's result
 * @param width, height -- camera frame size
 * @param t -- time of the frame, seconds
 */
void HgUpdate(HgState* s, const HtResult* r, int width, int height, double t, HgOutput* out);

const char* HgPoseName(int pose);

#ifdef __cplusplus
}
#endif

#endif
