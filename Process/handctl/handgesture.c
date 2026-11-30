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

#include "handgesture.h"
#include <math.h>
#include <string.h>

/* pinch thresholds, fraction of the hand size, with hysteresis */
#define PINCH_ON  0.30f
#define PINCH_OFF 0.45f
/* a finger is out when its tip is this much further from the wrist than
 * its middle joint */
#define EXTENDED  1.15f
/* a pinch needs the finger reaching out: its tip this much further from
 * the wrist than its knuckle (a thumb resting on a folded finger is not a
 * pinch) */
#define REACH 1.25f
/* frames a new pose must hold */
#define DEBOUNCE 2
/* the part of the camera view that spans the screen (mirrored x, y) */
#define BOX_X0 0.15f
#define BOX_X1 0.85f
#define BOX_Y0 0.10f
#define BOX_Y1 0.70f
/* hand travel, fraction of the view height, per scroll step */
#define SCROLL_STEP 0.04f
/* one euro filter: minimum cutoff (Hz), speed coefficient, derivative cutoff */
#define OE_MINCUT 1.2f
#define OE_BETA	  6.0f
#define OE_DCUT	  1.0f

#define PI_F 3.14159265358979f

static float dist(const HtPoint* a, const HtPoint* b) {
	float dx = a->x - b->x, dy = a->y - b->y;
	return sqrtf(dx * dx + dy * dy);
}

static int extended(const HtPoint* lm, int pip, int tip) {
	return dist(&lm[tip], &lm[HT_WRIST]) > EXTENDED * dist(&lm[pip], &lm[HT_WRIST]);
}

static float oe_alpha(float cutoff, float dt) {
	float tau = 1.f / (2.f * PI_F * cutoff);
	return 1.f / (1.f + tau / dt);
}

/* One Euro filter: smooth when the hand is still, little lag when it moves */
static float oe_step(float* prev, float* dprev, float x, float dt) {
	float d = (x - *prev) / dt;
	float ad = oe_alpha(OE_DCUT, dt);
	*dprev = *dprev + ad * (d - *dprev);
	float cutoff = OE_MINCUT + OE_BETA * fabsf(*dprev);
	float a = oe_alpha(cutoff, dt);
	*prev = *prev + a * (x - *prev);
	return *prev;
}

void HgInit(HgState* s) {
	memset(s, 0, sizeof(HgState));
}

const char* HgPoseName(int pose) {
	switch (pose) {
	case HG_POSE_POINT:
		return "point";
	case HG_POSE_PINCH:
		return "pinch";
	case HG_POSE_RPINCH:
		return "right-pinch";
	case HG_POSE_SCROLL:
		return "scroll";
	case HG_POSE_FIST:
		return "fist";
	default:
		return "none";
	}
}

static float clamp01(float v) {
	return v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
}

