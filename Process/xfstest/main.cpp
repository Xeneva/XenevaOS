/**
* BSD 2-Clause License
*
* Copyright (c) 2022 - 2026, Manas Kamal Choudhury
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
 * Process/xfstest/main.cpp -- userspace end-to-end test and benchmark for the
 * XFS driver.  Results go to /dev/kmsg so the host gate can assert them
 * from the serial log without a console fd.
 */

#include <_xeneva.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_kefile.h>
#include <sys/_keproc.h>
#include <sys/mman.h>

static int g_ok;
static int g_bad;
static int g_kmsg = -1;
static char g_manifest[262144];
static unsigned char g_big_read[2 * 1024 * 1024];

static const char* g_named[] = {
	"symshort", "symlong", "sparse.bin", "fragmented.bin", "hardlink", "ag1.bin"
};
static int g_named_seen[6];
static int g_named_ok[6];

static void emit(const char* line) {
	printf("%s", line);
	if (g_kmsg < 0)
		g_kmsg = _KeOpenFile((char*)"/dev/kmsg", FILE_OPEN_WRITE);
	if (g_kmsg >= 0)
		_KeWriteFile(g_kmsg, (void*)line, strlen(line));
}

static void pass(const char* what) {
	char line[160];
	g_ok++;
	snprintf(line, sizeof(line), "[xfstest] PASS %s\n", what);
	emit(line);
}

static void fail(const char* what, const char* detail) {
	char line[192];
	g_bad++;
	snprintf(line, sizeof(line), "[xfstest] FAIL %s (%s)\n", what, detail ? detail : "");
	emit(line);
}

static int read_all(const char* path, char* buf, int cap) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return -1;
	int got = 0;
	while (got < cap - 1) {
		int n = _KeReadFile(fd, buf + got, cap - 1 - got);
		if (n <= 0)
			break;
		got += n;
	}
	_KeCloseFile(fd);
	buf[got] = 0;
	return got;
}

static int verify_file(const char* mount, const char* path, unsigned long size,
					   unsigned long want_fnv) {
	char full[160];
	snprintf(full, sizeof(full), "/%s/%s", mount, path);
	int fd = _KeOpenFile(full, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return 0;
	unsigned char buf[4096];
	uint32_t h = 2166136261U;
	unsigned long total = 0;
	for (;;) {
		int n = _KeReadFile(fd, buf, sizeof(buf));
		if (n < 0) {
			_KeCloseFile(fd);
			return 0;
		}
		if (n == 0)
			break;
		/* FNV-1a continues across read chunks. */
		for (int i = 0; i < n; i++)
			h = (h ^ buf[i]) * 16777619U;
		total += (unsigned long)n;
	}
	_KeCloseFile(fd);
	return total == size && h == (uint32_t)want_fnv;
}

static int verify_dir(const char* mount, const char* path, int want) {
	char full[160];
	snprintf(full, sizeof(full), "/%s/%s", mount, path);
	int dfd = _KeOpenDir(full);
	if (dfd < 0)
		return 0;
	XEDirectoryEntry ent;
	memset(&ent, 0, sizeof(ent));
	int items = 0;
	int guard = want + 64;
	while (guard-- > 0) {
		int code = _KeReadDir(dfd, &ent);
		if (code == -1 || ent.index == -1)
			break;
		if (strcmp(ent.filename, ".") != 0 && strcmp(ent.filename, "..") != 0)
			items++;
	}
	_KeCloseFile(dfd);
	return items == want;
}

static int verify_named(const char* mount, const char* path) {
	char full[160];
	snprintf(full, sizeof(full), "/%s/%s", mount, path);
	int fd = _KeOpenFile(full, FILE_OPEN_READ_ONLY);
	if (fd < 0)
		return 0;
	unsigned char buf[512];
	int n = _KeReadFile(fd, buf, sizeof(buf));
	_KeCloseFile(fd);
	return n > 0;
}

static constexpr int bench_runs = 5;

/* The syscall clock is sampled at timer interrupts. Read the counter
 * directly so I/O that spans a delayed tick is still timed correctly. */
static uint64_t bench_ticks() {
	uint64_t ticks;
	__asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(ticks) :: "memory");
	return ticks;
}

static uint64_t bench_elapsed_us(uint64_t start, uint64_t end) {
	uint64_t freq;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
	return (end - start) * 1000000ULL / freq;
}

