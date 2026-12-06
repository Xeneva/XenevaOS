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
 * proctest -- the /proc and /sys files XenevaOS generates for bionic
 * programs, and what bionic builds on them: pthread_getattr_np for the main
 * thread (/proc/self/stat + maps), sysconf's CPU and memory counts, and
 * descriptors of the Linux layer's own (eventfd) through dup and close.
 *
 * Every line goes to stdout (the serial log), "[proctest] SUMMARY n/m".
 */

#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include <sys/stat.h>

static int passed, total;

static void check(const char* name, int ok, const char* detail) {
	total++;
	if (ok)
		passed++;
	printf("[proctest] %-22s %s  %s\n", name, ok ? "ok" : "FAILED", detail ? detail : "");
	fflush(stdout);
}

static int count_lines(const char* path, const char* prefix, char* found, size_t cap) {
	FILE* f = fopen(path, "r");
	if (!f)
		return -1;
	char line[512];
	int n = 0;
	while (fgets(line, sizeof line, f)) {
		if (!prefix || strstr(line, prefix)) {
			n++;
			if (found && !found[0]) {
				strncpy(found, line, cap - 1);
				found[cap - 1] = 0;
				char* nl = strchr(found, '\n');
				if (nl)
					*nl = 0;
			}
		}
	}
	fclose(f);
	return n;
}

int main(int argc, char** argv) {
	(void)argc;
	char d[256];
	setvbuf(stdout, NULL, _IONBF, 0);

	/* maps: lines, and the stack among them */
	char stack_line[200] = {0};
	int lines = count_lines("/proc/self/maps", NULL, NULL, 0);
	int stacks = count_lines("/proc/self/maps", "[stack]", stack_line, sizeof stack_line);
	snprintf(d, sizeof d, "%d lines, %s", lines, stack_line);
	check("/proc/self/maps", lines > 3 && stacks == 1, d);

	/* stat: pid and comm */
	{
		FILE* f = fopen("/proc/self/stat", "r");
		int pid = -1;
		char comm[64] = {0};
		if (f) {
			if (fscanf(f, "%d (%63[^)])", &pid, comm) != 2)
				pid = -2;
			fclose(f);
		}
		snprintf(d, sizeof d, "pid %d (getpid %d) comm %s", pid, (int)getpid(), comm);
		check("/proc/self/stat", pid == getpid() && comm[0], d);
	}

	/* the main thread's stack, as bionic finds it */
	{
		pthread_attr_t at;
		void* base = NULL;
		size_t size = 0;
		int local = 0;
		int r = pthread_getattr_np(pthread_self(), &at);
		if (r == 0)
			pthread_attr_getstack(&at, &base, &size);
		uintptr_t lo = (uintptr_t)base, hi = lo + size, me = (uintptr_t)&local;
		snprintf(d, sizeof d, "rc %d, %#lx + %zu KiB, local inside %d", r, (unsigned long)lo, size / 1024,
				 me >= lo && me < hi);
		check("main thread stack", r == 0 && size > 0 && me >= lo && me < hi, d);
	}

	/* CPUs */
	{
		long conf = sysconf(_SC_NPROCESSORS_CONF), onln = sysconf(_SC_NPROCESSORS_ONLN);
		int procs = count_lines("/proc/cpuinfo", "processor", NULL, 0);
		char feat[200] = {0};
		count_lines("/proc/cpuinfo", "Features", feat, sizeof feat);
		snprintf(d, sizeof d, "conf %ld online %ld cpuinfo %d; %.60s", conf, onln, procs, feat);
		check("cpu count", conf >= 1 && onln >= 1 && procs == onln, d);
	}

	/* memory */
	{
		long pages = sysconf(_SC_PHYS_PAGES);
		char mt[100] = {0};
		count_lines("/proc/meminfo", "MemTotal", mt, sizeof mt);
		snprintf(d, sizeof d, "%ld pages; %s", pages, mt);
		check("memory size", pages > 0 && mt[0], d);
	}

	/* cmdline, exe */
	{
		char buf[256] = {0};
		int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
		ssize_t n = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
		if (fd >= 0)
			close(fd);
		char exe[256] = {0};
		ssize_t e = readlink("/proc/self/exe", exe, sizeof exe - 1);
		snprintf(d, sizeof d, "cmdline '%s' (%zd), exe '%s'", buf, n, exe);
		check("cmdline + exe", n > 0 && strcmp(buf, argv[0]) == 0 && e > 0, d);
	}

	/* stat and access of /proc paths */
	{
		struct stat st;
		int a = access("/proc/self/maps", R_OK);
		int s = stat("/proc/self", &st);
		int missing = access("/proc/self/nonexistent", R_OK);
		snprintf(d, sizeof d, "access %d, stat dir %d, missing %d", a, s == 0 && S_ISDIR(st.st_mode), missing);
		check("stat/access /proc", a == 0 && s == 0 && S_ISDIR(st.st_mode) && missing == -1, d);
	}

	/* a layer descriptor: dup, write through one, read through the other, close both */
	{
		int ev = eventfd(0, 0);
		int dup_fd = dup(ev);
		uint64_t one = 5, got = 0;
		write(ev, &one, 8);
		ssize_t r = read(dup_fd, &got, 8);
		int c1 = close(ev), c2 = close(dup_fd), c3 = close(dup_fd);
		snprintf(d, sizeof d, "dup %d read %zd=%llu close %d %d again %d", dup_fd, r, (unsigned long long)got, c1, c2, c3);
		check("eventfd dup/close", dup_fd >= 0 && r == 8 && got == 5 && c1 == 0 && c2 == 0 && c3 == -1, d);
	}

	printf("[proctest] SUMMARY %d/%d\n", passed, total);
	return passed == total ? 0 : 1;
}
