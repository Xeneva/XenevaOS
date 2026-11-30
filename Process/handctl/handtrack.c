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

#include "handtrack.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

/*
 * The pipeline and its constants are those of MediaPipe's hand landmarker
 * graphs (palm detection, detection to ROI, landmarks to ROI):
 *
 *   palm detector  192x192, inputs 0..1, SSD anchors on strides 8,16,16,16,
 *                  scores through a sigmoid, weighted non maximum suppression
 *                  (IoU 0.3)
 *   palm -> ROI    rotation from keypoint 0 (wrist) to 2 (middle finger
 *                  base) turned to point up; shifted half a palm towards the
 *                  fingers; square on the long side; scaled 2.6
 *   landmarks      224x224 crop of the ROI, inputs 0..1; 21 points
 *   landmarks ->   rotation from the wrist to the middle finger base; box
 *   next ROI       of the palm and finger base points in that orientation;
 *                  shifted 0.1 towards the fingers; square; scaled 2.0
 */

#define DET_SIZE  192
#define LM_SIZE	  224
#define DET_N	  2016
#define DET_COORD 18

#define DET_MIN_SCORE	0.5f
#define DET_NMS_IOU		0.3f
#define TRACK_MIN_SCORE 0.5f

#define PI_F 3.14159265358979f

struct ht_tracker {
	NetraNet* det;
	NetraNet* lm;
	float anchors[DET_N][2];
	int tracking;
	HtRect roi;
};

/* SSD anchors, fixed size: one centre per feature map cell, two anchors
 * per layer, layers of equal stride share their feature map */
static void make_anchors(HtTracker* t) {
	static const int strides[4] = {8, 16, 16, 16};
	int n = 0;
	for (int l = 0; l < 4;) {
		int s = strides[l], per = 0, k = l;
		while (k < 4 && strides[k] == s) {
			per += 2;
			k++;
		}
		int fm = (DET_SIZE + s - 1) / s;
		for (int y = 0; y < fm; y++)
			for (int x = 0; x < fm; x++)
				for (int a = 0; a < per && n < DET_N; a++, n++) {
					t->anchors[n][0] = (x + 0.5f) / fm;
					t->anchors[n][1] = (y + 0.5f) / fm;
				}
		l = k;
	}
}

HtTracker* HtCreate(NetraNet* palm, NetraNet* landmarks) {
	int s[4];
	float* in = NetraInput(palm, 0, s);
	if (!in || s[1] != DET_SIZE || s[2] != DET_SIZE || s[3] != 3 || NetraOutputCount(palm) < 2)
		return NULL;
	in = NetraInput(landmarks, 0, s);
	if (!in || s[1] != LM_SIZE || s[2] != LM_SIZE || s[3] != 3 || NetraOutputCount(landmarks) < 3)
		return NULL;
	HtTracker* t = (HtTracker*)calloc(1, sizeof(HtTracker));
	if (!t)
		return NULL;
	t->det = palm;
	t->lm = landmarks;
	make_anchors(t);
	return t;
}

void HtDestroy(HtTracker* t) {
	free(t);
}

void HtReset(HtTracker* t) {
	t->tracking = 0;
}

static float norm_angle(float a) {
	while (a > PI_F)
		a -= 2.f * PI_F;
	while (a < -PI_F)
		a += 2.f * PI_F;
	return a;
}

/* rotation that turns the direction p0 -> p1 to point up */
static float rotation_of(float x0, float y0, float x1, float y1) {
	return norm_angle(0.5f * PI_F - atan2f(-(y1 - y0), x1 - x0));
}

/* shift in the rectangle's own frame, then square on the long side, then
 * scale (MediaPipe RectTransformationCalculator) */
static void rect_transform(HtRect* r, float shift_y, float scale) {
	float c = cosf(r->rot), s = sinf(r->rot);
	r->cx += -r->h * shift_y * s;
	r->cy += r->h * shift_y * c;
	float side = r->w > r->h ? r->w : r->h;
	r->w = side * scale;
	r->h = side * scale;
}

/* bilinear sample of one pixel, black outside the image */
static void sample(const uint32_t* img, int w, int h, int stride, float x, float y, float* rgb) {
	x -= 0.5f;
	y -= 0.5f;
	int x0 = (int)floorf(x), y0 = (int)floorf(y);
	float fx = x - x0, fy = y - y0;
	float acc[3] = {0, 0, 0};
	for (int k = 0; k < 4; k++) {
		int xx = x0 + (k & 1), yy = y0 + (k >> 1);
		if (xx < 0 || yy < 0 || xx >= w || yy >= h)
			continue;
		float wgt = ((k & 1) ? fx : 1.f - fx) * ((k >> 1) ? fy : 1.f - fy);
		uint32_t p = img[(size_t)yy * stride + xx];
		acc[0] += wgt * ((p >> 16) & 0xFF);
		acc[1] += wgt * ((p >> 8) & 0xFF);
		acc[2] += wgt * (p & 0xFF);
	}
	rgb[0] = acc[0] * (1.f / 255.f);
	rgb[1] = acc[1] * (1.f / 255.f);
	rgb[2] = acc[2] * (1.f / 255.f);
}

