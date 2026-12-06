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

/*
 * shmtest -- memfd_create shared memory: MAP_SHARED pages one object's,
 * seen by every mapping (across fork too), MAP_PRIVATE a copy, a mapping
 * outliving its descriptor, read / write / pread, seals.
 *
 * "[shmtest] SUMMARY n/m" on stdout.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static int passed, total;

static void check(const char* name, int ok, const char* detail) {
	total++;
	if (ok)
		passed++;
	printf("[shmtest] %-22s %s  %s\n", name, ok ? "ok" : "FAILED", detail ? detail : "");
	fflush(stdout);
}

static int memfd(const char* name, unsigned flags) {
	return (int)syscall(__NR_memfd_create, name, flags);
}

int main(void) {
	char d[200];
	setvbuf(stdout, NULL, _IONBF, 0);
	const size_t SZ = 64 * 1024;

	int fd = memfd("xeshm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
	int tr = ftruncate(fd, SZ);
	struct stat st;
	fstat(fd, &st);
	char link[128] = {0};
	char lp[64];
	snprintf(lp, sizeof lp, "/proc/self/fd/%d", fd);
	readlink(lp, link, sizeof link - 1);
	snprintf(d, sizeof d, "fd %d, ftruncate %d, size %lld, %s", fd, tr, (long long)st.st_size, link);
	check("create + size", fd >= 0 && tr == 0 && st.st_size == (off_t)SZ && strstr(link, "memfd:xeshm"), d);

	/* write / pread, then a shared mapping shows the same bytes */
	write(fd, "hello memfd", 11);
	char buf[16] = {0};
	pread(fd, buf, 11, 0);
	char* a = (char*)mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	snprintf(d, sizeof d, "pread '%s', mapped '%.11s'", buf, a != MAP_FAILED ? a : "");
	check("write, pread, map", !strcmp(buf, "hello memfd") && a != MAP_FAILED && !memcmp(a, "hello memfd", 11), d);

	/* two mappings of one object: one store, both see it */
	char* b = (char*)mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	a[SZ - 1] = 'Z';
	strcpy(a + 4096, "page two");
	char back[16] = {0};
	pread(fd, back, 8, 4096);
	snprintf(d, sizeof d, "other mapping '%s' %c, read back '%s'", b + 4096, b[SZ - 1], back);
	check("two mappings agree", b != MAP_FAILED && !strcmp(b + 4096, "page two") && b[SZ - 1] == 'Z' &&
							   !strcmp(back, "page two"), d);

	/* across fork: the child writes, the parent sees it */
	pid_t pid = fork();
	if (pid == 0) {
		strcpy(a + 100, "from the child");
		_exit(0);
	}
	int stt;
	waitpid(pid, &stt, 0);
	snprintf(d, sizeof d, "parent reads '%s'", a + 100);
	check("shared across fork", !strcmp(a + 100, "from the child"), d);

	/* MAP_PRIVATE: a copy, stores stay its own */
	char* p = (char*)mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	int copied = p != MAP_FAILED && !memcmp(p, "hello memfd", 11);
	if (p != MAP_FAILED)
		strcpy(p, "private!!!!");
	snprintf(d, sizeof d, "copy ok %d, object still '%.11s'", copied, a);
	check("MAP_PRIVATE copies", copied && !memcmp(a, "hello memfd", 11), d);

	/* the descriptor goes, the mappings keep the pages */
	munmap(b, SZ);
	close(fd);
	strcpy(a + 200, "after close");
	snprintf(d, sizeof d, "'%s'", a + 200);
	check("mapping outlives fd", !strcmp(a + 200, "after close") && !strcmp(a + 100, "from the child"), d);
	munmap(a, SZ);
	munmap(p, SZ);

	/* seals: no more growing */
	int s = memfd("sealed", MFD_ALLOW_SEALING);
	ftruncate(s, 4096);
	int add = fcntl(s, F_ADD_SEALS, F_SEAL_GROW);
	int grow = ftruncate(s, 8192);
	int seals = fcntl(s, F_GET_SEALS);
	snprintf(d, sizeof d, "add %d, grow %d (errno %d), seals %#x", add, grow, errno, seals);
	check("seals", add == 0 && grow == -1 && (seals & F_SEAL_GROW), d);
	close(s);

	printf("[shmtest] SUMMARY %d/%d\n", passed, total);
	return passed == total ? 0 : 1;
}
