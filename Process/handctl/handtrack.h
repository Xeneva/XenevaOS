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

#ifndef __HANDTRACK_H__
#define __HANDTRACK_H__

#include <stdint.h>
#include "netra.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Hand tracking: palm detection and 21 hand landmarks, the pipeline of
 * MediaPipe's hand landmarker, on the Netra engine.
 *
 * While no hand is tracked, the palm detector looks at the whole frame;
 * its best palm gives a rotated square around the hand. The landmark model
 * reads that square, and its landmarks give the square for the next frame,
 * so the detector only runs again when the hand is lost.
 *
 * Images are 32 bit pixels, 0xAARRGGBB (a ChCanvas / ChJpegDecode frame).
 * Landmark coordinates are image pixels; z is relative depth (wrist = 0,
 * smaller = closer to the camera), in the same scale as x.
 */

#define HT_LANDMARKS 21

/* landmark indices (MediaPipe hand topology) */
#define HT_WRIST	  0
#define HT_THUMB_CMC  1
#define HT_THUMB_MCP  2
#define HT_THUMB_IP	  3
#define HT_THUMB_TIP  4
#define HT_INDEX_MCP  5
#define HT_INDEX_PIP  6
#define HT_INDEX_DIP  7
#define HT_INDEX_TIP  8
#define HT_MIDDLE_MCP 9
#define HT_MIDDLE_PIP 10
#define HT_MIDDLE_DIP 11
#define HT_MIDDLE_TIP 12
#define HT_RING_MCP	  13
#define HT_RING_PIP	  14
#define HT_RING_DIP	  15
#define HT_RING_TIP	  16
#define HT_PINKY_MCP  17
#define HT_PINKY_PIP  18
#define HT_PINKY_DIP  19
#define HT_PINKY_TIP  20

typedef struct {
	float x, y, z;
} HtPoint;

/* a rotated rectangle: centre, size, rotation (radians) in image pixels */
typedef struct {
	float cx, cy, w, h, rot;
} HtRect;

typedef struct {
	int present;		/* a hand is tracked in this frame */
	int detected;		/* the palm detector ran for this frame */
	float score;		/* hand presence, 0..1 */
	float handedness;	/* model's right hand score, 0..1 */
	HtPoint lm[HT_LANDMARKS];
	HtRect roi;			/* the square the landmarks were read from */
} HtResult;

typedef struct ht_tracker HtTracker;

/*
 * HtCreate -- a tracker on the palm detector (192x192 input) and the
 * landmark model (224x224 input); NULL if the networks do not fit
 */
HtTracker* HtCreate(NetraNet* palm, NetraNet* landmarks);
void HtDestroy(HtTracker* t);

/* HtProcess -- track the hand in one frame; 0, or -1 on an engine error */
int HtProcess(HtTracker* t, const uint32_t* image, int width, int height, int stride,
			  HtResult* out);

/* HtReset -- forget the hand: the next frame runs the detector */
void HtReset(HtTracker* t);

#ifdef __cplusplus
}
#endif

#endif