/* ------------------------------------------------------------------
 * palm detection
 * ------------------------------------------------------------------ */

typedef struct {
	float score;
	float x, y, w, h; /* centre and size, letterbox square units 0..1 */
	float kp[7][2];
} palm_t;

static float iou(const palm_t* a, const palm_t* b) {
	float ax0 = a->x - a->w / 2, ax1 = a->x + a->w / 2, ay0 = a->y - a->h / 2, ay1 = a->y + a->h / 2;
	float bx0 = b->x - b->w / 2, bx1 = b->x + b->w / 2, by0 = b->y - b->h / 2, by1 = b->y + b->h / 2;
	float ix = (ax1 < bx1 ? ax1 : bx1) - (ax0 > bx0 ? ax0 : bx0);
	float iy = (ay1 < by1 ? ay1 : by1) - (ay0 > by0 ? ay0 : by0);
	if (ix <= 0 || iy <= 0)
		return 0.f;
	float inter = ix * iy;
	return inter / (a->w * a->h + b->w * b->h - inter);
}

static void decode_palm(HtTracker* t, int i, const float* raw, float score, palm_t* p) {
	const float* r = raw + (size_t)i * DET_COORD;
	float ax = t->anchors[i][0], ay = t->anchors[i][1];
	p->score = score;
	p->x = r[0] / DET_SIZE + ax;
	p->y = r[1] / DET_SIZE + ay;
	p->w = r[2] / DET_SIZE;
	p->h = r[3] / DET_SIZE;
	for (int k = 0; k < 7; k++) {
		p->kp[k][0] = r[4 + 2 * k] / DET_SIZE + ax;
		p->kp[k][1] = r[5 + 2 * k] / DET_SIZE + ay;
	}
}

/* the best palm, averaged with the detections that overlap it */
static int detect_palm(HtTracker* t, const uint32_t* img, int w, int h, int stride, HtRect* roi) {
	int S = w > h ? w : h;
	float offx = (S - w) * 0.5f, offy = (S - h) * 0.5f;
	float scale = (float)S / DET_SIZE;
	float* in = NetraInput(t->det, 0, NULL);
	for (int v = 0; v < DET_SIZE; v++)
		for (int u = 0; u < DET_SIZE; u++)
			sample(img, w, h, stride, (u + 0.5f) * scale - offx, (v + 0.5f) * scale - offy,
				   in + ((size_t)v * DET_SIZE + u) * 3);
	if (NetraRun(t->det) != 0)
		return -1;

	int s0[4], s1[4];
	const float* a = NetraOutput(t->det, 0, s0);
	const float* b = NetraOutput(t->det, 1, s1);
	/* the box tensor is the one with 18 values per anchor */
	const float* boxes = s0[3] == DET_COORD ? a : b;
	const float* scores = s0[3] == DET_COORD ? b : a;

	int best = -1;
	float best_score = DET_MIN_SCORE;
	for (int i = 0; i < DET_N; i++) {
		float r = scores[i];
		r = r < -100.f ? -100.f : (r > 100.f ? 100.f : r);
		float sc = 1.f / (1.f + expf(-r));
		if (sc > best_score) {
			best_score = sc;
			best = i;
		}
	}
	if (best < 0)
		return 0;
	palm_t top, acc;
	decode_palm(t, best, boxes, best_score, &top);
	memset(&acc, 0, sizeof(acc));
	float total = 0.f;
	for (int i = 0; i < DET_N; i++) {
		float r = scores[i];
		r = r < -100.f ? -100.f : (r > 100.f ? 100.f : r);
		float sc = 1.f / (1.f + expf(-r));
		if (sc < DET_MIN_SCORE)
			continue;
		palm_t p;
		decode_palm(t, i, boxes, sc, &p);
		if (iou(&top, &p) < DET_NMS_IOU)
			continue;
		total += sc;
		acc.x += sc * p.x;
		acc.y += sc * p.y;
		acc.w += sc * p.w;
		acc.h += sc * p.h;
		for (int k = 0; k < 7; k++) {
			acc.kp[k][0] += sc * p.kp[k][0];
			acc.kp[k][1] += sc * p.kp[k][1];
		}
	}

	/* letterbox square units -> image pixels */
	float cx = acc.x / total * S - offx, cy = acc.y / total * S - offy;
	float k0x = acc.kp[0][0] / total * S - offx, k0y = acc.kp[0][1] / total * S - offy;
	float k2x = acc.kp[2][0] / total * S - offx, k2y = acc.kp[2][1] / total * S - offy;
	roi->cx = cx;
	roi->cy = cy;
	roi->w = acc.w / total * S;
	roi->h = acc.h / total * S;
	roi->rot = rotation_of(k0x, k0y, k2x, k2y);
	rect_transform(roi, -0.5f, 2.6f);
	return 1;
}

