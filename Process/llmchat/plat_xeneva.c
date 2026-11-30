/*
 * plat_xeneva.c -- llmchat on Xeneva: model bytes come from the kernel
 * weight store (/dev/wstoreN ioctls, BaseHdr/Mm/wstore_ioctl.h) or from a
 * file; terminal input is the console.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <https.h>
#include <stdlib.h>
#include <string.h>
#include <_xeneva.h>
#include <xe_cpu.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/_ketime.h>
/* XEClib's socket.h names "sockaddr" bare, which only C++ accepts without this */
struct sockaddr;
typedef struct sockaddr sockaddr;
#include <sys/socket.h>
#include <sys/iocodes.h>
#include <arpa/inet.h>
#include <errno.h>
#include <Mm/wstore_ioctl.h>
#include <Mm/weight_store_fmt.h>
#include "llm.h"

struct Src {
	int fd;
	int store;
	uint64_t size;
	WStoreInfo info;
};

Src* src_open(const char* path, char* err, int errlen) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0) {
		snprintf(err, (size_t)errlen, "cannot open (is the weight store attached? see --model)");
		return NULL;
	}
	Src* s = (Src*)calloc(1, sizeof(Src));
	if (!s) {
		_KeCloseFile(fd);
		snprintf(err, (size_t)errlen, "out of memory");
		return NULL;
	}
	s->fd = fd;
	if (!strncmp(path, WSTORE_DEVICE_PREFIX, strlen(WSTORE_DEVICE_PREFIX))) {
		int r = _KeFileIoControl(fd, WSTORE_IOC_INFO, &s->info);
		if (r) {
			snprintf(err, (size_t)errlen, "weight store INFO failed (%d)", r);
			_KeCloseFile(fd);
			free(s);
			return NULL;
		}
		s->store = 1;
		s->size = s->info.model_size;
	} else {
		XEFileStatus st;
		memset(&st, 0, sizeof(st));
		_KeFileStat(fd, &st);
		s->size = st.size;
	}
	return s;
}

void src_close(Src* s) {
	if (s) {
		_KeCloseFile(s->fd);
		free(s);
	}
}

uint64_t src_size(Src* s) { return s->size; }
int src_is_store(Src* s) { return s->store; }

int src_read(Src* s, uint64_t off, void* dst, uint64_t len) {
	if (off > s->size || len > s->size - off)
		return -1;
	uint8_t* d = (uint8_t*)dst;
	if (s->store) {
		int busy = 0;
		while (len) {
			uint64_t n = len < WSTORE_READ_MAX ? len : WSTORE_READ_MAX;
			WStoreReadReq r;
			r.offset = off;
			r.length = n;
			r.buffer = (uint64_t)(uintptr_t)d;
			r.done = 0;
			int rc = _KeFileIoControl(s->fd, WSTORE_IOC_READ, &r);
			if (rc == WSTORE_EBUSY && ++busy < 100) {
				_KeProcessSleep(1);   /* request slots or frames all busy */
				continue;
			}
			if (rc || r.done != n)
				return -1;
			busy = 0;
			d += n;
			off += n;
			len -= n;
		}
		return 0;
	}
	/* files: the VFS position is 32 bit */
	if (off + len > 0xFFFFFFFFull)
		return -1;
	if (_KeFileSetOffset(s->fd, (size_t)off) < 0)
		return -1;
	while (len) {
		size_t n = _KeReadFile(s->fd, d, (size_t)len);
		if (!n || n > len)
			return -1;
		d += n;
		len -= n;
	}
	return 0;
}

/* ranges in pieces the ioctl accepts */
static void store_range(Src* s, int code, uint64_t off, uint64_t len) {
	if (!s->store || !len)
		return;
	uint64_t max = (uint64_t)WSTORE_RANGE_MAX_CHUNKS * s->info.chunk_size;
	while (len) {
		uint64_t n = len < max ? len : max;
		WStoreRange r = { off, n };
		_KeFileIoControl(s->fd, code, &r);
		off += n;
		len -= n;
	}
}

void src_prefetch(Src* s, uint64_t off, uint64_t len) { store_range(s, WSTORE_IOC_PREFETCH, off, len); }
void src_cold(Src* s, uint64_t off, uint64_t len) { store_range(s, WSTORE_IOC_COLD, off, len); }

int src_pin(Src* s, uint64_t off, uint64_t len, int pin) {
	if (!s->store)
		return -1;
	WStoreRange r = { off, len };
	return _KeFileIoControl(s->fd, pin ? WSTORE_IOC_PIN : WSTORE_IOC_UNPIN, &r);
}

/* MAP/UNMAP in pieces the ioctl accepts. The split depends only on
 * (off, len), so src_unmap finds exactly the leases src_map took */
