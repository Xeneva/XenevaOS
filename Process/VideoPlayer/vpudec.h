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

#ifndef __VPUDEC_H__
#define __VPUDEC_H__

/*
 * H.264 through the i.MX8M Plus G1 decoder (/dev/vpu): an MP4 sample (an
 * access unit, NAL units with 4 byte lengths) in, NV12 pictures out in
 * display order. h264stream.cpp does the stream bookkeeping, the driver
 * the pixels. The pictures live in the decoder's frame buffers, mapped
 * into this process: valid until the next decode.
 */

#include <stdint.h>
#include "h264stream.h"

struct VpuPicture {
	const uint8_t* y;  /* luma, rows of 'stride' bytes */
	const uint8_t* uv; /* interleaved chroma, half height */
	int stride;
	int crop_x, crop_y, width, height; /* the visible part */
	uint64_t tag;
};

class VpuDecoder {
public:
	VpuDecoder();
	/* /dev/vpu with a working H.264 decoder and the stream's parameter
	 * sets (the MP4's avcC); false: use something else (why says what) */
	bool open(const uint8_t* const* sps, const int* sps_len, int nsps, const uint8_t* const* pps,
			  const int* pps_len, int npps, const char** why);
	void close();
	/* one access unit; pictures that became ready come from next() */
	bool decode(const uint8_t* sample, uint32_t bytes, uint64_t tag);
	/* end of the stream: what is held comes out */
	void flush();
	bool next(VpuPicture* pic);
	int failures() const {
		return failed;
	}

private:
	int fd;
	H264Stream hs;
	uint8_t* stream;
	uint32_t stream_handle;
	uint32_t stream_bytes;
	int nbuf;
	uint8_t* frame[H264_MAX_BUFFERS];
	uint32_t frame_handle[H264_MAX_BUFFERS];
	uint32_t frame_bytes;
	int mb_width, mb_height;
	int failed;
	bool alloc_frames(const H264Sps* s);
	void free_all();
};

#endif
