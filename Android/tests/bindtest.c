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
 * bindtest -- binder IPC (/dev/binder) through its raw ioctl protocol,
 * the way libbinder drives it, with the UAPI header of the NDK:
 *
 *   registry  (forked): the context manager, handle 0. ADD keeps the
 *             object a transaction carries, GET hands it out, FD reads a
 *             descriptor a transaction carries.
 *   service   (forked): publishes a binder object through ADD, then serves
 *             it: DOUBLE answers 2x, oneway COUNT counts, GETCOUNT tells.
 *   client    (this process): looks the service up (a HANDLE arrives),
 *             calls it, passes a pipe descriptor, sends oneway calls, and
 *             is told when the service dies.
 *
 * "[bindtest] SUMMARY n/m" on stdout.
 */

#include <errno.h>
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
#include <sys/wait.h>
#include <linux/android/binder.h>

#define AREA (128 * 1024)

enum { ADD = 1, GET, FDREAD, DOUBLE = 10, COUNT, GETCOUNT };

static int passed, total;
static const char* who = "client";

static void check(const char* name, int ok, const char* detail) {
	total++;
	if (ok)
		passed++;
	printf("[bindtest] %-22s %s  %s\n", name, ok ? "ok" : "FAILED", detail ? detail : "");
	fflush(stdout);
}