static int map_pieces(Src* s, int code, uint64_t off, uint64_t end, uint64_t* done) {
	uint64_t cs = s->info.chunk_size, pos = off;
	int rc = 0;
	while (pos < end) {
		uint64_t pend = (pos / cs + WSTORE_MAP_MAX_CHUNKS) * cs;
		if (pend > end)
			pend = end;
		WStoreRange r = { pos, pend - pos };
		int e = _KeFileIoControl(s->fd, code, &r);
		if (e && !rc)
			rc = e;
		if (e && code == WSTORE_IOC_MAP)
			break;
		pos = pend;
	}
	if (done)
		*done = pos;
	return rc;
}

const uint8_t* src_map(Src* s, uint64_t off, uint64_t len) {
	if (!s->store || !s->info.map_base || !len || off >= s->size || len > s->size - off)
		return NULL;
	uint64_t done = off;
	int e = map_pieces(s, WSTORE_IOC_MAP, off, off + len, &done);
	if (e) {
		out_printf("[llm] mapping %llu MiB failed at %llu MiB: error %d\n", (unsigned long long)(len >> 20),
			(unsigned long long)((done - off) >> 20), e);
		if (done > off)
			map_pieces(s, WSTORE_IOC_UNMAP, off, done, NULL);
		return NULL;
	}
	return (const uint8_t*)(uintptr_t)(s->info.map_base + off);
}

/* ---- CSV logs on the boot partition ---- */
#define PLAT_LOGS 2
static struct {
	int fd;
	size_t off;
} g_logs[PLAT_LOGS] = { { -1, 0 }, { -1, 0 } };

int plat_log_open(const char* prefix, const char* header, char* path_out, int cap) {
	static const char* const roots[] = { "/b", "/data" };
	int h = -1;
	for (int i = 0; i < PLAT_LOGS; i++)
		if (g_logs[i].fd < 0) {
			h = i;
			break;
		}
	if (h < 0)
		return -1;
	for (unsigned r = 0; r < sizeof(roots) / sizeof(roots[0]); r++) {
		char dir[24], path[48];
		snprintf(dir, sizeof(dir), "%s/LOGS", roots[r]);
		int dfd = _KeOpenDir(dir);   /* never create LOGS twice */
		if (dfd >= 0)
			_KeCloseFile(dfd);
		else {
			int rfd = _KeOpenDir((char*)roots[r]);
			if (rfd < 0)
				continue;   /* no such volume */
			_KeCloseFile(rfd);
			_KeCreateDir(dir);
		}
		for (int n = 0; n < 100; n++) {
			snprintf(path, sizeof(path), "%s/%s%02d.CSV", dir, prefix, n);
			int probe = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
			if (probe >= 0) {
				_KeCloseFile(probe);
				continue;
			}
			int fd = _KeOpenFile(path, FILE_OPEN_WRITE | FILE_OPEN_CREAT);
			if (fd < 0)
				return -1;
			g_logs[h].fd = fd;
			g_logs[h].off = 0;
			snprintf(path_out, (size_t)cap, "%s", path);
			char line[512];
			snprintf(line, sizeof(line), "%s\r\n", header);
			plat_log_append(h, line);
			return h;
		}
		return -1;
	}
	return -1;
}

int plat_log_append(int h, const char* line) {
	if (h < 0 || h >= PLAT_LOGS || g_logs[h].fd < 0)
		return -1;
	size_t n = strlen(line);
	_KeFileSetOffset(g_logs[h].fd, g_logs[h].off);
	size_t w = _KeWriteFile(g_logs[h].fd, (void*)(uintptr_t)line, n);
	if (w != n) {
		_KeCloseFile(g_logs[h].fd);
		g_logs[h].fd = -1;
		return -1;
	}
	g_logs[h].off += w;
	return 0;
}

int src_drop(Src* s) {
	if (!s->store)
		return -1;
	/* a dummy argument: kernels before the fix refused DROP with NULL */
	uint64_t unused = 0;
	return _KeFileIoControl(s->fd, WSTORE_IOC_DROP, &unused);
}

int src_unmap(Src* s, uint64_t off, uint64_t len) {
	if (!s->store || !len)
		return -1;
	return map_pieces(s, WSTORE_IOC_UNMAP, off, off + len, NULL);
}

uint64_t src_pin_budget(Src* s) {
	if (!s->store || !s->info.map_base || s->info.pin_limit_frames <= 8)
		return 0;
	return (uint64_t)(s->info.pin_limit_frames - 8) * s->info.chunk_size;
}

int src_cache_info(Src* s, uint64_t* cache, uint64_t* chunk) {
	*cache = s->store ? s->info.cache_bytes : 0;
	*chunk = s->store ? s->info.chunk_size : 0;
	return s->store ? 0 : -1;
}

