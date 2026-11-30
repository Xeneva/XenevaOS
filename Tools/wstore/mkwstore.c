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

/*
 * mkwstore -- build a weight store image (BaseHdr/Mm/weight_store_fmt.h)
 *
 *   mkwstore -o OUT [-c CHUNK_KB] [-n NAME] [--no-compress]
 *            (--fake MB [--seed N] | -i MODEL_FILE)
 *   mkwstore --verify IMAGE
 *
 * The image goes onto a raw block device (in QEMU: an NVMe namespace) and
 * the LLM kernel's weight store opens it at boot. CHUNK_KB must match the
 * kernel's WEIGHT_CACHE_FRAME_KB (default 256).
 *
 * Every chunk is compressed with the LZ4 block compressor below, then
 * decompressed again with the kernel's own decompressor (KernelAA64/Mm/lz4.c)
 * and compared before it is written; chunks that don't shrink are stored raw.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <Mm/lz4.h>
#include <Mm/weight_store_fmt.h>
#include "lz4c.h"

#define ALIGN_UP(v, a) (((v) + (a) - 1) / (a) * (a))

/* ---- image writer ---- */

static void die(const char* msg) {
	fprintf(stderr, "mkwstore: %s\n", msg);
	exit(1);
}

static void write_at(FILE* f, uint64_t off, const void* buf, size_t len) {
	if (fseeko(f, (off_t)off, SEEK_SET) || fwrite(buf, 1, len, f) != len) {
		perror("mkwstore: write");
		exit(1);
	}
}

static void read_at(FILE* f, uint64_t off, void* buf, size_t len) {
	if (fseeko(f, (off_t)off, SEEK_SET) || fread(buf, 1, len, f) != len)
		die("short read (truncated image?)");
}

static int verify(const char* path) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		perror(path);
		return 1;
	}
	XwsHeader h;
	read_at(f, 0, &h, sizeof(h));
	if (memcmp(h.magic, XWS_MAGIC, XWS_MAGIC_LEN) || h.version != XWS_VERSION)
		die("not a weight store");
	if (xws_header_checksum(&h) != h.header_checksum)
		die("header checksum mismatch");
	XwsChunkEntry* t = malloc(h.chunk_count * sizeof(*t));
	uint8_t* stored = malloc(h.chunk_size + h.chunk_size / 255 + 64);
	uint8_t* raw = malloc(h.chunk_size);
	uint8_t* expect = malloc(h.chunk_size);
	if (!t || !stored || !raw || !expect)
		die("out of memory");
	read_at(f, h.table_offset, t, h.chunk_count * sizeof(*t));
	if (xws_checksum(t, h.chunk_count * sizeof(*t)) != h.table_checksum)
		die("table checksum mismatch");
	uint64_t bad = 0;
	for (uint64_t c = 0; c < h.chunk_count; c++) {
		read_at(f, t[c].offset, stored, t[c].stored_size);
		int64_t n;
		if (t[c].codec == XWS_CODEC_LZ4) {
			n = AuLZ4DecompressBlock(stored, t[c].stored_size, raw, h.chunk_size);
		} else {
			memcpy(raw, stored, t[c].stored_size);
			n = t[c].stored_size;
		}
		int ok = n == (int64_t)t[c].raw_size && xws_checksum(raw, t[c].raw_size) == t[c].checksum;
		if (ok && (h.flags & XWS_FLAG_FAKE)) {
			xws_fake_fill(h.fake_seed, c, expect, t[c].raw_size);
			ok = memcmp(raw, expect, t[c].raw_size) == 0;
		}
		if (!ok) {
			fprintf(stderr, "mkwstore: chunk %llu does not verify\n", (unsigned long long)c);
			bad++;
		}
	}
	printf("%s: \"%s\" %llu chunks of %u KiB, %llu MiB model, %s: %s\n", path, h.name,
		(unsigned long long)h.chunk_count, h.chunk_size >> 10,
		(unsigned long long)(h.model_size >> 20),
		(h.flags & XWS_FLAG_FAKE) ? "fake data regenerated and compared" : "checksums",
		bad ? "FAILED" : "ok");
	fclose(f);
	return bad ? 1 : 0;
}

static void usage(void) {
	fprintf(stderr,
		"usage: mkwstore -o OUT [-c CHUNK_KB] [-n NAME] [--no-compress]\n"
		"                (--fake MB [--seed N] | -i MODEL_FILE)\n"
		"       mkwstore --verify IMAGE\n");
	exit(2);
}

