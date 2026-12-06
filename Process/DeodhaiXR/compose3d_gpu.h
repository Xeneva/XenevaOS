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

#ifndef __DEO_COMPOSE3D_GPU_H__
#define __DEO_COMPOSE3D_GPU_H__

/*
 * The 3D desktop's windows on the GPU's 3D core, through OpenGL ES
 * (Libs/GLES) drawing straight into the screen canvas.
 *
 * compose3d.cpp keeps everything else -- poses, regions, the panorama, the
 * HUD, tears, paper and ash -- and asks this module to draw a window's
 * plane into one region. A window it declines (no 3D core, a tear, the
 * module turned off after failures) is drawn by compose3d's own CPU
 * mapper, which is always there.
 *
 * Order matters: the GPU's drawing queues until Deo3DGpuFlush, so the CPU
 * must call it before it draws over anything the GPU may have drawn.
 */

#include <stdint.h>
#include <chitralekha.h>
#include "deodxr.h"

/* a window's plane in camera space (x right, y down, z ahead) */
typedef struct _deo3d_gpu_quad_ {
	const void* key;		/* the window: its texture is kept under it */
	uint32_t handle;		/* ... and its handle (a reused address is a new window) */
	const uint32_t* pixels; /* A8R8G8B8, pitch = width */
	int width, height;
	float corner[4][3];		/* top-left, top-right, bottom-left, bottom-right */
	float opacity;			/* 1: the pixels' own alpha only */
} Deo3DGpuQuad;

/* a frame starts: true when windows can go to the GPU this frame. f, cx, cy:
 * the camera's focal length and centre in pixels (cy with the shear) */
bool Deo3DGpuBegin(ChCanvas* canvas, float f, float cx, float cy);

/* the window's pixels changed (damage, a new size): its texture is
 * refreshed before it is drawn again */
void Deo3DGpuChanged(const void* key);

/* the window, clipped to 'clip' (screen pixels); false: draw it on the CPU */
bool Deo3DGpuDraw(const Deo3DGpuQuad* q, const Rect* clip);

/* everything queued is in the canvas */
void Deo3DGpuFlush();

/* the frame's GPU drawing is done (flushes) */
void Deo3DGpuEnd();

/* the window is gone or its buffer is about to go */
void Deo3DGpuForget(const void* key);

/* what draws the windows, for the log */
const char* Deo3DGpuRenderer();

#endif
