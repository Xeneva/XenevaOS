/**
* @file lz4.c
*
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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
 * LZ4 block decompressor, see BaseHdr/Mm/lz4.h.
 *
 * A block is a run of sequences:
 *   token   (literal length:4 | match length - 4:4), a nibble of 15 means
 *           "add the following bytes until one is not 255"
 *   literals
 *   offset  (16 bit little endian, 1..65535 bytes back in the output)
 *   [match length extension bytes]
 * The final sequence carries literals only and ends the block.
 */

#include <Mm/lz4.h>

/* copy with possible overlap (offset < len replicates the pattern) */
static inline void lz4_copy_match(uint8_t* op, const uint8_t* match, uint64_t len, uint64_t offset) {
	if (offset >= 8) {
		/* non-overlapping in 8 byte steps: the bytes read in each step
		 * were all written before it */
		while (len >= 8) {
			uint64_t v;
			__builtin_memcpy(&v, match, 8);
			__builtin_memcpy(op, &v, 8);
			op += 8;
			match += 8;
			len -= 8;
		}
	}
	while (len--)
		*op++ = *match++;
}

/* read a 4 bit length's extension: bytes are added while they are 255 */
static inline int lz4_read_len(const uint8_t** ip, const uint8_t* iend, uint64_t* len) {
	uint8_t b;
	do {
		if (*ip >= iend)
			return AU_LZ4_ERR_INPUT;
		b = *(*ip)++;
		*len += b;
	} while (b == 255);
	return 0;
}

int64_t AuLZ4DecompressBlock(const uint8_t* src, uint64_t src_len, uint8_t* dst, uint64_t dst_cap) {
	const uint8_t* ip = src;
	const uint8_t* const iend = src + src_len;
	uint8_t* op = dst;
	uint8_t* const oend = dst + dst_cap;

	if (!src_len)
		return AU_LZ4_ERR_INPUT;

	for (;;) {
		if (ip >= iend)
			return AU_LZ4_ERR_INPUT;
		uint8_t token = *ip++;

		/* literals */
		uint64_t lit = token >> 4;
		if (lit == 15 && lz4_read_len(&ip, iend, &lit))
			return AU_LZ4_ERR_INPUT;
		if (lit > (uint64_t)(iend - ip))
			return AU_LZ4_ERR_INPUT;
		if (lit > (uint64_t)(oend - op))
			return AU_LZ4_ERR_OUTPUT;
		for (uint64_t i = 0; i < lit; i++)
			op[i] = ip[i];
		op += lit;
		ip += lit;

		/* the last sequence stops after its literals */
		if (ip == iend)
			break;

		/* match */
		if (iend - ip < 2)
			return AU_LZ4_ERR_INPUT;
		uint64_t offset = (uint64_t)ip[0] | ((uint64_t)ip[1] << 8);
		ip += 2;
		if (offset == 0 || offset > (uint64_t)(op - dst))
			return AU_LZ4_ERR_OFFSET;
		uint64_t mlen = token & 15;
		if (mlen == 15 && lz4_read_len(&ip, iend, &mlen))
			return AU_LZ4_ERR_INPUT;
		mlen += 4;
		if (mlen > (uint64_t)(oend - op))
			return AU_LZ4_ERR_OUTPUT;
		lz4_copy_match(op, op - offset, mlen, offset);
		op += mlen;
	}
	return (int64_t)(op - dst);
}
