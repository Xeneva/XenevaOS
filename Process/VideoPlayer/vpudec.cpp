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

#include "vpudec.h"
#include <string.h>
#include <_xeneva.h>
#include <sys/_kefile.h>

#define STREAM_BUFFER (4u << 20) /* the largest access unit taken */

VpuDecoder::VpuDecoder() {
	fd = -1;
	stream = NULL;
	stream_handle = 0;
	stream_bytes = 0;
	nbuf = 0;
	frame_bytes = 0;
	mb_width = mb_height = 0;
	failed = 0;
	memset(frame, 0, sizeof(frame));
	memset(frame_handle, 0, sizeof(frame_handle));
}

static bool vpu_alloc(int fd, uint64_t bytes, uint8_t** va, uint32_t* handle) {
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.ulong_1 = bytes;
	if (_KeFileIoControl(fd, VPU_IOC_ALLOC, &io) != 0)
		return false;
	*va = (uint8_t*)io.ulong_2;
	*handle = io.uint_2;
	return true;
}

static void vpu_free(int fd, uint32_t handle) {
	if (!handle)
		return;
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.uint_1 = handle;
	_KeFileIoControl(fd, VPU_IOC_FREE, &io);
}

void VpuDecoder::free_all() {
	for (int i = 0; i < nbuf; i++)
		vpu_free(fd, frame_handle[i]);
	nbuf = 0;
	vpu_free(fd, stream_handle);
	stream_handle = 0;
	stream = NULL;
}

bool VpuDecoder::alloc_frames(const H264Sps* s) {
	for (int i = 0; i < nbuf; i++)
		vpu_free(fd, frame_handle[i]);
	nbuf = 0;
	mb_width = s->mb_width;
	mb_height = s->mb_height;
	frame_bytes = VPU_H264_FRAME_BYTES(mb_width, mb_height);
	int want = hs.buffers_needed();
	for (int i = 0; i < want; i++) {
		if (!vpu_alloc(fd, frame_bytes, &frame[i], &frame_handle[i]))
			break;
		nbuf++;
	}
	hs.set_buffers(nbuf);
	return nbuf >= 3;
}

bool VpuDecoder::open(const uint8_t* const* sps, const int* sps_len, int nsps,
					  const uint8_t* const* pps, const int* pps_len, int npps, const char** why) {
	*why = "";
	fd = _KeOpenFile((char*)"/dev/vpu", FILE_OPEN_READ_ONLY);
	if (fd == -1) {
		*why = "no /dev/vpu";
		return false;
	}
	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	if (_KeFileIoControl(fd, VPU_IOC_INFO, &io) != 0 || !(io.uint_1 & VPU_CAP_H264)) {
		*why = "the G1 did not pass its self test";
		close();
		return false;
	}
	for (int i = 0; i < nsps; i++)
		hs.parameter_set(sps[i], (size_t)sps_len[i]);
	for (int i = 0; i < npps; i++)
		hs.parameter_set(pps[i], (size_t)pps_len[i]);
	if (!vpu_alloc(fd, STREAM_BUFFER, &stream, &stream_handle)) {
		*why = "no decoder memory for the stream";
		close();
		return false;
	}
	stream_bytes = STREAM_BUFFER;
	return true;
}

void VpuDecoder::close() {
	if (fd == -1)
		return;
	free_all();
	_KeCloseFile(fd);
	fd = -1;
}

bool VpuDecoder::decode(const uint8_t* sample, uint32_t bytes, uint64_t tag) {
	if (fd == -1)
		return false;
	/* parameter sets first, the slices into the stream buffer with start
	 * codes (the G1 parses those itself) */
	uint32_t used = 0;
	const uint8_t* first = NULL;
	uint32_t first_len = 0;
	for (uint32_t p = 0; p + 4 <= bytes;) {
		uint32_t len = ((uint32_t)sample[p] << 24) | ((uint32_t)sample[p + 1] << 16) |
					   ((uint32_t)sample[p + 2] << 8) | sample[p + 3];
		p += 4;
		if (len == 0 || len > bytes - p)
			break;
		const uint8_t* nal = sample + p;
		int type = nal[0] & 0x1F;
		if (type == 7 || type == 8) {
			hs.parameter_set(nal, len);
		} else if ((type == 1 || type == 5) && used + len + 4 <= stream_bytes) {
			if (!first) {
				first = nal;
				first_len = len;
			}
			stream[used++] = 0;
			stream[used++] = 0;
			stream[used++] = 0;
			stream[used++] = 1;
			memcpy(stream + used, (void*)nal, len);
			used += len;
		}
		p += len;
	}
	if (!first)
		return true; /* nothing to decode in this one */

	/* the sequence's frame buffers, once its size is known */
	const H264Sps* s = NULL;
	vpu_h264_frame_t f;
	int dpb_buf[VPU_H264_DPB], out = -1;
	const char* why;
	/* the first picture of a size finds no frame buffers (begin_picture
	 * sets the sequence up before it looks for one, and repeats nothing
	 * when called again): allocate them for that size and try once more */
	if (!hs.begin_picture(first, first_len, tag, &f, dpb_buf, &out, &why)) {
		/* the first picture tells the size: buffers, then once more */
		s = hs.active_sps();
		if (s && (s->mb_width != mb_width || s->mb_height != mb_height || !nbuf)) {
			if (!alloc_frames(s)) {
				_KePrint("[vidplr]: not enough decoder memory for %d frame buffers \r\n",
						 hs.buffers_needed());
				return false;
			}
			if (!hs.begin_picture(first, first_len, tag, &f, dpb_buf, &out, &why)) {
				_KePrint("[vidplr]: picture not decodable: %s \r\n", why);
				return false;
			}
		} else {
			_KePrint("[vidplr]: picture not decodable: %s \r\n", why);
			return false;
		}
	}
	f.stream = stream_handle;
	f.stream_offset = 0;
	f.stream_bytes = used;
	f.output = frame_handle[out];
	for (int i = 0; i < VPU_H264_DPB; i++)
		f.dpb[i].buffer = dpb_buf[i] >= 0 ? frame_handle[dpb_buf[i]] : 0;

	XEFileIOControl io;
	memset(&io, 0, sizeof(io));
	io.syscall_magic = AURORA_SYSCALL_MAGIC;
	io.ulong_1 = (uint64_t)&f;
	bool ok = _KeFileIoControl(fd, VPU_IOC_H264, &io) == 0;
	if (!ok) {
		failed++;
		if (failed <= 5)
			_KePrint("[vidplr]: G1 decode of picture %d failed, status %x \r\n", (int)tag,
					 (uint64_t)io.uint_2);
	}
	hs.end_picture(ok);
	return true;
}

void VpuDecoder::flush() {
	hs.flush();
}

bool VpuDecoder::next(VpuPicture* pic) {
	int b;
	uint64_t tag;
	if (!hs.next_output(&b, &tag))
		return false;
	hs.set_showing(b);
	const H264Sps* s = hs.active_sps();
	pic->y = frame[b];
	pic->stride = mb_width * 16;
	pic->uv = frame[b] + (size_t)mb_width * mb_height * 256;
	pic->crop_x = s ? (int)s->crop_left : 0;
	pic->crop_y = s ? (int)s->crop_top : 0;
	pic->width = mb_width * 16 - pic->crop_x - (s ? (int)s->crop_right : 0);
	pic->height = mb_height * 16 - pic->crop_y - (s ? (int)s->crop_bottom : 0);
	pic->tag = tag;
	return true;
}
