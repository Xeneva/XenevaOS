/*
 * lz4check -- cross-check the weight store's LZ4 codec against the
 * reference lz4 tool, both ways, using the LZ4 *frame* container the CLI
 * speaks (magic, FLG, BD, HC, then size-prefixed blocks, 0 end mark).
 *
 *   lz4check decode FRAME.lz4 ORIGINAL   decompress every block of a frame
 *                                        written by `lz4 -BI` with the kernel
 *                                        decompressor and compare
 *   lz4check encode IN OUT.lz4           compress IN in 256 KiB blocks with
 *                                        Tools/wstore/lz4c.c; check with
 *                                        `lz4 -d OUT.lz4`
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <Mm/lz4.h>
#include "lz4c.h"

#define FRAME_MAGIC 0x184D2204u

static uint32_t rotl32(uint32_t x, int r) { return (x << r) | (x >> (32 - r)); }

/* xxHash32 for inputs shorter than 16 bytes: all the frame header needs */
static uint32_t xxh32_short(const uint8_t* p, size_t len) {
	const uint32_t P1 = 0x9E3779B1u, P2 = 0x85EBCA77u, P3 = 0xC2B2AE3Du, P4 = 0x27D4EB2Fu, P5 = 0x165667B1u;
	uint32_t h = P5 + (uint32_t)len;
	while (len >= 4) {
		uint32_t v;
		memcpy(&v, p, 4);
		h = rotl32(h + v * P3, 17) * P4;
		p += 4;
		len -= 4;
	}
	while (len--)
		h = rotl32(h + (*p++) * P5, 11) * P1;
	h ^= h >> 15;
	h *= P2;
	h ^= h >> 13;
	h *= P3;
	h ^= h >> 16;
	return h;
}

static uint8_t* slurp(const char* path, size_t* len) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		perror(path);
		exit(1);
	}
	fseek(f, 0, SEEK_END);
	*len = (size_t)ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* b = malloc(*len ? *len : 1);
	if (!b || fread(b, 1, *len, f) != *len) {
		fprintf(stderr, "lz4check: cannot read %s\n", path);
		exit(1);
	}
	fclose(f);
	return b;
}

static uint32_t rd32le(const uint8_t* p) {
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int decode(const char* frame_path, const char* orig_path) {
	size_t flen, olen;
	uint8_t* fr = slurp(frame_path, &flen);
	uint8_t* orig = slurp(orig_path, &olen);
	if (flen < 7 || rd32le(fr) != FRAME_MAGIC) {
		fprintf(stderr, "lz4check: not an LZ4 frame\n");
		return 1;
	}
	uint8_t flg = fr[4];
	size_t p = 6;
	if (!(flg & 0x20)) {
		fprintf(stderr, "lz4check: linked blocks; write the frame with lz4 -BI\n");
		return 1;
	}
	if (flg & 0x08) p += 8;   /* content size */
	if (flg & 0x01) p += 4;   /* dictionary id */
	p += 1;                   /* header checksum */
	uint8_t* out = malloc(olen + 1);
	size_t op = 0, blocks = 0, compressed = 0;
	for (;;) {
		if (p + 4 > flen) {
			fprintf(stderr, "lz4check: truncated frame\n");
			return 1;
		}
		uint32_t bsz = rd32le(fr + p);
		p += 4;
		if (!bsz)
			break;
		uint32_t n = bsz & 0x7FFFFFFFu;
		if (p + n > flen) {
			fprintf(stderr, "lz4check: truncated block\n");
			return 1;
		}
		if (bsz & 0x80000000u) {
			if (op + n > olen) return 1;
			memcpy(out + op, fr + p, n);
			op += n;
		} else {
			int64_t r = AuLZ4DecompressBlock(fr + p, n, out + op, olen + 1 - op);
			if (r < 0) {
				fprintf(stderr, "lz4check: block %zu failed to decompress (%lld)\n", blocks, (long long)r);
				return 1;
			}
			op += (size_t)r;
			compressed++;
		}
		p += n;
		if (flg & 0x10) p += 4;   /* block checksum */
		blocks++;
	}
	int ok = op == olen && !memcmp(out, orig, olen);
	printf("lz4check decode: %zu blocks (%zu compressed), %zu bytes: %s\n", blocks, compressed, op,
		ok ? "match" : "MISMATCH");
	return ok ? 0 : 1;
}

static int encode(const char* in_path, const char* out_path) {
	const size_t B = 256 * 1024;
	size_t len;
	uint8_t* in = slurp(in_path, &len);
	FILE* f = fopen(out_path, "wb");
	if (!f) {
		perror(out_path);
		return 1;
	}
	uint8_t hdr[7] = { 0x04, 0x22, 0x4D, 0x18, 0x60 /* v01, independent */, 0x50 /* 256 KiB */, 0 };
	hdr[6] = (uint8_t)(xxh32_short(hdr + 4, 2) >> 8);
	fwrite(hdr, 1, sizeof(hdr), f);
	size_t cap = B + B / 255 + 64;
	uint8_t* blk = malloc(cap);
	for (size_t off = 0; off < len; off += B) {
		size_t n = len - off < B ? len - off : B;
		size_t c = lz4_compress_block(in + off, n, blk, cap);
		uint32_t sz;
		const uint8_t* payload;
		if (c && c < n) {
			sz = (uint32_t)c;
			payload = blk;
		} else {
			sz = (uint32_t)n | 0x80000000u;
			payload = in + off;
		}
		uint8_t s[4] = { (uint8_t)sz, (uint8_t)(sz >> 8), (uint8_t)(sz >> 16), (uint8_t)(sz >> 24) };
		fwrite(s, 1, 4, f);
		fwrite(payload, 1, sz & 0x7FFFFFFFu, f);
	}
	uint8_t end[4] = { 0, 0, 0, 0 };
	fwrite(end, 1, 4, f);
	fclose(f);
	printf("lz4check encode: wrote %s\n", out_path);
	return 0;
}

int main(int argc, char** argv) {
	if (argc == 4 && !strcmp(argv[1], "decode"))
		return decode(argv[2], argv[3]);
	if (argc == 4 && !strcmp(argv[1], "encode"))
		return encode(argv[2], argv[3]);
	fprintf(stderr, "usage: lz4check decode FRAME.lz4 ORIGINAL | encode IN OUT.lz4\n");
	return 2;
}