static void test_bench(const char* mount) {
	char path[96];
	snprintf(path, sizeof(path), "/%s/bench.bin", mount);
	int probe = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	if (probe < 0) {
		fail("bench open", "bench.bin missing");
		return;
	}
	XEFileStatus st;
	memset(&st, 0, sizeof(st));
	int src = _KeFileStat(probe, &st);
	_KeCloseFile(probe);
	if (src < 0 || st.size == 0) {
		fail("bench stat", "failed");
		return;
	}

	alignas(4096) static unsigned char buf[1024 * 1024];
	memset(buf, 0, sizeof(buf));
	for (int run = 0; run < bench_runs; run++) {
		int fd = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
		if (fd < 0) {
			fail("bench open", "failed");
			return;
		}
		size_t total = 0;
		uint64_t t0 = bench_ticks();
		while (total < st.size) {
			size_t chunk = st.size - total;
			if (chunk > sizeof(buf))
				chunk = sizeof(buf);
			int n = _KeReadFile(fd, buf, chunk);
			if (n <= 0)
				break;
			total += (size_t)n;
		}
		uint64_t t1 = bench_ticks();
		_KeCloseFile(fd);
		uint64_t us = bench_elapsed_us(t0, t1);
		uint64_t mibps = us ? ((uint64_t)total * 1000000ULL) /
								 (us * 1024ULL * 1024ULL) : 0;
		char line[192];
		snprintf(line, sizeof(line),
				 "[xfsbench] run %d bytes %d us %d mibps %d\n",
				 run, (int)total, (int)us, (int)mibps);
		emit(line);
		if (total != st.size) {
			fail("bench bytes", "short read");
		} else {
			pass("bench read");
			int content_ok = total >= sizeof(buf);
			for (int i = 0; i < 4096 && content_ok; i++)
				if (buf[i] != (unsigned char)((i * 29 + 11) & 0xFF))
					content_ok = 0;
			if (content_ok)
				pass("bench content");
			else
				fail("bench content", "pattern mismatch");
		}
	}
}

static void test_bench_write(const char* mount) {
	char path[96];
	snprintf(path, sizeof(path), "/%s/bench.bin", mount);
	int probe = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	if (probe < 0) {
		fail("bench write open", "bench.bin missing");
		return;
	}
	XEFileStatus st;
	memset(&st, 0, sizeof(st));
	int src = _KeFileStat(probe, &st);
	_KeCloseFile(probe);
	if (src < 0 || st.size == 0) {
		fail("bench write stat", "failed");
		return;
	}

	alignas(4096) static unsigned char buf[1024 * 1024];
	memset(buf, 0xA7, sizeof(buf));
	for (int run = 0; run < bench_runs; run++) {
		int fd = _KeOpenFile(path, FILE_OPEN_WRITE);
		if (fd < 0) {
			fail("bench write open", "open for write failed");
			return;
		}
		if (_KeFileSetOffset(fd, 0) < 0) {
			_KeCloseFile(fd);
			fail("bench write seek", "failed");
			return;
		}
		size_t total = 0;
		uint64_t t0 = bench_ticks();
		while (total < st.size) {
			size_t chunk = st.size - total;
			if (chunk > sizeof(buf))
				chunk = sizeof(buf);
			int n = _KeWriteFile(fd, buf, chunk);
			if (n <= 0)
				break;
			total += (size_t)n;
		}
		uint64_t t1 = bench_ticks();
		int sync_rc = _KeFileIoControl(fd, FILE_IOCTL_SYNC, NULL);
		uint64_t t2 = bench_ticks();
		_KeCloseFile(fd);
		uint64_t us = bench_elapsed_us(t0, t1);
		uint64_t mibps100 = us ? ((uint64_t)total * 100000000ULL) /
									(us * 1024ULL * 1024ULL) : 0;
		char line[192];
		snprintf(line, sizeof(line),
				 "[xfsbench-write] run %d bytes %d us %d mibps %d.%02d\n",
				 run, (int)total, (int)us, (int)(mibps100 / 100),
				 (int)(mibps100 % 100));
		emit(line);
		snprintf(line, sizeof(line), "[xfsbench-sync] run %d us %d rc %d\n",
				 run, (int)bench_elapsed_us(t1, t2), sync_rc);
		emit(line);
		if (sync_rc != 0)
			fail("bench write sync", "backing device flush failed");
		if (total != st.size)
			fail("bench write bytes", "short write");
		else
			pass("bench write");
	}

	int check = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	unsigned char got[4096];
	int first = -1, mid = -1, last = -1;
	if (check >= 0) {
		first = _KeReadFile(check, got, sizeof(got));
		if (first == (int)sizeof(got) && memcmp(got, buf, sizeof(got)) != 0)
			first = -1;
		if (_KeFileSetOffset(check, st.size / 2) >= 0) {
			mid = _KeReadFile(check, got, sizeof(got));
			if (mid == (int)sizeof(got) &&
				memcmp(got, buf, sizeof(got)) != 0)
				mid = -1;
		}
		if (_KeFileSetOffset(check, st.size - sizeof(got)) >= 0) {
			last = _KeReadFile(check, got, sizeof(got));
			if (last == (int)sizeof(got) &&
				memcmp(got, buf, sizeof(got)) != 0)
				last = -1;
		}
		_KeCloseFile(check);
	}
	if (first == (int)sizeof(got) && mid == (int)sizeof(got) &&
		last == (int)sizeof(got))
		pass("bench write data");
	else
		fail("bench write data", "first/mid/last block mismatch");
}

