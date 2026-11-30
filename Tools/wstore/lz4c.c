/**
* @file mkwstore.c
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

/* LZ4 block compressor for the host tools (greedy, one hash probe per
 * position, with LZ4's skip acceleration through incompressible data). The
 * kernel only ever decompresses, see KernelAA64/Mm/lz4.c. */

#include <string.h>
#include "lz4c.h"

/* ---- LZ4 block compressor (greedy, single hash probe) ---- */

#define LZ4C_HASH_BITS 16
#define LZ4C_MIN_MATCH 4
#define LZ4C_MFLIMIT   12   /* a match may not start in the last 12 bytes */
#define LZ4C_LASTLIT   5    /* the last 5 bytes are always literals */

static inline uint32_t rd32(const uint8_t* p) {
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}

static int put_len(uint8_t* dst, size_t cap, size_t* op, size_t len) {
	while (len >= 255) {
		if (*op >= cap) return -1;
		dst[(*op)++] = 255;
		len -= 255;
	}
	if (*op >= cap) return -1;
	dst[(*op)++] = (uint8_t)len;
	return 0;
}

/* one sequence; offset == 0 means "last literals only" */
static int put_seq(uint8_t* dst, size_t cap, size_t* op, const uint8_t* lit, size_t litlen,
	size_t offset, size_t mlen) {
	size_t ml = offset ? mlen - LZ4C_MIN_MATCH : 0;
	if (*op >= cap) return -1;
	dst[(*op)++] = (uint8_t)(((litlen < 15 ? litlen : 15) << 4) | (offset ? (ml < 15 ? ml : 15) : 0));
	if (litlen >= 15 && put_len(dst, cap, op, litlen - 15)) return -1;
	if (litlen > cap - *op) return -1;
	memcpy(dst + *op, lit, litlen);
	*op += litlen;
	if (!offset)
		return 0;
	if (cap - *op < 2) return -1;
	dst[(*op)++] = (uint8_t)offset;
	dst[(*op)++] = (uint8_t)(offset >> 8);
	if (ml >= 15 && put_len(dst, cap, op, ml - 15)) return -1;
	return 0;
}

/* returns the compressed size, or 0 if it does not fit in cap */
size_t lz4_compress_block(const uint8_t* src, size_t n, uint8_t* dst, size_t cap) {
	static uint32_t table[1u << LZ4C_HASH_BITS];
	size_t op = 0, anchor = 0, ip = 0;
	memset(table, 0xFF, sizeof(table));

	if (n >= LZ4C_MFLIMIT + 1) {
		const size_t mflimit = n - LZ4C_MFLIMIT;
		const size_t matchlimit = n - LZ4C_LASTLIT;
		unsigned misses = 0;
		while (ip <= mflimit) {
			uint32_t seq = rd32(src + ip);
			uint32_t h = (seq * 2654435761u) >> (32 - LZ4C_HASH_BITS);
			uint32_t ref = table[h];
			table[h] = (uint32_t)ip;
			if (ref == UINT32_MAX || ip - ref > 65535 || rd32(src + ref) != seq) {
				/* skip faster through data that doesn't match */
				ip += 1 + (misses++ >> 6);
				continue;
			}
			misses = 0;
			size_t r = ref;
			size_t ml = LZ4C_MIN_MATCH;
			while (ip + ml < matchlimit && src[r + ml] == src[ip + ml])
				ml++;
			while (ip > anchor && r > 0 && src[ip - 1] == src[r - 1]) {
				ip--;
				r--;
				ml++;
			}
			if (put_seq(dst, cap, &op, src + anchor, ip - anchor, ip - r, ml))
				return 0;
			ip += ml;
			anchor = ip;
		}
	}
	if (put_seq(dst, cap, &op, src + anchor, n - anchor, 0, 0))
		return 0;
	return op;
}

