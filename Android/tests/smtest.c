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
 * smtest -- Android's own service manager on XenevaOS: a minimal init.
 *
 * Checks the system properties bionic reads (/dev/__properties__), starts
 * /system/bin/servicemanager from the Android system image (it becomes the
 * binder context manager), pings it as handle 0, then runs Android's
 * /system/bin/service to list and look up services through it.
 *
 * "[smtest] SUMMARY n/m" on stdout.
 */

#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/system_properties.h>
#include <sys/wait.h>
#include <linux/android/binder.h>

static int passed, total;

static void check(const char* name, int ok, const char* detail) {
	total++;
	if (ok)
		passed++;
	printf("[smtest] %-22s %s  %s\n", name, ok ? "ok" : "FAILED", detail ? detail : "");
	fflush(stdout);
}

static void sleep_ms(long ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

/* run argv with stdout and stderr into out; its exit status */
static int run_capture(char* const argv[], char* out, size_t cap) {
	int p[2];
	if (pipe(p) < 0)
		return -1;
	pid_t pid = fork();
	if (pid == 0) {
		dup2(p[1], 1);
		dup2(p[1], 2);
		close(p[0]);
		close(p[1]);
		execv(argv[0], argv);
		_exit(127);
	}
	close(p[1]);
	size_t n = 0;
	while (n + 1 < cap) {
		ssize_t r = read(p[0], out + n, cap - 1 - n);
		if (r <= 0)
			break;
		n += (size_t)r;
	}
	out[n] = 0;
	close(p[0]);
	int st = 0;
	waitpid(pid, &st, 0);
	return st;
}

/* a PING_TRANSACTION to the context manager (handle 0) */
static int ping_manager(void) {
	int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
	if (fd < 0 || mmap(NULL, 128 * 1024, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED)
		return -1;
	struct {
		uint32_t c;
		struct binder_transaction_data tr;
	} __attribute__((packed)) w;
	memset(&w, 0, sizeof w);
	w.c = BC_TRANSACTION;
	w.tr.target.handle = 0;
	w.tr.code = B_PACK_CHARS('_', 'P', 'N', 'G');
	void* wp = &w;
	size_t wn = sizeof w;
	uint8_t rb[512];
	for (int round = 0; round < 20; round++) {
		struct binder_write_read b;
		memset(&b, 0, sizeof b);
		b.write_buffer = (uintptr_t)wp;
		b.write_size = wn;
		b.read_buffer = (uintptr_t)rb;
		b.read_size = sizeof rb;
		if (ioctl(fd, BINDER_WRITE_READ, &b) < 0)
			return -2;
		wn = 0;
		for (size_t i = 0; i + 4 <= b.read_consumed;) {
			uint32_t c;
			memcpy(&c, rb + i, 4);
			i += 4;
			if (c == BR_REPLY) {
				close(fd);
				return 0;
			}
			if (c == BR_DEAD_REPLY || c == BR_FAILED_REPLY)
				return -3;
			if (c == BR_TRANSACTION_COMPLETE || c == BR_NOOP)
				continue;
			if ((c >> 16) & 0x3fff)
				i += (c >> 16) & 0x3fff;
		}
	}
	return -4;
}

int main(void) {
	char d[512];
	setvbuf(stdout, NULL, _IONBF, 0);

	char sdk[PROP_VALUE_MAX] = {0}, model[PROP_VALUE_MAX] = {0}, xe[PROP_VALUE_MAX] = {0};
	__system_property_get("ro.build.version.sdk", sdk);
	__system_property_get("ro.product.system.model", model);
	__system_property_get("ro.xeneva", xe);
	snprintf(d, sizeof d, "sdk '%s', model '%s', ro.xeneva '%s'", sdk, model, xe);
	check("system properties", atoi(sdk) >= 30 && !strcmp(xe, "1"), d);

	pid_t sm = fork();
	if (sm == 0) {
		execl("/system/bin/servicemanager", "servicemanager", (char*)NULL);
		_exit(127);
	}
	int st = 0;
	pid_t gone = 0;
	for (int i = 0; i < 30 && !gone; i++) {
		sleep_ms(100);
		gone = waitpid(sm, &st, WNOHANG);
	}
	snprintf(d, sizeof d, "pid %d, %s", (int)sm, gone ? "exited" : "running");
	check("servicemanager runs", !gone, d);

	int ping = gone ? -9 : ping_manager();
	snprintf(d, sizeof d, "rc %d", ping);
	check("ping handle 0", ping == 0, d);

	char out[2048];
	char* list[] = {"/system/bin/service", "list", NULL};
	int rc = run_capture(list, out, sizeof out);
	printf("[smtest] service list said:\n%s", out);
	check("service list", WIFEXITED(rc) && strstr(out, "manager") != NULL, "lists 'manager'");

	char* chk[] = {"/system/bin/service", "check", "manager", NULL};
	rc = run_capture(chk, out, sizeof out);
	/* its answer line ("Service manager: found"), past any linker warning */
	char* line = strstr(out, "Service manager");
	char* nl = line ? strchr(line, '\n') : NULL;
	if (nl)
		*nl = 0;
	check("service check manager", line && strstr(line, "found") && !strstr(line, "not found"),
		  line ? line : out);

	if (!gone) {
		kill(sm, SIGKILL);
		waitpid(sm, &st, 0);
	}
	printf("[smtest] SUMMARY %d/%d\n", passed, total);
	return passed == total ? 0 : 1;
}