static void test_write(const char* mount) {
	char path[96];
	snprintf(path, sizeof(path), "/%s/writable.bin", mount);
	int fd = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	if (fd < 0) {
		fail("write open", "writable.bin missing");
		return;
	}
	XEFileStatus st;
	memset(&st, 0, sizeof(st));
	if (_KeFileStat(fd, &st) < 0 || st.size < 16384) {
		_KeCloseFile(fd);
		fail("write size", "too small");
		return;
	}
	unsigned char original[4096];
	int pre = _KeReadFile(fd, original, sizeof(original));
	int pre_next = _KeReadFile(fd, original, sizeof(original));
	_KeCloseFile(fd);
	if (pre != (int)sizeof(original) || pre_next != (int)sizeof(original)) {
		fail("write pre-read", "short read");
		return;
	}

	static unsigned char pattern[8192];
	memset(pattern, 0xA5, 4096);
	memset(pattern + 4096, 0x96, 4096);
	fd = _KeOpenFile(path, FILE_OPEN_WRITE);
	if (fd < 0) {
		fail("write open", "open for write failed");
		return;
	}
	size_t wrote = _KeWriteFile(fd, pattern, sizeof(pattern));
	int sync_rc = _KeFileIoControl(fd, FILE_IOCTL_SYNC, NULL);
	_KeCloseFile(fd);
	if (wrote != sizeof(pattern)) {
		fail("in-place write cached blocks", "short write");
		return;
	}
	if (sync_rc == 0 && _KeFileIoControl(INT32_MAX, FILE_IOCTL_SYNC, NULL) < 0)
		pass("backing device sync");
	else
		fail("backing device sync", "flush failed or invalid descriptor succeeded");
	fd = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	unsigned char got[4096];
	int n = fd >= 0 ? _KeReadFile(fd, got, sizeof(got)) : -1;
	bool batch_ok = n == (int)sizeof(got) &&
		memcmp(got, pattern, sizeof(got)) == 0 &&
		_KeReadFile(fd, got, sizeof(got)) == sizeof(got) &&
		memcmp(got, pattern + sizeof(got), sizeof(got)) == 0;
	if (fd >= 0)
		_KeCloseFile(fd);
	if (batch_ok)
		pass("in-place write cached blocks");
	else
		fail("in-place write cached blocks", "content mismatch");

	memset(pattern, 0x5A, 512);
	fd = _KeOpenFile(path, FILE_OPEN_WRITE);
	if (fd < 0) {
		fail("write second open", "failed");
		return;
	}
	_KeFileSetOffset(fd, 8192);
	wrote = _KeWriteFile(fd, pattern, 512);
	_KeCloseFile(fd);
	if (wrote != 512) {
		fail("write second block", "short write");
		return;
	}
	fd = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	_KeFileSetOffset(fd, 8192);
	memset(got, 0, sizeof(got));
	n = fd >= 0 ? _KeReadFile(fd, got, 512) : -1;
	if (fd >= 0)
		_KeCloseFile(fd);
	if (n == 512 && memcmp(got, pattern, 512) == 0)
		pass("in-place write mid-file");
	else
		fail("in-place write mid-file", "content mismatch");

	char created[96];
	snprintf(created, sizeof(created), "/%s/newfile", mount);
	fd = _KeOpenFile(created, FILE_OPEN_CREAT | FILE_OPEN_WRITE);
	if (fd < 0) {
		fail("create file", "open/create failed");
		return;
	}
	memset(pattern, 0xC3, 512);
	wrote = _KeWriteFile(fd, pattern, 512);
	_KeCloseFile(fd);
	if (wrote != 512) {
		fail("create file write", "short write");
		return;
	}
	fd = _KeOpenFile(created, FILE_OPEN_READ_ONLY);
	memset(got, 0, sizeof(got));
	n = fd >= 0 ? _KeReadFile(fd, got, 512) : -1;
	if (fd >= 0)
		_KeCloseFile(fd);
	if (n == 512 && memcmp(got, pattern, 512) == 0)
		pass("created file write");
	else
		fail("created file write", "content mismatch");

	/* Writing beyond EOF inside an allocated extent must zero the gap. */
	fd = _KeOpenFile(created, FILE_OPEN_WRITE);
	if (fd < 0 ||
		_KeFileSetOffset(fd, 2048) < 0) {
		if (fd >= 0)
			_KeCloseFile(fd);
		fail("seek gap write", "open/seek failed");
		return;
	}
	memset(pattern, 0x3C, 512);
	wrote = _KeWriteFile(fd, pattern, 512);
	_KeCloseFile(fd);
	fd = _KeOpenFile(created, FILE_OPEN_READ_ONLY);
	memset(got, 0, sizeof(got));
	n = fd >= 0 ? _KeFileSetOffset(fd, 0) : -1;
	if (n == 0)
		n = _KeReadFile(fd, got, 2560);
	if (fd >= 0)
		_KeCloseFile(fd);
	int gap_ok = wrote == 512 && n == 2560;
	for (int i = 0; i < 2560 && gap_ok; i++) {
		unsigned char want = 0;
		if (i < 512)
			want = 0xC3;
		else if (i >= 2048)
			want = 0x3C;
		if (got[i] != want)
			gap_ok = 0;
	}
	if (gap_ok)
		pass("seek gap preserves surrounding data");
	else
		fail("seek gap preserves surrounding data", "gap or neighbours wrong");
}