void src_print_info(Src* s) {
	if (!s->store) {
		out_printf("[llm] file, %llu MiB\n", (unsigned long long)(s->size >> 20));
		return;
	}
	out_printf("[llm] weight store \"%s\" on %s: %llu MiB, %llu KiB chunks; kernel cache %llu MiB\n",
		s->info.name, s->info.disk, (unsigned long long)(s->size >> 20),
		(unsigned long long)(s->info.chunk_size >> 10), (unsigned long long)(s->info.cache_bytes >> 20));
}

static int rd(Src* s, uint64_t off, uint64_t len, uint64_t buf, uint64_t* done);

/* --verify: every byte of the zero copy mapping against READ (whose data
 * the loader checked against the chunk checksums when it came off the disk):
 * proves the page tables, 2 MiB blocks and contiguous groups map the right
 * frames in the right order */
int src_verify_map(Src* s) {
	if (!s->store || !s->info.map_base) {
		out_printf("--verify needs /dev/wstoreN with mapping support\n");
		return 2;
	}
	const uint8_t* p = src_map(s, 0, s->size);
	if (!p) {
		out_printf("[verify] could not map the whole store (cache too small?)\n");
		return 1;
	}
	uint64_t blk = 0, pg = 0;
	src_map_layout(s, &blk, &pg);
	out_printf("[verify] mapped %llu MiB, comparing\n", (unsigned long long)(s->size >> 20));
	uint8_t* buf = (uint8_t*)malloc(WSTORE_READ_MAX);
	if (!buf)
		return 1;
	uint64_t bad = 0, first_bad = 0;
	for (uint64_t off = 0; off < s->size; off += WSTORE_READ_MAX) {
		uint64_t n = s->size - off < WSTORE_READ_MAX ? s->size - off : WSTORE_READ_MAX;
		if (!(off & ((64ull << 20) - 1)))
			out_printf("[verify] at %llu MiB\n", (unsigned long long)(off >> 20));
		if (rd(s, off, n, (uint64_t)(uintptr_t)buf, NULL) || memcmp(buf, p + off, n)) {
			if (!bad)
				first_bad = off;
			bad++;
		}
	}
	free(buf);
	src_unmap(s, 0, s->size);
	if (bad)
		out_printf("[verify] FAILED: %llu MiB windows differ, first at %llu\n", (unsigned long long)bad,
			(unsigned long long)first_bad);
	else
		out_printf("[verify] all %llu MiB identical (%llu MiB in 2 MiB blocks, %llu MiB in pages)\n",
			(unsigned long long)(s->size >> 20), (unsigned long long)(blk >> 20), (unsigned long long)(pg >> 20));
	return bad ? 1 : 0;
}

int src_io_stats(Src* s, uint64_t* bytes, uint64_t* wait_us) {
	WStoreStats st;
	if (!s->store || _KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st))
		return -1;
	*bytes = st.bytes_read;
	*wait_us = st.io_wait_us;
	return 0;
}

int src_map_layout(Src* s, uint64_t* block_bytes, uint64_t* page_bytes) {
	WStoreStats st;
	if (!s->store || _KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st))
		return -1;
	*block_bytes = st.map_bytes_block;
	*page_bytes = st.map_bytes_page;
	return 0;
}

void src_print_stats(Src* s) {
	if (!s->store)
		return;
	WStoreStats st;
	if (_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st))
		return;
	out_printf("[kernel] cache: hits %llu, misses %llu, evictions %llu, prefetches %llu; frames free %u lru %u pinned %u\n",
		(unsigned long long)st.hits, (unsigned long long)st.misses, (unsigned long long)st.evictions,
		(unsigned long long)st.prefetches, st.free_frames, st.lru_frames, st.pinned_frames);
	out_printf("[kernel] loader: %llu jobs (%llu lz4), %llu MiB read, io %llu ms, decode %llu ms, core %d\n",
		(unsigned long long)st.jobs, (unsigned long long)st.lz4_chunks, (unsigned long long)(st.bytes_read >> 20),
		(unsigned long long)(st.io_wait_us / 1000), (unsigned long long)(st.decode_us / 1000), st.loader_cpu);
	out_printf("[kernel] user reads %llu (%llu MiB), waits %llu, leases reclaimed %llu\n",
		(unsigned long long)st.user_reads, (unsigned long long)(st.user_bytes >> 20),
		(unsigned long long)st.user_waits, (unsigned long long)st.leases_reclaimed);
}

/* ---- --apitest: the /dev/wstoreN contract, including misuse ---- */

static int g_pass, g_fail;