static int bopen(void) {
	int fd = open("/dev/binder", O_RDWR | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (mmap(NULL, AREA, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED) {
		printf("[bindtest] %s: mmap failed %d\n", who, errno);
		return -1;
	}
	return fd;
}

/* one BINDER_WRITE_READ */
static int bwr(int fd, void* w, size_t wn, void* r, size_t rn, size_t* got) {
	struct binder_write_read b;
	memset(&b, 0, sizeof b);
	b.write_buffer = (uintptr_t)w;
	b.write_size = wn;
	b.read_buffer = (uintptr_t)r;
	b.read_size = rn;
	int rc = ioctl(fd, BINDER_WRITE_READ, &b);
	if (got)
		*got = b.read_consumed;
	return rc;
}

static void cmd32(int fd, uint32_t c, uint32_t v) {
	uint32_t w[2] = {c, v};
	bwr(fd, w, 8, NULL, 0, NULL);
}

/* a command without an argument */
static void cmd0(int fd, uint32_t c) {
	bwr(fd, &c, 4, NULL, 0, NULL);
}

static void free_buffer(int fd, binder_uintptr_t p) {
	struct {
		uint32_t c;
		binder_uintptr_t p;
	} __attribute__((packed)) w = {BC_FREE_BUFFER, p};
	bwr(fd, &w, sizeof w, NULL, 0, NULL);
}

/* reference count requests the driver sends an owner: acknowledged */
static size_t handle_refs(int fd, uint32_t cmd, uint8_t* p) {
	struct binder_ptr_cookie pc;
	memcpy(&pc, p, sizeof pc);
	if (cmd == BR_INCREFS || cmd == BR_ACQUIRE) {
		struct {
			uint32_t c;
			struct binder_ptr_cookie pc;
		} __attribute__((packed)) w = {cmd == BR_INCREFS ? BC_INCREFS_DONE : BC_ACQUIRE_DONE, pc};
		bwr(fd, &w, sizeof w, NULL, 0, NULL);
	}
	return sizeof pc;
}

/* a call: its reply's data copied out; <0 the driver's failure */
static int transact(int fd, uint32_t handle, uint32_t code, const void* data, size_t n,
					const binder_size_t* offs, size_t noffs, uint32_t flags, void* reply, size_t* rn) {
	struct {
		uint32_t c;
		struct binder_transaction_data tr;
	} __attribute__((packed)) w;
	memset(&w, 0, sizeof w);
	w.c = BC_TRANSACTION;
	w.tr.target.handle = handle;
	w.tr.code = code;
	w.tr.flags = flags;
	w.tr.data_size = n;
	w.tr.offsets_size = noffs * sizeof(binder_size_t);
	w.tr.data.ptr.buffer = (uintptr_t)data;
	w.tr.data.ptr.offsets = (uintptr_t)offs;
	void* wp = &w;
	size_t wn = sizeof w;
	uint8_t rb[512];
	while (1) {
		size_t got = 0;
		if (bwr(fd, wp, wn, rb, sizeof rb, &got) < 0)
			return -1000 - errno;
		wn = 0;
		for (size_t i = 0; i + 4 <= got;) {
			uint32_t c;
			memcpy(&c, rb + i, 4);
			i += 4;
			switch (c) {
			case BR_NOOP:
				break;
			case BR_TRANSACTION_COMPLETE:
				if (flags & TF_ONE_WAY)
					return 0;
				break;
			case BR_INCREFS:
			case BR_ACQUIRE:
			case BR_RELEASE:
			case BR_DECREFS:
				i += handle_refs(fd, c, rb + i);
				break;
			case BR_REPLY: {
				struct binder_transaction_data tr;
				memcpy(&tr, rb + i, sizeof tr);
				i += sizeof tr;
				if (reply && rn) {
					size_t k = tr.data_size < *rn ? tr.data_size : *rn;
					memcpy(reply, (void*)(uintptr_t)tr.data.ptr.buffer, k);
					*rn = k;
				}
				/* handles the reply carries: ours to keep before the
				 * buffer (and the reference it holds) goes, as a Parcel
				 * reading a strong binder does */
				for (size_t k = 0; k < tr.offsets_size / sizeof(binder_size_t); k++) {
					binder_size_t o = ((binder_size_t*)(uintptr_t)tr.data.ptr.offsets)[k];
					struct flat_binder_object* fo =
						(struct flat_binder_object*)((uint8_t*)(uintptr_t)tr.data.ptr.buffer + o);
					if (fo->hdr.type == BINDER_TYPE_HANDLE)
						cmd32(fd, BC_ACQUIRE, fo->handle);
				}
				free_buffer(fd, tr.data.ptr.buffer);
				return 0;
			}
			case BR_DEAD_REPLY:
				return -1;
			case BR_FAILED_REPLY:
				return -2;
			default:
				printf("[bindtest] %s: unexpected return %#x\n", who, c);
				return -3;
			}
		}
	}
}

static void reply(int fd, binder_uintptr_t freed, const void* data, size_t n, const binder_size_t* offs,
				  size_t noffs) {
	struct {
		uint32_t c1;
		binder_uintptr_t p;
		uint32_t c2;
		struct binder_transaction_data tr;
	} __attribute__((packed)) w;
	memset(&w, 0, sizeof w);
	w.c1 = BC_FREE_BUFFER;
	w.p = freed;
	w.c2 = BC_REPLY;
	w.tr.data_size = n;
	w.tr.offsets_size = noffs * sizeof(binder_size_t);
	w.tr.data.ptr.buffer = (uintptr_t)data;
	w.tr.data.ptr.offsets = (uintptr_t)offs;
	uint8_t rb[64];
	size_t got;
	bwr(fd, &w, sizeof w, rb, sizeof rb, &got); /* BR_NOOP, BR_TRANSACTION_COMPLETE */
}

/* a server's loop: handler answers each transaction */
typedef void (*handler_t)(int fd, struct binder_transaction_data* tr);

static void serve(int fd, handler_t h) {
	cmd0(fd, BC_ENTER_LOOPER);
	uint8_t rb[1024];
	while (1) {
		size_t got = 0;
		if (bwr(fd, NULL, 0, rb, sizeof rb, &got) < 0)
			_exit(10);
		for (size_t i = 0; i + 4 <= got;) {
			uint32_t c;
			memcpy(&c, rb + i, 4);
			i += 4;
			if (c == BR_TRANSACTION || c == BR_TRANSACTION_SEC_CTX) {
				struct binder_transaction_data tr;
				memcpy(&tr, rb + i, sizeof tr);
				i += sizeof tr + (c == BR_TRANSACTION_SEC_CTX ? 8 : 0);
				h(fd, &tr);
			} else if (c == BR_INCREFS || c == BR_ACQUIRE || c == BR_RELEASE || c == BR_DECREFS) {
				i += handle_refs(fd, c, rb + i);
			} else if (c == BR_DEAD_BINDER || c == BR_CLEAR_DEATH_NOTIFICATION_DONE) {
				i += 8;
			} else if (c != BR_NOOP && c != BR_TRANSACTION_COMPLETE && c != BR_SPAWN_LOOPER) {
				printf("[bindtest] %s: unexpected %#x\n", who, c);
			}
		}
	}
}

/* ---- the registry ---- */

static struct flat_binder_object kept;
static int have_kept;

static void registry(int fd, struct binder_transaction_data* tr) {
	const uint8_t* d = (const uint8_t*)(uintptr_t)tr->data.ptr.buffer;
	if (tr->code == ADD && tr->data_size >= sizeof kept) {
		memcpy(&kept, d, sizeof kept);
		have_kept = kept.hdr.type == BINDER_TYPE_HANDLE;
		/* keep a strong reference of our own, as servicemanager does */
		if (have_kept)
			cmd32(fd, BC_ACQUIRE, kept.handle);
		int32_t ok = have_kept ? 0 : -1;
		reply(fd, tr->data.ptr.buffer, &ok, 4, NULL, 0);
	} else if (tr->code == GET) {
		if (have_kept) {
			binder_size_t off = 0;
			reply(fd, tr->data.ptr.buffer, &kept, sizeof kept, &off, 1);
		} else {
			int32_t none = 0;
			reply(fd, tr->data.ptr.buffer, &none, 4, NULL, 0);
		}
	} else if (tr->code == FDREAD) {
		struct binder_fd_object fo;
		memcpy(&fo, d, sizeof fo);
		char buf[64] = {0};
		int n = (int)read((int)fo.fd, buf, sizeof buf - 1);
		close((int)fo.fd);
		int32_t r = (n == 5 && memcmp(buf, "hello", 5) == 0) ? n : -n - 100;
		reply(fd, tr->data.ptr.buffer, &r, 4, NULL, 0);
	} else {
		int32_t r = -1;
		reply(fd, tr->data.ptr.buffer, &r, 4, NULL, 0);
	}
}

/* ---- the service ---- */

static int32_t counted;

static void service(int fd, struct binder_transaction_data* tr) {
	int32_t v = 0;
	if (tr->data_size >= 4)
		memcpy(&v, (void*)(uintptr_t)tr->data.ptr.buffer, 4);
	if (tr->code == COUNT && (tr->flags & TF_ONE_WAY)) {
		/* in order: each brings the next number */
		if (v == counted + 1)
			counted = v;
		free_buffer(fd, tr->data.ptr.buffer);
		return;
	}
	int32_t r = tr->code == DOUBLE ? 2 * v : tr->code == GETCOUNT ? counted : -1;
	reply(fd, tr->data.ptr.buffer, &r, 4, NULL, 0);
}

static void sleep_ms(long ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

int main(void) {
	char d[200];
	setvbuf(stdout, NULL, _IONBF, 0);

	pid_t reg = fork();
	if (reg == 0) {
		who = "registry";
		int fd = bopen();
		if (fd < 0 || ioctl(fd, BINDER_SET_CONTEXT_MGR, 0) < 0)
			_exit(2);
		serve(fd, registry);
	}
	sleep_ms(100);

	pid_t svc = fork();
	if (svc == 0) {
		who = "service";
		int fd = bopen();
		if (fd < 0)
			_exit(3);
		struct flat_binder_object obj;
		memset(&obj, 0, sizeof obj);
		obj.hdr.type = BINDER_TYPE_BINDER;
		obj.flags = FLAT_BINDER_FLAG_ACCEPTS_FDS;
		obj.binder = 0x1234;
		obj.cookie = 0x5678;
		binder_size_t off = 0;
		int32_t r = -9;
		size_t rn = 4;
		int rc = transact(fd, 0, ADD, &obj, sizeof obj, &off, 1, 0, &r, &rn);
		printf("[bindtest] service: registered (rc %d, answer %d)\n", rc, r);
		serve(fd, service);
	}

	int fd = bopen();
	{
		struct binder_version v = {0};
		int rc = ioctl(fd, BINDER_VERSION, &v);
		snprintf(d, sizeof d, "fd %d, version %d", fd, v.protocol_version);
		check("open + version", fd >= 0 && rc == 0 && v.protocol_version == BINDER_CURRENT_PROTOCOL_VERSION, d);
	}

	/* look the service up: a handle of our own arrives */
	struct flat_binder_object got;
	memset(&got, 0, sizeof got);
	int rc = -1;
	for (int i = 0; i < 50; i++) {
		size_t rn = sizeof got;
		memset(&got, 0, sizeof got);
		rc = transact(fd, 0, GET, NULL, 0, NULL, 0, 0, &got, &rn);
		if (rc == 0 && got.hdr.type == BINDER_TYPE_HANDLE)
			break;
		sleep_ms(20);
	}
	snprintf(d, sizeof d, "rc %d type %#x handle %u", rc, got.hdr.type, got.handle);
	check("lookup gives a handle", rc == 0 && got.hdr.type == BINDER_TYPE_HANDLE && got.handle > 0, d);
	uint32_t h = got.handle;

	/* a call through it */
	{
		int32_t v = 21, r = 0;
		size_t rn = 4;
		struct timespec a, b;
		clock_gettime(CLOCK_MONOTONIC, &a);
		rc = transact(fd, h, DOUBLE, &v, 4, NULL, 0, 0, &r, &rn);
		clock_gettime(CLOCK_MONOTONIC, &b);
		long us = (b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000;
		snprintf(d, sizeof d, "rc %d, 21 -> %d in %ld us", rc, r, us);
		check("call the service", rc == 0 && r == 42, d);
	}

	/* many calls: the round trip */
	{
		struct timespec a, b;
		clock_gettime(CLOCK_MONOTONIC, &a);
		int bad = 0;
		for (int i = 0; i < 200; i++) {
			int32_t v = i, r = 0;
			size_t rn = 4;
			if (transact(fd, h, DOUBLE, &v, 4, NULL, 0, 0, &r, &rn) != 0 || r != 2 * i)
				bad++;
		}
		clock_gettime(CLOCK_MONOTONIC, &b);
		long us = (b.tv_sec - a.tv_sec) * 1000000 + (b.tv_nsec - a.tv_nsec) / 1000;
		snprintf(d, sizeof d, "200 calls, %d wrong, %ld us each", bad, us / 200);
		check("200 round trips", bad == 0, d);
	}

	/* a descriptor in a transaction */
	{
		int p[2];
		pipe(p);
		write(p[1], "hello", 5);
		close(p[1]);
		struct binder_fd_object fo;
		memset(&fo, 0, sizeof fo);
		fo.hdr.type = BINDER_TYPE_FD;
		fo.fd = (uint32_t)p[0];
		binder_size_t off = 0;
		int32_t r = 0;
		size_t rn = 4;
		rc = transact(fd, 0, FDREAD, &fo, sizeof fo, &off, 1, 0, &r, &rn);
		close(p[0]);
		snprintf(d, sizeof d, "rc %d, registry read %d bytes through it", rc, r);
		check("pass a descriptor", rc == 0 && r == 5, d);
	}

	/* oneway calls arrive, in order */
	{
		for (int32_t i = 1; i <= 5; i++)
			transact(fd, h, COUNT, &i, 4, NULL, 0, TF_ONE_WAY, NULL, NULL);
		int32_t r = 0;
		for (int k = 0; k < 20 && r != 5; k++) {
			size_t rn = 4;
			transact(fd, h, GETCOUNT, NULL, 0, NULL, 0, 0, &r, &rn);
			if (r != 5)
				sleep_ms(10);
		}
		snprintf(d, sizeof d, "service counted %d of 5", r);
		check("oneway in order", r == 5, d);
	}

	/* death notification */
	{
		struct {
			uint32_t c;
			struct binder_handle_cookie hc;
		} __attribute__((packed)) w = {BC_REQUEST_DEATH_NOTIFICATION, {h, 0xD1ED}};
		bwr(fd, &w, sizeof w, NULL, 0, NULL);
		/* process wide work (a death notice) goes to looper threads */
		cmd0(fd, BC_ENTER_LOOPER);
		kill(svc, SIGKILL);
		int st;
		waitpid(svc, &st, 0);
		binder_uintptr_t cookie = 0;
		uint8_t rb[256];
		for (int k = 0; k < 10 && !cookie; k++) {
			size_t gotn = 0;
			bwr(fd, NULL, 0, rb, sizeof rb, &gotn);
			for (size_t i = 0; i + 4 <= gotn;) {
				uint32_t c;
				memcpy(&c, rb + i, 4);
				i += 4;
				if (c == BR_DEAD_BINDER) {
					memcpy(&cookie, rb + i, 8);
					i += 8;
				} else if (c == BR_INCREFS || c == BR_ACQUIRE || c == BR_RELEASE || c == BR_DECREFS) {
					i += 16;
				} else if (c == BR_CLEAR_DEATH_NOTIFICATION_DONE) {
					i += 8;
				}
			}
		}
		int32_t v = 1, r = 0;
		size_t rn = 4;
		int dead_rc = transact(fd, h, DOUBLE, &v, 4, NULL, 0, 0, &r, &rn);
		snprintf(d, sizeof d, "cookie %#llx, call after death rc %d", (unsigned long long)cookie, dead_rc);
		check("death notification", cookie == 0xD1ED && dead_rc == -1, d);
	}

	kill(reg, SIGKILL);
	waitpid(reg, NULL, 0);
	printf("[bindtest] SUMMARY %d/%d\n", passed, total);
	return passed == total ? 0 : 1;
}