static void test_partial_write(const char* mount) {
	const int page = 4096;
	const int prefix = 257;
	const int length = prefix - 2;
	const int offset = 3 * page;
	char path[96];
	snprintf(path, sizeof(path), "/%s/writable.bin", mount);
	int reader = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	int writer = _KeOpenFile(path, FILE_OPEN_WRITE);
	unsigned char original[prefix], got[prefix];
	unsigned char* region = (unsigned char*)_KeMemMap(
		NULL, 2 * page, 0, 0, MEMMAP_NO_FILEDESC, 0);
	bool ok = reader >= 0 && writer >= 0 && region &&
		_KeFileSetOffset(reader, offset) >= 0 &&
		_KeReadFile(reader, original, sizeof(original)) == sizeof(original) &&
		_KeFileSetOffset(writer, offset) >= 0;
	if (region) {
		_KeMemUnmap(region + page, page);
		if (ok) {
			unsigned char* src = region + page - prefix;
			for (int i = 0; i < prefix; i++)
				src[i] = original[i] ^ 0xFF;
			/* The failed copy must neither write its prefix nor advance the cursor. */
			size_t fault = _KeWriteFile(writer, src, page);
			size_t valid = _KeWriteFile(writer, src, length);
			ok = fault == 0 && valid == length &&
				_KeFileSetOffset(reader, offset) >= 0 &&
				_KeReadFile(reader, got, sizeof(got)) == sizeof(got) &&
				memcmp(got, src, length) == 0 &&
				memcmp(got + length, original + length, prefix - length) == 0;
		}
		_KeMemUnmap(region, page);
	}
	if (reader >= 0)
		_KeCloseFile(reader);
	if (writer >= 0)
		_KeCloseFile(writer);
	if (ok)
		pass("partial write usercopy");
	else
		fail("partial write usercopy", "fault modified file or unaligned retry failed");
}

static void test_baddir(const char* mount) {
	char full[96];
	snprintf(full, sizeof(full), "/%s/medium", mount);
	int dfd = _KeOpenDir(full);
	if (dfd < 0) {
		fail("baddir: open medium", "open failed");
		return;
	}
	XEDirectoryEntry ent;
	memset(&ent, 0, sizeof(ent));
	int code = _KeReadDir(dfd, &ent);
	_KeCloseFile(dfd);
	if (code == -1 || ent.index == -1)
		pass("baddir: corrupt directory rejected");
	else
		fail("baddir: corrupt directory rejected", "readdir succeeded");
}