static void check(int ok, const char* what) {
	out_printf("[apitest] %-58s %s\n", what, ok ? "ok" : "FAILED");
	if (ok)
		g_pass++;
	else
		g_fail++;
}

static int rd(Src* s, uint64_t off, uint64_t len, uint64_t buf, uint64_t* done) {
	WStoreReadReq r = { off, len, buf, 0 };
	int rc = _KeFileIoControl(s->fd, WSTORE_IOC_READ, &r);
	if (done)
		*done = r.done;
	return rc;
}

int src_apitest(Src* s) {
	if (!s->store) {
		out_printf("--apitest needs /dev/wstoreN\n");
		return 2;
	}
	WStoreStats st0, st;
	_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st0);
	out_printf("[apitest] leases reclaimed so far: %llu (a previous --apitest left one pin for exit)\n",
		(unsigned long long)st0.leases_reclaimed);

	uint64_t cs = s->info.chunk_size, size = s->info.model_size;
	check(cs && size && s->info.chunk_count == (size + cs - 1) / cs, "INFO is consistent");

	uint8_t* a = (uint8_t*)malloc(WSTORE_READ_MAX);
	uint8_t* b = (uint8_t*)malloc(WSTORE_READ_MAX);
	if (!a || !b)
		return 1;
	uint64_t done = 0;
	int rc = rd(s, 0, 64, (uint64_t)(uintptr_t)a, &done);
	int fake = (s->info.flags & XWS_FLAG_FAKE) != 0;
	check(rc == 0 && done == 64, "READ 64 bytes at offset 0");
	if (!fake)
		check(!memcmp(a, "GGUF", 4), "the store holds a GGUF file");

	/* across a chunk boundary == the two halves read separately */
	if (size > cs + 4096) {
		uint64_t off = cs - 1000;
		rc = rd(s, off, 3000, (uint64_t)(uintptr_t)a, &done);
		int r1 = rd(s, off, 1000, (uint64_t)(uintptr_t)b, NULL);
		int r2 = rd(s, cs, 2000, (uint64_t)(uintptr_t)(b + 1000), NULL);
		check(rc == 0 && done == 3000 && !r1 && !r2 && !memcmp(a, b, 3000), "READ across a chunk boundary");
	}
	uint64_t big = size < WSTORE_READ_MAX ? size : WSTORE_READ_MAX;
	rc = rd(s, 0, big, (uint64_t)(uintptr_t)a, &done);
	check(rc == 0 && done == big, "READ of WSTORE_READ_MAX bytes");
	if (fake) {
		/* compare whole chunks with the generator */
		int ok = 1;
		uint64_t chunks[3] = { 0, s->info.chunk_count / 2, s->info.chunk_count - 1 };
		for (int i = 0; i < 3 && ok; i++) {
			uint64_t c = chunks[i], off = c * cs, len = size - off < cs ? size - off : cs;
			if (len > WSTORE_READ_MAX)
				len = WSTORE_READ_MAX;
			ok = rd(s, off, len, (uint64_t)(uintptr_t)a, NULL) == 0;
			xws_fake_fill(s->info.fake_seed, c, b, len);
			ok = ok && !memcmp(a, b, len);
		}
		check(ok, "READ matches the fake model generator (first/middle/last)");
	}

	/* misuse: the kernel must refuse, not crash */
	check(rd(s, 0, WSTORE_READ_MAX + 1, (uint64_t)(uintptr_t)a, NULL) == WSTORE_EINVAL, "READ longer than WSTORE_READ_MAX -> EINVAL");
	check(rd(s, size, 1, (uint64_t)(uintptr_t)a, NULL) == WSTORE_EINVAL, "READ past the end -> EINVAL");
	check(rd(s, 0, 64, 0x10, NULL) == WSTORE_EFAULT, "READ into an unmapped user address -> EFAULT");
	check(rd(s, 0, 64, 0xFFFF800000000000ull, NULL) == WSTORE_EFAULT, "READ into a kernel address -> EFAULT");
	check(_KeFileIoControl(s->fd, WSTORE_IOC_READ, (void*)0x10) == WSTORE_EFAULT, "READ with an unmapped request -> EFAULT");
	check(_KeFileIoControl(s->fd, 0x57FF, a) == WSTORE_EINVAL, "unknown ioctl -> EINVAL");

	/* hints */
	WStoreRange r4 = { 0, 4 * cs < size ? 4 * cs : size };
	check(_KeFileIoControl(s->fd, WSTORE_IOC_PREFETCH, &r4) == 0, "PREFETCH 4 chunks");
	check(_KeFileIoControl(s->fd, WSTORE_IOC_COLD, &r4) == 0, "COLD 4 chunks");
	WStoreRange huge = { 0, size };
	if (s->info.chunk_count > WSTORE_RANGE_MAX_CHUNKS)
		check(_KeFileIoControl(s->fd, WSTORE_IOC_COLD, &huge) == WSTORE_EINVAL, "COLD over WSTORE_RANGE_MAX_CHUNKS -> EINVAL");

	/* pins are leases */
	WStoreRange p2 = { 0, 2 * cs < size ? 2 * cs : size };
	uint32_t pinned0 = 0;
	_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st);
	pinned0 = st.pinned_frames;
	check(_KeFileIoControl(s->fd, WSTORE_IOC_PIN, &p2) == 0, "PIN 2 chunks");
	_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st);
	check(st.pinned_frames == pinned0 + (p2.length > cs ? 2 : 1), "STATS shows them pinned");
	WStoreRange wrong = { cs, cs };
	check(_KeFileIoControl(s->fd, WSTORE_IOC_UNPIN, &wrong) == WSTORE_ENOENT, "UNPIN of a range never pinned -> ENOENT");
	check(_KeFileIoControl(s->fd, WSTORE_IOC_UNPIN, &p2) == 0, "UNPIN the lease");
	check(_KeFileIoControl(s->fd, WSTORE_IOC_UNPIN, &p2) == WSTORE_ENOENT, "UNPIN it twice -> ENOENT");
	_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st);
	check(st.pinned_frames == pinned0, "pins back to where they were");

	/* zero copy: the mapping shows the same bytes READ returns */
	if (s->info.map_base && size > 3 * cs) {
		WStoreRange m0 = { 0, 2 * cs }, m1 = { cs, 2 * cs };
		check(_KeFileIoControl(s->fd, WSTORE_IOC_MAP, &m0) == 0, "MAP chunks 0-1");
		const uint8_t* p = (const uint8_t*)(uintptr_t)s->info.map_base;
		int same = rd(s, cs - 2000, 4000, (uint64_t)(uintptr_t)a, NULL) == 0 && !memcmp(p + cs - 2000, a, 4000);
		check(same, "mapped bytes == READ bytes (across a chunk boundary)");
		check(_KeFileIoControl(s->fd, WSTORE_IOC_MAP, &m1) == 0, "MAP chunks 1-2 (overlapping lease)");
		check(_KeFileIoControl(s->fd, WSTORE_IOC_UNMAP, &m0) == 0, "UNMAP chunks 0-1");
		/* chunk 1 is still covered by the second lease: still readable */
		same = rd(s, cs, 4096, (uint64_t)(uintptr_t)a, NULL) == 0 && !memcmp(p + cs, a, 4096) &&
			rd(s, 2 * cs, 4096, (uint64_t)(uintptr_t)a, NULL) == 0 && !memcmp(p + 2 * cs, a, 4096);
		check(same, "chunk shared with another lease stays mapped");
		check(_KeFileIoControl(s->fd, WSTORE_IOC_UNMAP, &m0) == WSTORE_ENOENT, "UNMAP it again -> ENOENT");
		check(_KeFileIoControl(s->fd, WSTORE_IOC_UNMAP, &m1) == 0, "UNMAP chunks 1-2");
		/* 2 MiB blocks: 16 chunks (with 256 KiB chunks, two blocks when the
		 * frames line up), a second lease inside the first block, then the
		 * big lease goes: the block is cleared whole and the second lease's
		 * chunks must come back as pages */
		uint64_t nb = (2ull << 20) / cs * 2;
		if (cs <= (2ull << 20) && nb <= WSTORE_MAP_MAX_CHUNKS && size > (nb + 1) * cs) {
			WStoreRange bm = { 0, nb * cs }, in = { 4 * cs < (2ull << 20) ? (2ull << 20) - 2 * cs : cs, cs };
			WStoreStats b0, b1;
			_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &b0);
			check(_KeFileIoControl(s->fd, WSTORE_IOC_MAP, &bm) == 0, "MAP 4 MiB (2 MiB blocks where frames line up)");
			_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &b1);
			out_printf("[apitest] info: %llu KiB of it mapped as blocks\n",
				(unsigned long long)((b1.map_bytes_block - b0.map_bytes_block) >> 10));
			same = 1;
			for (uint64_t off = 0; off + 4096 <= nb * cs && same; off += cs / 2)
				same = rd(s, off, 4096, (uint64_t)(uintptr_t)a, NULL) == 0 && !memcmp(p + off, a, 4096);
			check(same, "4 MiB mapping == READ bytes");
			check(_KeFileIoControl(s->fd, WSTORE_IOC_MAP, &in) == 0, "MAP one chunk inside the first block (overlap)");
			check(_KeFileIoControl(s->fd, WSTORE_IOC_UNMAP, &bm) == 0, "UNMAP the 4 MiB lease");
			same = rd(s, in.offset, 4096, (uint64_t)(uintptr_t)a, NULL) == 0 && !memcmp(p + in.offset, a, 4096) &&
				rd(s, in.offset + cs - 4096, 4096, (uint64_t)(uintptr_t)a, NULL) == 0 &&
				!memcmp(p + in.offset + cs - 4096, a, 4096);
			check(same, "chunk of the other lease still mapped after its block went");
			check(_KeFileIoControl(s->fd, WSTORE_IOC_UNMAP, &in) == 0, "UNMAP the inner lease");
		}
		if (s->info.chunk_count > WSTORE_MAP_MAX_CHUNKS) {
			WStoreRange big = { 0, (uint64_t)(WSTORE_MAP_MAX_CHUNKS + 1) * cs };
			check(_KeFileIoControl(s->fd, WSTORE_IOC_MAP, &big) == WSTORE_EINVAL, "MAP over WSTORE_MAP_MAX_CHUNKS -> EINVAL");
		}
		_KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st);
		check(st.pinned_frames == pinned0, "mapping pins all released");
	}

	/* leave leases held: process exit must release them */
	WStoreRange keep = { 0, cs < size ? cs : size };
	check(_KeFileIoControl(s->fd, WSTORE_IOC_PIN, &keep) == 0, "PIN one chunk and exit holding it");
	if (s->info.map_base)
		check(_KeFileIoControl(s->fd, WSTORE_IOC_MAP, &keep) == 0, "MAP one chunk and exit holding it");

	out_printf("[apitest] %d passed, %d failed\n", g_pass, g_fail);
	free(a);
	free(b);
	return g_fail ? 1 : 0;
}

