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
 * dyntest -- a dynamically linked Android program: started by Android's
 * own dynamic linker (/system/bin/linker64), which loads libc.so, libm.so
 * and libdl.so from /system/lib64 with mmap. Then dlopen / dlsym, a
 * thread, and (milestone 1, processes) fork + exec of Android's shell.
 * "[dyntest] SUMMARY n/m" on stdout (the serial log).
 */

#define _GNU_SOURCE
#include <dlfcn.h>
#include <link.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static int passed, total;
static int constructor_ran;

__attribute__((constructor)) static void early(void) {
	constructor_ran = 1;
}

static void check(const char* name, int ok, const char* detail) {
	total++;
	if (ok)
		passed++;
	printf("[dyntest] %-18s %s%s%s\n", name, ok ? "ok" : "FAIL", detail && *detail ? "  " : "",
		   detail ? detail : "");
	fflush(stdout);
}

static int count_libs(struct dl_phdr_info* info, size_t size, void* data) {
	(void)size;
	int* n = (int*)data;
	if (info->dlpi_name && *info->dlpi_name) {
		printf("[dyntest]   loaded %s at %p\n", info->dlpi_name, (void*)info->dlpi_addr);
		(*n)++;
	}
	return 0;
}

static void* thread_fn(void* arg) {
	return (void*)((long)arg * 2);
}

int main(int argc, char** argv) {
	char d[160];
	printf("[dyntest] dynamically linked, argv[0] %s\n", argc ? argv[0] : "-");
	check("constructors", constructor_ran, "");

	int libs = 0;
	dl_iterate_phdr(count_libs, &libs);
	snprintf(d, sizeof d, "%d shared objects", libs);
	check("loaded libraries", libs >= 3, d);

	volatile double x = 0.5;
	double s = sin(x), c = cos(x);
	snprintf(d, sizeof d, "sin^2+cos^2 = %.6f", s * s + c * c);
	check("libm", fabs(s * s + c * c - 1.0) < 1e-9, d);

	void* h = dlopen("libm.so", RTLD_NOW);
	double (*p_cos)(double) = h ? (double (*)(double))dlsym(h, "cos") : NULL;
	snprintf(d, sizeof d, "%s", h ? (p_cos ? "cos found" : dlerror()) : dlerror());
	check("dlopen/dlsym", p_cos && fabs(p_cos(0.0) - 1.0) < 1e-12, d);

	pthread_t t;
	void* r = NULL;
	int ok = pthread_create(&t, NULL, thread_fn, (void*)21) == 0 && pthread_join(t, &r) == 0;
	check("thread", ok && (long)r == 42, "");

	/* processes: fork, exec Android's shell, wait */
	if (argc < 2 || strcmp(argv[1], "--no-exec") != 0) {
		pid_t pid = fork();
		if (pid == 0) {
			execl("/system/bin/sh", "sh", "-c", "echo '[dyntest]   hello from Android sh:' $((6 * 7)); exit 7",
				  (char*)NULL);
			_exit(99);
		}
		int status = 0;
		pid_t w = pid > 0 ? waitpid(pid, &status, 0) : -1;
		snprintf(d, sizeof d, "child %d, waited %d, %s %d", pid, w,
				 WIFEXITED(status) ? "exit" : "status", WIFEXITED(status) ? WEXITSTATUS(status) : status);
		check("fork+exec+wait", pid > 0 && w == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7, d);
	}

	printf("[dyntest] SUMMARY %d/%d\n", passed, total);
	fflush(stdout);
	return passed == total ? 0 : 1;
}