static void test_readonly(const char* mount) {
	char path[96];
	snprintf(path, sizeof(path), "/%s/hello.txt", mount);
	int fd = _KeOpenFile(path, FILE_OPEN_WRITE);
	if (fd < 0) {
		fail("read-only open", "open for write failed");
		return;
	}
	char byte = 'X';
	size_t ro_wrote = _KeWriteFile(fd, &byte, 1);
	_KeCloseFile(fd);
	if (ro_wrote == 0)
		pass("read-only write returned 0");
	else
		fail("read-only write returned 0", "reported bytes written");

	fd = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	char buf[32];
	memset(buf, 0, sizeof(buf));
	int n = fd >= 0 ? _KeReadFile(fd, buf, sizeof(buf) - 1) : -1;
	if (fd >= 0)
		_KeCloseFile(fd);
	if (n >= 0 && memcmp(buf, "hello xfs\n", 10) == 0)
		pass("read-only content unchanged");
	else
		fail("read-only content unchanged", "content changed");

	char newpath[96];
	snprintf(newpath, sizeof(newpath), "/%s/newfile", mount);
	int nf = _KeOpenFile(newpath, FILE_OPEN_CREAT | FILE_OPEN_WRITE);
	if (nf < 0)
		pass("read-only create rejected");
	else {
		_KeCloseFile(nf);
		fail("read-only create rejected", "create succeeded");
	}
}

static void test_manifest(const char* mount, const char* id) {
	char mpath[96];
	snprintf(mpath, sizeof(mpath), "/%s/manifest.txt", mount);
	int mlen = read_all(mpath, g_manifest, sizeof(g_manifest));
	if (mlen <= 0) {
		fail("manifest", "open/read failed");
		return;
	}
	if (mlen >= (int)sizeof(g_manifest) - 1) {
		fail("manifest", "too large");
		return;
	}
	if (!strstr(g_manifest, "#END\n")) {
		fail("manifest", "truncated");
		return;
	}

	char* save = NULL;
	char* line = strtok_r(g_manifest, "\n", &save);
	while (line) {
		/* Strip CR from fixtures generated on other hosts. */
		int ll = strlen(line);
		while (ll > 0 && line[ll - 1] == '\r')
			line[--ll] = 0;
		char* sp = NULL;
		char* a = strtok_r(line, "\t", &sp);
		if (a && strcmp(a, "dir") == 0) {
			char* dp = strtok_r(NULL, "\t", &sp);
			char* dc = dp ? strtok_r(NULL, "\t", &sp) : NULL;
			if (dp && dc) {
				int want = atoi(dc);
				if (!verify_dir(mount, dp, want)) {
					char what[192];
					snprintf(what, sizeof(what), "dir %s count %d", dp, want);
					fail(what, "count/readdir mismatch");
				}
			}
		} else if (a) {
			char* sz = strtok_r(NULL, "\t", &sp);
			char* fv = sz ? strtok_r(NULL, "\t", &sp) : NULL;
			char* ty = fv ? strtok_r(NULL, "\t", &sp) : NULL;
			if (sz && fv && ty) {
				unsigned long size = strtoul(sz, NULL, 10);
				unsigned long cf = strtoul(fv, NULL, 16);
				int ok = verify_file(mount, a, size, cf);
				for (int i = 0; i < 6; i++) {
					if (strcmp(a, g_named[i]) == 0) {
						g_named_seen[i] = 1;
						g_named_ok[i] = ok;
					}
				}
				if (!ok) {
					char what[192];
					snprintf(what, sizeof(what), "file %s", a);
					fail(what, "content/size mismatch");
				}
			}
		}
		line = strtok_r(NULL, "\n", &save);
	}

	/* The stress fixture intentionally contains only a huge directory and
	 * one big file; the named-risk checks belong to the feature matrix. */
	if (strcmp(id, "stress") == 0)
		return;

	/* If the manifest could be parsed, the generic loop above already
	 * exercised each of these paths once.  Reuse that result instead of
	 * opening them a second time through a second tokenisation pass. */
	if (g_named_seen[0] && g_named_ok[0])
		pass("short symlink");
	else
		fail("short symlink", "resolve/read failed");

	if (g_named_seen[1] && g_named_ok[1])
		pass("remote symlink");
	else
		fail("remote symlink", "resolve/read failed");

	if (g_named_seen[2] && g_named_ok[2])
		pass("sparse holes");
	else
		fail("sparse holes", "content mismatch");

	if (g_named_seen[3] && g_named_ok[3])
		pass("bmbt extents");
	else
		fail("bmbt extents", "content mismatch");

	if (g_named_seen[4] && g_named_ok[4])
		pass("hardlink");
	else
		fail("hardlink", "content mismatch");

	if (verify_named(mount, "deep/a/../a/b/./c/d/leaf.txt"))
		pass("deep path");
	else
		fail("deep path", "open failed");

	if (strcmp(id, "multiag") == 0) {
		if (g_named_seen[5] && g_named_ok[5])
			pass("multiag: extent ag");
		else
			fail("multiag: extent ag", "read failed");
	}
}