/* --maptest-write: map a chunk, then write to it. The mapping is read only:
 * the kernel must kill this process, and its exit must still release the
 * mapping lease (the parent checks) */
int src_maptest_write(Src* s) {
	WStoreRange r = { 0, s->info.chunk_size < s->size ? s->info.chunk_size : s->size };
	if (!s->store || !s->info.map_base || _KeFileIoControl(s->fd, WSTORE_IOC_MAP, &r)) {
		out_printf("[maptest] cannot map\n");
		return 2;
	}
	volatile uint8_t* p = (volatile uint8_t*)(uintptr_t)s->info.map_base;
	out_printf("[maptest] mapped; reading %02x, now writing (this process should be killed)\n", p[0]);
	p[0] = 0x55;
	out_printf("[maptest] FAILED: the write to a read-only mapping went through\n");
	return 1;
}

uint64_t src_leases_reclaimed(Src* s) {
	WStoreStats st;
	if (!s->store || _KeFileIoControl(s->fd, WSTORE_IOC_STATS, &st))
		return 0;
	return st.leases_reclaimed;
}

/* --serial: whole lines to the kernel serial console (_KePrint, open to
 * every process; /dev/kmsg is not) */
void plat_mirror(const char* buf, size_t n) {
	static char line[256];
	static size_t used;
	for (size_t i = 0; i < n; i++) {
		if (buf[i] != '\r' && buf[i] != '\n')
			line[used++] = buf[i];
		if (buf[i] == '\n' || used == sizeof(line) - 1) {
			line[used] = 0;
			_KePrint("%s\r\n", line);
			used = 0;
		}
	}
}