int main(int argc, char** argv) {
	const char* out = NULL;
	const char* in = NULL;
	const char* name = NULL;
	uint64_t chunk_kb = 256, fake_mb = 0;
	uint32_t seed = 1;
	int compress = 1;

	for (int i = 1; i < argc; i++) {
		const char* a = argv[i];
		const char* v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "--verify") && v) return verify(v);
		else if (!strcmp(a, "-o") && v) { out = v; i++; }
		else if (!strcmp(a, "-i") && v) { in = v; i++; }
		else if (!strcmp(a, "-n") && v) { name = v; i++; }
		else if (!strcmp(a, "-c") && v) { chunk_kb = strtoull(v, NULL, 0); i++; }
		else if (!strcmp(a, "--fake") && v) { fake_mb = strtoull(v, NULL, 0); i++; }
		else if (!strcmp(a, "--seed") && v) { seed = (uint32_t)strtoul(v, NULL, 0); i++; }
		else if (!strcmp(a, "--no-compress")) compress = 0;
		else usage();
	}
	if (!out || (!in == !fake_mb))
		usage();
	if (chunk_kb < 4 || (chunk_kb & (chunk_kb - 1)) || chunk_kb > 16384)
		die("chunk size must be a power of two between 4 and 16384 KiB");

	const uint32_t chunk = (uint32_t)(chunk_kb * 1024);
	FILE* src = NULL;
	uint64_t model_size;
	if (in) {
		src = fopen(in, "rb");
		if (!src) {
			perror(in);
			return 1;
		}
		fseeko(src, 0, SEEK_END);
		model_size = (uint64_t)ftello(src);
		fseeko(src, 0, SEEK_SET);
		if (!model_size)
			die("model file is empty");
	} else {
		model_size = fake_mb << 20;
	}

	XwsHeader h;
	memset(&h, 0, sizeof(h));
	memcpy(h.magic, XWS_MAGIC, XWS_MAGIC_LEN);
	h.version = XWS_VERSION;
	h.header_bytes = sizeof(XwsHeader);
	h.entry_bytes = sizeof(XwsChunkEntry);
	h.chunk_size = chunk;
	h.model_size = model_size;
	h.chunk_count = (model_size + chunk - 1) / chunk;
	h.table_offset = XWS_ALIGN;
	h.data_offset = ALIGN_UP(h.table_offset + h.chunk_count * sizeof(XwsChunkEntry), XWS_ALIGN);
	if (!in) {
		h.flags = XWS_FLAG_FAKE;
		h.fake_seed = seed;
	}
	if (!name && in)
		name = strrchr(in, '/') ? strrchr(in, '/') + 1 : in;
	snprintf(h.name, sizeof(h.name), "%s", name ? name : "fake-model");

	XwsChunkEntry* table = calloc(h.chunk_count, sizeof(*table));
	size_t cap = chunk + chunk / 255 + 64;
	uint8_t* raw = malloc(chunk);
	uint8_t* comp = malloc(cap);
	uint8_t* check = malloc(chunk);
	if (!table || !raw || !comp || !check)
		die("out of memory");

	FILE* f = fopen(out, "w+b");
	if (!f) {
		perror(out);
		return 1;
	}

	uint64_t pos = h.data_offset, lz4_chunks = 0;
	for (uint64_t c = 0; c < h.chunk_count; c++) {
		uint64_t left = model_size - c * chunk;
		uint32_t len = (uint32_t)(left < chunk ? left : chunk);
		if (src) {
			if (fread(raw, 1, len, src) != len)
				die("short read from the model file");
		} else {
			xws_fake_fill(seed, c, raw, len);
		}

		XwsChunkEntry* e = &table[c];
		e->raw_size = len;
		e->checksum = xws_checksum(raw, len);
		e->offset = pos;
		e->codec = XWS_CODEC_RAW;
		e->stored_size = len;
		const uint8_t* payload = raw;

		size_t clen = compress ? lz4_compress_block(raw, len, comp, cap) : 0;
		/* keep LZ4 only when it saves at least 1/16 */
		if (clen && clen < len - len / 16) {
			int64_t n = AuLZ4DecompressBlock(comp, clen, check, chunk);
			if (n != (int64_t)len || memcmp(check, raw, len)) {
				fprintf(stderr, "mkwstore: LZ4 round trip failed on chunk %llu\n", (unsigned long long)c);
				return 1;
			}
			e->codec = XWS_CODEC_LZ4;
			e->stored_size = (uint32_t)clen;
			payload = comp;
			lz4_chunks++;
		}
		write_at(f, pos, payload, e->stored_size);
		h.stored_bytes += e->stored_size;
		pos = ALIGN_UP(pos + e->stored_size, XWS_ALIGN);
	}

	h.store_size = pos;
	h.table_checksum = xws_checksum(table, h.chunk_count * sizeof(*table));
	h.header_checksum = xws_header_checksum(&h);
	write_at(f, h.table_offset, table, h.chunk_count * sizeof(*table));

	/* the header sector, zero padded to XWS_ALIGN */
	uint8_t first[XWS_ALIGN];
	memset(first, 0, sizeof(first));
	memcpy(first, &h, sizeof(h));
	write_at(f, 0, first, sizeof(first));

	/* pad the image to a whole MiB so every block device accepts it */
	uint64_t img = ALIGN_UP(pos, 1ULL << 20);
	if (img > pos) {
		uint8_t z = 0;
		write_at(f, img - 1, &z, 1);
	}
	fclose(f);
	if (src)
		fclose(src);

	printf("mkwstore: %s \"%s\": %llu MiB model, %llu chunks of %u KiB (%llu lz4, %llu raw), "
		"%llu MiB stored (%.1f%%), image %llu MiB\n",
		out, h.name, (unsigned long long)(model_size >> 20), (unsigned long long)h.chunk_count,
		chunk >> 10, (unsigned long long)lz4_chunks, (unsigned long long)(h.chunk_count - lz4_chunks),
		(unsigned long long)(h.stored_bytes >> 20), 100.0 * (double)h.stored_bytes / (double)model_size,
		(unsigned long long)(img >> 20));
	return 0;
}