static void test_big_read(const char* mount) {
	char path[96];
	snprintf(path, sizeof(path), "/%s/fill.bin", mount);
	int fd = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	if (fd < 0) {
		fail("large single read", "open failed");
		return;
	}
	int n = _KeReadFile(fd, g_big_read, sizeof(g_big_read));
	_KeCloseFile(fd);
	int payload_ok = n == (int)sizeof(g_big_read);
	for (int i = 0; i < (int)sizeof(g_big_read) && payload_ok; i++)
		if (g_big_read[i] != 0x46)
			payload_ok = 0;
	if (payload_ok)
		pass("large single read");
	else
		fail("large single read", "truncated or corrupt payload");
}

static void test_partial_read(const char* mount) {
	const int page = 4096;
	const int prefix = 257;
	char path[96];
	snprintf(path, sizeof(path), "/%s/sparse.bin", mount);
	int fd = _KeOpenFile(path, FILE_OPEN_READ_ONLY);
	if (fd < 0) {
		fail("partial read cursor", "open failed");
		return;
	}
	char* region = (char*)_KeMemMap(NULL, 2 * page, 0, 0, MEMMAP_NO_FILEDESC, 0);
	if (!region) {
		_KeCloseFile(fd);
		fail("partial read cursor", "mapping failed");
		return;
	}
	_KeMemUnmap(region + page, page);
	char* dst = region + page - prefix;
	int n = _KeReadFile(fd, dst, 2 * page);
	bool ok = n == prefix;
	for (int i = 0; i < prefix && ok; i++)
		ok = dst[i] == 'A';

	n = _KeReadFile(fd, region, page);
	ok = ok && n == page;
	for (int i = 0; i < page && ok; i++)
		ok = region[i] == (i < page - prefix ? 'A' : 'B');
	_KeMemUnmap(region, page);
	_KeCloseFile(fd);
	if (ok)
		pass("partial read cursor");
	else
		fail("partial read cursor", "copy prefix lost or next read skipped bytes");
}

int main(int argc, char* argv[]) {
	(void)argc;
	(void)argv;
	emit("[xfstest] alive\n");

	char id[64];
	int fixtures = 0;
	char path[96];
	for (char letter = 'a'; letter <= 'z'; letter++) {
		snprintf(path, sizeof(path), "/%c", letter);
		int dfd = _KeOpenDir(path);
		if (dfd < 0)
			continue;
		char idpath[112];
		snprintf(idpath, sizeof(idpath), "%s/FIXTURE_ID", path);
		int n = read_all(idpath, id, sizeof(id));
		_KeCloseFile(dfd);
		if (n <= 0)
			continue;
		while (n > 0 && (id[n - 1] == '\n' || id[n - 1] == '\r'))
			id[--n] = 0;
		if (n <= 0)
			continue;
		fixtures++;
		char line[160];
		snprintf(line, sizeof(line), "[xfstest] found fixture %s at /%c\n", id, letter);
		emit(line);

		char mount[2] = { letter, 0 };
		if (strcmp(id, "baddir") == 0)
			test_baddir(mount);
		else if (strcmp(id, "bench") == 0)
			test_bench(mount);
		else if (strcmp(id, "benchwrite") == 0) {
			test_bench(mount);
			test_bench_write(mount);
		} else if (strcmp(id, "write") == 0) {
			test_write(mount);
			test_partial_write(mount);
		} else
			test_manifest(mount, id);
		if (strcmp(id, "multiag") == 0)
			test_big_read(mount);
		if (strcmp(id, "default") == 0)
			test_partial_read(mount);
		if (strcmp(id, "default") == 0 || strcmp(id, "strict") == 0)
			test_readonly(mount);
	}

	char summary[160];
	snprintf(summary, sizeof(summary),
			 "[xfstest] SUMMARY %d fixture%s, %d ok, %d failed\n",
			 fixtures, fixtures == 1 ? "" : "s", g_ok, g_bad);
	emit(summary);
	return g_bad;
}