/* the shell's spawn sequence: console as stdio, load, wait */
int plat_run_self(const char* model, const char* arg, const char* arg2) {
	int pid = _KeCreateProcess(0, (char*)"llmchat");
	if (pid < 0)
		return -1;
	_KeSetFileToProcess(XENEVA_STDIN, XENEVA_STDIN, pid);
	_KeSetFileToProcess(XENEVA_STDOUT, XENEVA_STDOUT, pid);
	_KeSetFileToProcess(XENEVA_STDERR, XENEVA_STDERR, pid);
	char* argv[3] = { (char*)model, (char*)arg, (char*)arg2 };
	if (_KeProcessLoadExec(pid, (char*)"/llmchat.exe", arg2 ? 3 : 2, argv) != 0)
		return -1;
	_KeProcessWaitForTermination(pid);
	return 0;
}

/* the generic counter directly (EL0 may read it): microsecond exact and no
 * syscall. The kernel's clock is the same counter, sampled each tick */
uint64_t plat_us(void) {
	return xe_counter_us();
}

void plat_sleep_ms(uint32_t ms) { _KeProcessSleep(ms); }

/* ---- --serve sockets (the kernel's TCP: -AU_ERR_EAGAIN == -EAGAIN) ---- */

int plat_tcp_listen(int port) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	a.sin_addr.s_addr = INADDR_ANY;
	if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(fd, 8) != 0) {
		_KeCloseFile(fd);
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
	return fd;
}