void HgUpdate(HgState* s, const HtResult* r, int width, int height, double t, HgOutput* out) {
	memset(out, 0, sizeof(HgOutput));
	if (!r->present) {
		s->pose = s->candidate = HG_POSE_NONE;
		s->candidate_n = 0;
		s->filtered = 0;
		out->pose = HG_POSE_NONE;
		return;
	}
	const HtPoint* lm = r->lm;
	float size = dist(&lm[HT_WRIST], &lm[HT_MIDDLE_MCP]);
	if (size < 1.f)
		size = 1.f;
	out->pinch = dist(&lm[HT_THUMB_TIP], &lm[HT_INDEX_TIP]) / size;
	out->pinch_r = dist(&lm[HT_THUMB_TIP], &lm[HT_MIDDLE_TIP]) / size;

	int index_reach = dist(&lm[HT_INDEX_TIP], &lm[HT_WRIST]) > REACH * dist(&lm[HT_INDEX_MCP], &lm[HT_WRIST]);
	int middle_reach =
		dist(&lm[HT_MIDDLE_TIP], &lm[HT_WRIST]) > REACH * dist(&lm[HT_MIDDLE_MCP], &lm[HT_WRIST]);
	int index = extended(lm, HT_INDEX_PIP, HT_INDEX_TIP);
	int middle = extended(lm, HT_MIDDLE_PIP, HT_MIDDLE_TIP);
	int ring = extended(lm, HT_RING_PIP, HT_RING_TIP);
	int pinky = extended(lm, HT_PINKY_PIP, HT_PINKY_TIP);

	/* the pose this frame; a held pinch stays until it opens past PINCH_OFF */
	int pose;
	if (((s->pose == HG_POSE_PINCH && out->pinch < PINCH_OFF) || out->pinch < PINCH_ON) &&
		index_reach)
		pose = HG_POSE_PINCH;
	else if (((s->pose == HG_POSE_RPINCH && out->pinch_r < PINCH_OFF) || out->pinch_r < PINCH_ON) &&
			 middle_reach)
		pose = HG_POSE_RPINCH;
	else if (!index && !middle && !ring && !pinky)
		pose = HG_POSE_FIST;
	else if (index && middle && !ring && !pinky)
		pose = HG_POSE_SCROLL;
	else
		pose = HG_POSE_POINT;

	if (pose == s->candidate)
		s->candidate_n++;
	else {
		s->candidate = pose;
		s->candidate_n = 1;
	}
	if (s->candidate_n >= DEBOUNCE || s->pose == HG_POSE_NONE) {
		if (pose == HG_POSE_SCROLL && s->pose != HG_POSE_SCROLL)
			s->scroll_ref = (lm[HT_INDEX_MCP].y + lm[HT_MIDDLE_MCP].y) * 0.5f / height;
		s->pose = pose;
	}
	out->pose = s->pose;

	/* cursor: the index and middle knuckles, mirrored, the box stretched
	 * over the screen, then filtered */
	float u = 1.f - (lm[HT_INDEX_MCP].x + lm[HT_MIDDLE_MCP].x) * 0.5f / width;
	float v = (lm[HT_INDEX_MCP].y + lm[HT_MIDDLE_MCP].y) * 0.5f / height;
	float x = clamp01((u - BOX_X0) / (BOX_X1 - BOX_X0));
	float y = clamp01((v - BOX_Y0) / (BOX_Y1 - BOX_Y0));
	if (!s->filtered) {
		s->fx = x;
		s->fy = y;
		s->dx = s->dy = 0.f;
		s->filtered = 1;
	} else {
		float dt = (float)(t - s->last_t);
		if (dt < 1e-3f)
			dt = 1e-3f;
		oe_step(&s->fx, &s->dx, x, dt);
		oe_step(&s->fy, &s->dy, y, dt);
	}
	s->last_t = t;

	switch (s->pose) {
	case HG_POSE_POINT:
	case HG_POSE_PINCH:
	case HG_POSE_RPINCH:
		out->move = 1;
		out->x = s->fx;
		out->y = s->fy;
		s->last_x = s->fx;
		s->last_y = s->fy;
		break;
	case HG_POSE_SCROLL: {
		/* the cursor stays; vertical hand travel turns into steps */
		out->x = s->last_x;
		out->y = s->last_y;
		float d = s->scroll_ref - v;
		while (d > SCROLL_STEP) {
			out->scroll++;
			s->scroll_ref -= SCROLL_STEP;
			d -= SCROLL_STEP;
		}
		while (d < -SCROLL_STEP) {
			out->scroll--;
			s->scroll_ref += SCROLL_STEP;
			d += SCROLL_STEP;
		}
		break;
	}
	default:
		out->x = s->last_x;
		out->y = s->last_y;
		break;
	}
	if (s->pose == HG_POSE_PINCH)
		out->buttons |= HG_BTN_LEFT;
	if (s->pose == HG_POSE_RPINCH)
		out->buttons |= HG_BTN_RIGHT;
}