/* ------------------------------------------------------------------
 * landmarks
 * ------------------------------------------------------------------ */

/* crop pixel (u, v) of the ROI square -> image pixel */
static void roi_to_image(const HtRect* r, float u, float v, float* x, float* y) {
	float du = u / LM_SIZE - 0.5f, dv = v / LM_SIZE - 0.5f;
	float c = cosf(r->rot), s = sinf(r->rot);
	*x = r->cx + du * r->w * c - dv * r->h * s;
	*y = r->cy + du * r->w * s + dv * r->h * c;
}

static int run_landmarks(HtTracker* t, const uint32_t* img, int w, int h, int stride, HtResult* out) {
	const HtRect* r = &t->roi;
	float* in = NetraInput(t->lm, 0, NULL);
	float c = cosf(r->rot), s = sinf(r->rot);
	for (int v = 0; v < LM_SIZE; v++) {
		float dv = (v + 0.5f) / LM_SIZE - 0.5f;
		for (int u = 0; u < LM_SIZE; u++) {
			float du = (u + 0.5f) / LM_SIZE - 0.5f;
			float x = r->cx + du * r->w * c - dv * r->h * s;
			float y = r->cy + du * r->w * s + dv * r->h * c;
			sample(img, w, h, stride, x, y, in + ((size_t)v * LM_SIZE + u) * 3);
		}
	}
	if (NetraRun(t->lm) != 0)
		return -1;
	const float* pts = NetraOutput(t->lm, 0, NULL);
	out->score = NetraOutput(t->lm, 1, NULL)[0];
	out->handedness = NetraOutput(t->lm, 2, NULL)[0];
	for (int k = 0; k < HT_LANDMARKS; k++) {
		roi_to_image(r, pts[3 * k], pts[3 * k + 1], &out->lm[k].x, &out->lm[k].y);
		out->lm[k].z = pts[3 * k + 2] / LM_SIZE * r->w;
	}
	out->roi = *r;
	return 0;
}

/* the square for the next frame, from this frame's landmarks */
static void roi_from_landmarks(const HtPoint* lm, HtRect* r) {
	static const int idx[] = {0, 1, 2, 3, 5, 6, 9, 10, 13, 14, 17, 18};
	const int n = (int)(sizeof(idx) / sizeof(idx[0]));
	float rot = rotation_of(lm[HT_WRIST].x, lm[HT_WRIST].y, lm[HT_MIDDLE_MCP].x, lm[HT_MIDDLE_MCP].y);
	float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f;
	for (int i = 0; i < n; i++) {
		const HtPoint* p = &lm[idx[i]];
		minx = p->x < minx ? p->x : minx;
		maxx = p->x > maxx ? p->x : maxx;
		miny = p->y < miny ? p->y : miny;
		maxy = p->y > maxy ? p->y : maxy;
	}
	float acx = (minx + maxx) * 0.5f, acy = (miny + maxy) * 0.5f;
	float c = cosf(-rot), s = sinf(-rot);
	float pminx = 1e9f, pmaxx = -1e9f, pminy = 1e9f, pmaxy = -1e9f;
	for (int i = 0; i < n; i++) {
		float ox = lm[idx[i]].x - acx, oy = lm[idx[i]].y - acy;
		float px = ox * c - oy * s, py = ox * s + oy * c;
		pminx = px < pminx ? px : pminx;
		pmaxx = px > pmaxx ? px : pmaxx;
		pminy = py < pminy ? py : pminy;
		pmaxy = py > pmaxy ? py : pmaxy;
	}
	float pcx = (pminx + pmaxx) * 0.5f, pcy = (pminy + pmaxy) * 0.5f;
	float cr = cosf(rot), sr = sinf(rot);
	r->cx = pcx * cr - pcy * sr + acx;
	r->cy = pcx * sr + pcy * cr + acy;
	r->w = pmaxx - pminx;
	r->h = pmaxy - pminy;
	r->rot = rot;
	rect_transform(r, -0.1f, 2.0f);
}

int HtProcess(HtTracker* t, const uint32_t* image, int width, int height, int stride,
			  HtResult* out) {
	memset(out, 0, sizeof(HtResult));
	if (!t->tracking) {
		int r = detect_palm(t, image, width, height, stride, &t->roi);
		out->detected = 1;
		if (r < 0)
			return -1;
		if (r == 0)
			return 0;
	}
	if (run_landmarks(t, image, width, height, stride, out) != 0)
		return -1;
	if (out->score < TRACK_MIN_SCORE) {
		t->tracking = 0;
		return 0;
	}
	out->present = 1;
	roi_from_landmarks(out->lm, &t->roi);
	/* a square smaller than a few pixels or off the image: start over */
	t->tracking = t->roi.w > 16.f && t->roi.cx > -t->roi.w && t->roi.cy > -t->roi.h &&
				  t->roi.cx < width + t->roi.w && t->roi.cy < height + t->roi.h;
	return 0;
}