int plat_tcp_accept(int lfd) {
	sockaddr_in peer;
	socklen_t len = sizeof(peer);
	int fd = accept(lfd, (sockaddr*)&peer, &len);
	if (fd < 0)
		return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));   /* children start blocking */
	setsockopt(fd, IPPROTOCOL_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

long plat_tcp_recv(int fd, void* buf, size_t n) {
	long r = (long)recvfrom(fd, buf, n, 0, NULL, NULL);
	return r == -EAGAIN ? PLAT_AGAIN : r;
}

long plat_tcp_send(int fd, const void* buf, size_t n) {
	iovec iov;
	iov.iov_base = (void*)buf;
	iov.iov_len = n;
	msghdr m;
	memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	long r = (long)sendmsg(fd, &m, 0);
	return (r == -EAGAIN || r == 0) ? PLAT_AGAIN : r;
}

void plat_tcp_close(int fd) { _KeCloseFile(fd); }

/* the kernel checks the address before the handshake: a started connect
 * is polled by calling connect again with the same address (maibrad) */
int plat_tcp_connect(uint32_t ip, int port, uint32_t timeout_ms) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
	sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	a.sin_addr.s_addr = ip;
	uint64_t t0 = plat_us();
	for (;;) {
		int rc = connect(fd, (sockaddr_*)&a, sizeof(a));
		if (rc == 0 || rc == -EISCONN)
			break;
		if ((rc != -EINPROGRESS && rc != -EALREADY) || plat_us() - t0 > (uint64_t)timeout_ms * 1000u) {
			_KeCloseFile(fd);
			return -1;
		}
		_KeProcessSleep(5);
	}
	setsockopt(fd, IPPROTOCOL_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

int plat_udp_open(int port) {
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0)
		return -1;
	if (port) {
		sockaddr_in a;
		memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_port = htons((uint16_t)port);
		a.sin_addr.s_addr = INADDR_ANY;
		if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
			_KeCloseFile(fd);
			return -1;
		}
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_NONBLOCK, &one, sizeof(one));
	return fd;
}

long plat_udp_send(int fd, uint32_t ip, int port, const void* buf, size_t n) {
	sockaddr_in to;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons((uint16_t)port);
	to.sin_addr.s_addr = ip;
	return (long)sendto(fd, buf, n, 0, (struct sockaddr*)&to, sizeof(to));
}

long plat_udp_recv(int fd, void* buf, size_t n, uint32_t* from_ip) {
	sockaddr_in from;
	socklen_t fl = sizeof(from);
	memset(&from, 0, sizeof(from));
	long r = (long)recvfrom(fd, buf, n, 0, (struct sockaddr*)&from, &fl);
	if (r <= 0)
		return r == 0 || r == -EAGAIN ? PLAT_AGAIN : r;
	if (from_ip)
		*from_ip = from.sin_addr.s_addr;
	return r;
}

/* Wi-Fi first, then the wired interfaces the boards have */
int plat_ipv4(char* buf, int cap) {
	static const char* const ifs[] = { "/dev/net/wlan0", "/dev/net/eth0", "/dev/net/virtio-net" };
	for (unsigned i = 0; i < sizeof(ifs) / sizeof(ifs[0]); i++) {
		int fd = _KeOpenFile((char*)ifs[i], FILE_OPEN_READ_ONLY);
		if (fd < 0)
			continue;
		uint32_t a = 0;
		int r = _KeFileIoControl(fd, NET_GET_IPV4_ADDRESS, &a);
		_KeCloseFile(fd);
		if (r == 0 && a) {
			snprintf(buf, (size_t)cap, "%u.%u.%u.%u", a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0xFF, a >> 24);
			return 1;
		}
	}
	return 0;
}

int plat_read_file(const char* path, char* buf, int cap) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return -1;
	int got = 0;
	while (got < cap) {
		size_t n = _KeReadFile(fd, buf + got, (size_t)(cap - got));
		if (!n || n > (size_t)(cap - got))
			break;
		got += (int)n;
	}
	_KeCloseFile(fd);
	return got;
}

/* the cores /cores.cnf reserved, ascending */
static int iso_cores(int* cores) {
	uint32_t mask = _KeCpuGetIsolated();
	int n = 0;
	for (int c = 0; c < 32; c++)
		if (mask & (1u << c))
			cores[n++] = c;
	return n;
}

int plat_isolated_cores(void) {
	int cores[32];
	return iso_cores(cores);
}

/* thread i runs alone on isolated core i: one bound thread per core lets
 * the kernel stop that core's scheduler tick. Threads beyond the isolated
 * cores (-T) go to core 0, which keeps the system's own work */
