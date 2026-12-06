/**
* BSD 2-Clause License
*
* Copyright (c) 2023-2025, Manas Kamal Choudhury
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
 * lz4.cpp -- a compressed root file system: initrd.lz4 is an LZ4 frame
 * (the lz4 tool's format, with the content size in its header) holding
 * initrd.img. Reading half the bytes from a USB stick or SD card is the
 * slow part of booting; decoding them takes a second or two.
 *
 * Frame: magic 184D2204, FLG, BD, [content size 8], [dict id 4], HC,
 * then blocks: a 4 byte size (bit 31: stored, not compressed; 0: the
 * end), the data, [a 4 byte checksum]; after the end mark [a 4 byte
 * content checksum]. Several frames may follow one another. Checksums are
 * skipped. A block's matches may reach back into earlier blocks' output.
 */

#include "file.h"
#include "xnout.h"

#define LZ4_MAGIC 0x184D2204u

static uint32_t get32(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get64(const uint8_t* p) {
	return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

/* one block into out at *pos; matches may reach back to out[0] */
static bool lz4_block(const uint8_t* ip, uint64_t len, uint8_t* out, uint64_t* pos, uint64_t cap) {
	const uint8_t* iend = ip + len;
	uint64_t op = *pos;
	while (ip < iend) {
		uint8_t token = *ip++;
		uint64_t lit = token >> 4;
		if (lit == 15) {
			uint8_t b;
			do {
				if (ip >= iend)
					return false;
				b = *ip++;
				lit += b;
			} while (b == 255);
		}
		if (lit > (uint64_t)(iend - ip) || lit > cap - op)
			return false;
		for (uint64_t i = 0; i < lit; i++)
			out[op + i] = ip[i];
		op += lit;
		ip += lit;
		if (ip == iend)
			break; /* the last sequence: literals only */
		if (iend - ip < 2)
			return false;
		uint64_t off = (uint64_t)ip[0] | ((uint64_t)ip[1] << 8);
		ip += 2;
		if (off == 0 || off > op)
			return false;
		uint64_t mlen = token & 15;
		if (mlen == 15) {
			uint8_t b;
			do {
				if (ip >= iend)
					return false;
				b = *ip++;
				mlen += b;
			} while (b == 255);
		}
		mlen += 4;
		if (mlen > cap - op)
			return false;
		const uint8_t* m = out + op - off;
		uint8_t* d = out + op;
		if (off >= 8) {
			while (mlen >= 8) {
				uint64_t v;
				__builtin_memcpy(&v, m, 8);
				__builtin_memcpy(d, &v, 8);
				d += 8;
				m += 8;
				mlen -= 8;
				op += 8;
			}
		}
		while (mlen--) {
			*d++ = *m++;
			op++;
		}
	}
	*pos = op;
	return true;
}

/* the total content size the frames announce (0: not given) */
static uint64_t lz4_content_size(const uint8_t* src, uint64_t len) {
	if (len < 7 || get32(src) != LZ4_MAGIC)
		return 0;
	uint8_t flg = src[4];
	if ((flg >> 6) != 1 || !(flg & 0x08))
		return 0;
	return get64(src + 6);
}

XEFile* XELz4Inflate(XEFile* in) {
	const uint8_t* src = (const uint8_t*)in->kBuffer;
	uint64_t len = in->FileSize;
	uint64_t size = lz4_content_size(src, len);
	if (!size) {
		XEGuiPrint("initrd.lz4: no content size in the frame (lz4 --content-size) \n");
		return 0;
	}
	UINTN pages = (size + 0xFFF) / 0x1000;
	EFI_PHYSICAL_ADDRESS out_addr;
	if (EFI_ERROR(gBS->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, &out_addr))) {
		XEGuiPrint("initrd.lz4: no memory for the decompressed image \n");
		return 0;
	}
	uint8_t* out = (uint8_t*)out_addr;
	uint64_t pos = 0, at = 0;
	uint64_t next_stall = 0;
	while (at + 7 <= len && get32(src + at) == LZ4_MAGIC) {
		uint8_t flg = src[at + 4];
		bool block_sum = (flg & 0x10) != 0, content_sum = (flg & 0x04) != 0;
		at += 6 + ((flg & 0x08) ? 8 : 0) + ((flg & 0x01) ? 4 : 0) + 1; /* header + HC */
		while (1) {
			if (at + 4 > len)
				goto bad;
			uint32_t bsize = get32(src + at);
			at += 4;
			if (bsize == 0)
				break; /* end mark */
			uint32_t n = bsize & 0x7FFFFFFFu;
			if (at + n > len)
				goto bad;
			if (bsize & 0x80000000u) { /* stored */
				if (n > size - pos)
					goto bad;
				__builtin_memcpy(out + pos, src + at, n);
				pos += n;
			} else if (!lz4_block(src + at, n, out, &pos, size)) {
				goto bad;
			}
			at += n + (block_sum ? 4 : 0);
			if (pos >= next_stall) {
				gBS->Stall(10); /* U-Boot's watchdog */
				next_stall = pos + 32u * 1024u * 1024u;
			}
		}
		if (content_sum)
			at += 4;
	}
	if (pos != size)
		goto bad;
	gBS->FreePages((EFI_PHYSICAL_ADDRESS)in->kBuffer, in->PageCount);
	in->kBuffer = out;
	in->FileSize = size;
	in->PageCount = pages;
	return in;
bad:
	XEGuiPrint("initrd.lz4: corrupt \n");
	gBS->FreePages(out_addr, pages);
	return 0;
}
