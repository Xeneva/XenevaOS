/**
* @file weight_store_fmt.h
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

#ifndef __WEIGHT_STORE_FMT_H__
#define __WEIGHT_STORE_FMT_H__

/*
 * On-disk layout of a weight store: a thin, immutable container for one
 * model written straight onto a raw block device (an NVMe namespace), with
 * no file system in between.
 *
 *   offset 0            XwsHeader (one 512 byte sector is enough)
 *   table_offset        XwsChunkEntry[chunk_count]
 *   data_offset ...     chunks, each starting on an XWS_ALIGN boundary
 *
 * The model is cut into chunk_size pieces (the last one may be short).
 * Each chunk is stored LZ4 block compressed, or raw when compression does
 * not pay. raw_size/checksum describe the decompressed bytes, so a reader
 * can verify every chunk it installs.
 *
 * All integers are little endian. Shared by the kernel (Mm/weight_store.c)
 * and the host tool (Tools/wstore/mkwstore.c): keep it free of kernel
 * headers. Field types are fixed width so LP64 hosts and the LLP64 kernel
 * see the same layout.
 */

#include <stdint.h>

#define XWS_MAGIC        "XWSTORE1"
#define XWS_MAGIC_LEN    8
#define XWS_VERSION      1
#define XWS_ALIGN        4096ULL
#define XWS_HEADER_SIZE  512

#define XWS_CODEC_RAW    0
#define XWS_CODEC_LZ4    1

/* the model is xws_fake_fill(fake_seed, ...): a reader may regenerate and
 * compare it */
#define XWS_FLAG_FAKE    (1u << 0)

typedef struct _xws_header_ {
	char magic[XWS_MAGIC_LEN];
	uint32_t version;
	uint32_t header_bytes;     /* sizeof(XwsHeader) */
	uint32_t chunk_size;       /* raw bytes per chunk */
	uint32_t entry_bytes;      /* sizeof(XwsChunkEntry) */
	uint64_t model_size;       /* raw model bytes */
	uint64_t chunk_count;
	uint64_t table_offset;     /* XWS_ALIGN aligned */
	uint64_t data_offset;      /* XWS_ALIGN aligned */
	uint64_t store_size;       /* bytes used on the device */
	uint64_t stored_bytes;     /* sum of the chunks' stored sizes */
	uint32_t flags;            /* XWS_FLAG_* */
	uint32_t fake_seed;
	char name[64];
	uint64_t table_checksum;   /* xws_checksum over the whole table */
	uint64_t header_checksum;  /* xws_checksum of this header, field zeroed */
} XwsHeader;

typedef struct _xws_chunk_entry_ {
	uint64_t offset;           /* from the device start, XWS_ALIGN aligned */
	uint32_t stored_size;      /* bytes on the device */
	uint32_t raw_size;         /* bytes after decompression */
	uint32_t codec;            /* XWS_CODEC_* */
	uint32_t reserved;
	uint64_t checksum;         /* xws_checksum of the raw bytes */
} XwsChunkEntry;

/* compile-time layout checks (C11 and C++11 spell it differently) */
#ifdef __cplusplus
static_assert(sizeof(XwsHeader) == 160, "XwsHeader layout");
static_assert(sizeof(XwsChunkEntry) == 32, "XwsChunkEntry layout");
#else
_Static_assert(sizeof(XwsHeader) == 160, "XwsHeader layout");
_Static_assert(sizeof(XwsChunkEntry) == 32, "XwsChunkEntry layout");
#endif

/*
 * 64 bit checksum, 8 bytes per step (a multiply-xorshift mix). Not
 * cryptographic: it catches corruption and decompressor bugs.
 */
static inline uint64_t xws_checksum(const void* data, uint64_t len) {
	const uint8_t* p = (const uint8_t*)data;
	uint64_t h = 0x584E5753544F5245ULL ^ (len * 0x9E3779B97F4A7C15ULL);
	while (len >= 8) {
		uint64_t w = (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
			((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) | ((uint64_t)p[5] << 40) |
			((uint64_t)p[6] << 48) | ((uint64_t)p[7] << 56);
		h ^= w;
		h *= 0xFF51AFD7ED558CCDULL;
		h ^= h >> 33;
		p += 8;
		len -= 8;
	}
	while (len--) {
		h ^= *p++;
		h *= 0xC4CEB9FE1A85EC53ULL;
		h ^= h >> 29;
	}
	return h;
}

static inline uint64_t xws_header_checksum(const XwsHeader* hdr) {
	XwsHeader copy = *hdr;
	copy.header_checksum = 0;
	return xws_checksum(&copy, sizeof(copy));
}

/* ---- deterministic fake model ----
 *
 * Synthetic weights for testing the load path end to end. Each chunk gets
 * one of four "kinds" so both codecs and several compression ratios show up:
 *   0 dense   -- uniform random bytes (does not compress, stored raw)
 *   1 motif   -- a 256 byte pattern repeated with sparse noise (compresses)
 *   2 sparse  -- mostly zero, a random byte every few dozen (compresses well)
 *   3 ramp    -- a 256 periodic byte ramp (compresses very well)
 * The bytes depend only on (seed, chunk, offset in chunk), so any range
 * can be regenerated independently.
 */

static inline uint64_t xws_mix64(uint64_t x) {
	x ^= x >> 30;
	x *= 0xBF58476D1CE4E5B9ULL;
	x ^= x >> 27;
	x *= 0x94D049BB133111EBULL;
	x ^= x >> 31;
	return x;
}

static inline uint32_t xws_fake_kind(uint32_t seed, uint64_t chunk) {
	return (uint32_t)(xws_mix64(((uint64_t)seed << 32) ^ chunk ^ 0xC0FFEEULL) & 3);
}

/* fill dst with len bytes of chunk `chunk`, len a multiple of 8 or the
 * chunk's last (short) piece */
static inline void xws_fake_fill(uint32_t seed, uint64_t chunk, uint8_t* dst, uint64_t len) {
	uint64_t base = xws_mix64(((uint64_t)seed << 32) ^ (chunk * 0x9E3779B97F4A7C15ULL));
	uint32_t kind = xws_fake_kind(seed, chunk);
	for (uint64_t i = 0; i < len; i += 8) {
		uint64_t w;
		uint64_t word = i >> 3;
		switch (kind) {
		case 0:
			w = xws_mix64(base + word);
			break;
		case 1:
			/* 32 word (256 byte) motif, every 61st word perturbed */
			w = xws_mix64(base ^ (word & 31));
			if (word % 61 == 0)
				w ^= xws_mix64(base + word);
			break;
		case 2: {
			uint64_t r = xws_mix64(base + word);
			w = (r % 7 == 0) ? (r >> 56) : 0;
			break;
		}
		default: {
			uint8_t b0 = (uint8_t)(i + (base & 0xFF));
			w = 0;
			for (int k = 0; k < 8; k++)
				w |= (uint64_t)(uint8_t)(b0 + k) << (8 * k);
			break;
		}
		}
		for (int k = 0; k < 8 && i + (uint64_t)k < len; k++)
			dst[i + k] = (uint8_t)(w >> (8 * k));
	}
}

#endif