int plat_bind_thread(int index) {
	int cores[32];
	int n = iso_cores(cores);
	if (!n)
		return -1;
	return _KeThreadSetAffinity(index < n ? cores[index] : 0);
}

/* the desktop compositor runs on core 0 */
static int desktop_running(void) {
	static XEProcessList list[96];
	int n = _KeGetNumProcessCount();
	if (n > 96)
		n = 96;
	memset(list, 0, sizeof(list));
	if (n <= 0 || _KeProcessFetch(list, n) != 0)
		return 1;
	for (int i = 0; i < n; i++)
		if (!strncmp(list[i].name, "deodhai", 7))
			return 1;
	return 0;
}

/* one thread per isolated core, plus core 0 when no desktop runs (console
 * only images): matmul rows are claimed dynamically, so the system's own
 * work on core 0 only takes rows away from that one thread. Without
 * reserved cores leave one for the desktop */
int plat_default_threads(void) {
	int n = plat_isolated_cores();
	if (n <= 0)
		return 3;
	return desktop_running() ? n : n + 1;
}

#define ISO_MAX_CPUS 8
static XECpuStats iso_prev[ISO_MAX_CPUS];
static int iso_prev_n;

void plat_iso_mark(void) {
	iso_prev_n = _KeGetCPUStats(iso_prev, ISO_MAX_CPUS);
}

int plat_iso_report(char* buf, int cap) {
	XECpuStats now[ISO_MAX_CPUS];
	uint32_t mask = _KeCpuGetIsolated();
	int n = _KeGetCPUStats(now, ISO_MAX_CPUS);
	if (!mask || n <= 0 || n != iso_prev_n)
		return -1;
	int len = 0;
	buf[0] = 0;
	for (int i = 0; i < n && len < cap; i++) {
		if (now[i].cpu >= 32 || !(mask & (1u << now[i].cpu)))
			continue;
		len += snprintf(buf + len, (size_t)(cap - len), "%scpu%u: %llu timer irqs, %llu switches%s", len ? "; " : "",
			now[i].cpu, (unsigned long long)(now[i].timer_irqs - iso_prev[i].timer_irqs),
			(unsigned long long)(now[i].context_switches - iso_prev[i].context_switches),
			(now[i].online & XE_CPU_NOTICK) ? ", tick off" : "");
	}
	return len;
}

/* /dev/rpifw answers every read with the whole line: read once */
/* HTTPS through XEClib's mbedtls client (Ports/mbedtls/port/https.h; the
 * CA bundle is built in, the clock must be right: ntpd) */
int plat_http_get(const char* url, char* buf, int cap) {
	xe_http_response r;
	memset(&r, 0, sizeof(r));
	int rc = xe_http_get(url, "GET", "llmchat/xeneva", &r, (size_t)(cap - 1));
	int n = -1;
	if (rc == 0 && r.body && r.body_len > 0) {
		n = r.body_len < (size_t)(cap - 1) ? (int)r.body_len : cap - 1;
		memcpy(buf, r.body, (size_t)n);
		buf[n] = 0;
	} else {
		out_printf("[web] fetch failed: %s\n", r.error[0] ? r.error : "no body");
	}
	xe_http_response_free(&r);
	return n;
}

int plat_fw_status(char* buf, int cap) {
	if (cap < 2)
		return -1;
	int fd = _KeOpenFile((char*)"/dev/rpifw", FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return -1;
	size_t got = _KeReadFile(fd, buf, (size_t)(cap - 1));
	_KeCloseFile(fd);
	int n = got > (size_t)(cap - 1) ? 0 : (int)got;
	if (n <= 0)
		return -1;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		n--;
	buf[n] = '\0';
	return n;
}

const char* plat_default_model(void) { return "/dev/wstore0"; }

int plat_readline(char* buf, int cap) {
	int n = 0;
	for (;;) {
		char c = 0;
		size_t got = _KeReadFile(XENEVA_STDIN, &c, 1);
		if (got == 0 || got == (size_t)-1) {
			_KeProcessSleep(10);
			continue;
		}
		if (c == '\r' || c == '\n') {
			out_printf("\n");
			fflush(stdout);
			buf[n] = 0;
			return n;
		}
		if (c == 0x0E || c == 8 || c == 127) {   /* backspace (console sends 0x0E) */
			if (n > 0) {
				n--;
				out_printf("%c", c);
				fflush(stdout);
			}
			continue;
		}
		if (c == 4 && n == 0)   /* Ctrl+D on an empty line */
			return -1;
		if ((unsigned char)c >= 32 && n + 1 < cap) {
			buf[n++] = c;
			out_printf("%c", c);
			fflush(stdout);
		}
	}
}
