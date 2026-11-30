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

#ifndef __AU_VIDEO_H__
#define __AU_VIDEO_H__

#include <stdint.h>

/*
 * /dev/video0../dev/video3 -- USB Video Class cameras.
 *
 *   1. AU_VIDEO_IOCODE_GET_INFO, then AU_VIDEO_IOCODE_GET_MODE for each
 *      mode (a format and frame size the camera offers).
 *   2. AU_VIDEO_IOCODE_START with a mode: the camera negotiates it and
 *      starts sending; max_frame_bytes says how big a frame can get.
 *   3. read() with a buffer of sizeof(AuVideoFrame) + max_frame_bytes
 *      returns the next complete frame: an AuVideoFrame header followed by
 *      the frame data (a JPEG image for MJPEG, packed pixels for YUYV).
 *      It waits for up to a second and returns 0 if no frame came.
 *   4. AU_VIDEO_IOCODE_STOP, or close.
 *
 * Frames are assembled straight into the reader's buffer while read()
 * runs; frames that arrive while nobody reads are dropped.
 */
#define AU_VIDEO_DEVICE "/dev/video0"
#define AU_VIDEO_MAX_DEVICES 4

/* ioctls */
#define AU_VIDEO_IOCODE_GET_INFO 0x5601 /* AuVideoInfo */
#define AU_VIDEO_IOCODE_GET_MODE 0x5602 /* AuVideoMode, index filled in */
#define AU_VIDEO_IOCODE_START	 0x5603 /* AuVideoStart */
#define AU_VIDEO_IOCODE_STOP	 0x5604 /* no argument */

#define AU_VIDEO_FOURCC(a, b, c, d) \
	((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define AU_VIDEO_FMT_MJPEG AU_VIDEO_FOURCC('M', 'J', 'P', 'G')
#define AU_VIDEO_FMT_YUYV  AU_VIDEO_FOURCC('Y', 'U', 'Y', 'V') /* 4:2:2, Y0 U Y1 V */
#define AU_VIDEO_FMT_NV12  AU_VIDEO_FOURCC('N', 'V', '1', '2') /* 4:2:0, Y plane then UV */
#define AU_VIDEO_FMT_H264  AU_VIDEO_FOURCC('H', '2', '6', '4')
#define AU_VIDEO_FMT_OTHER 0

#define AU_VIDEO_XFER_ISOC 0
#define AU_VIDEO_XFER_BULK 1

typedef struct _au_video_info_ {
	char name[32];		/* product string, or "USB camera" */
	uint16_t vendor;
	uint16_t product;
	uint32_t modes;		/* AU_VIDEO_IOCODE_GET_MODE indices 0..modes-1 */
	uint32_t streaming; /* 1 between START and STOP */
	uint32_t transfer;	/* AU_VIDEO_XFER_* */
} AuVideoInfo;

typedef struct _au_video_mode_ {
	uint32_t index;			  /* in */
	uint32_t fourcc;		  /* AU_VIDEO_FMT_* */
	uint16_t width;
	uint16_t height;
	uint32_t interval;		  /* default frame interval, 100 ns units */
	uint32_t min_interval;	  /* fastest frame interval the mode offers */
	uint32_t max_frame_bytes; /* from the frame descriptor */
} AuVideoMode;

typedef struct _au_video_start_ {
	uint32_t mode;			  /* in: mode index */
	uint32_t interval;		  /* in: frame interval, 0 = the mode's default; out: negotiated */
	uint32_t max_frame_bytes; /* out: largest frame read() can return */
	uint32_t payload_bytes;	  /* out: bytes per USB transfer the camera asked for */
} AuVideoStart;

/* AuVideoFrame.flags */
#define AU_VIDEO_FRAME_ERROR	 (1u << 0) /* the camera flagged an error, or data was lost */
#define AU_VIDEO_FRAME_TRUNCATED (1u << 1) /* larger than the read() buffer */

/* read() returns this, then 'bytes' bytes of frame data */
typedef struct _au_video_frame_ {
	uint32_t bytes;
	uint32_t flags;
	uint32_t sequence; /* frames seen since START, including dropped ones */
	uint32_t time_ms;  /* kernel time the frame completed */
} AuVideoFrame;

#endif
