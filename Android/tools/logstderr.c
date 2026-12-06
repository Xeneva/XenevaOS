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
 * liblogstderr -- Android log messages to stderr, for Android programs run
 * on the host under qemu-aarch64 (Android/tools/bootimage.sh): preloaded
 * (LD_PRELOAD), it takes the place of liblog's writers, which would send
 * to a log daemon the host does not have.
 */

#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

struct log_message {
	size_t struct_size;
	int32_t buffer_id;
	int32_t priority;
	const char* tag;
	const char* file;
	uint32_t line;
	const char* message;
};

static const char letters[] = "??VDIWEFS";

static void out(int prio, const char* tag, const char* msg) {
	fprintf(stderr, "%c/%s: %s\n", prio >= 0 && prio < 9 ? letters[prio] : '?', tag ? tag : "",
			msg ? msg : "");
}

void __android_log_write_log_message(struct log_message* m) {
	out(m->priority, m->tag, m->message);
}

int __android_log_buf_write(int buf, int prio, const char* tag, const char* text) {
	(void)buf;
	out(prio, tag, text);
	return 1;
}

int __android_log_write(int prio, const char* tag, const char* text) {
	out(prio, tag, text);
	return 1;
}

int __android_log_is_loggable(int prio, const char* tag, int def) {
	(void)prio;
	(void)tag;
	(void)def;
	return 1;
}
