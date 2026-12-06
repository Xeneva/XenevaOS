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
 * apprun -- Java programs with Android's framework: app_process64 (the way
 * Android starts its own Java tools and, with --zygote, its apps), with
 * the environment Android's init would give it -- the boot class path of
 * the core, framework and framework-APEX jars -- after starting Android's
 * servicemanager, through which the framework finds its services.
 *
 *   apprun.elf CLASS [ARGS...]      main class from /java/hello.dex
 *
 * VM options come from system properties as on Android
 * (dalvik.vm.boot-image, dalvik.vm.usejit: Hal/linux_props.c defaults).
 */

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/system_properties.h>
#include <sys/wait.h>

#define ART "/apex/com.android.art"
#define I18N "/apex/com.android.i18n"
#define FW "/system/framework"

/* Android/config/bootclasspath.txt, joined by Android/java/build.sh */
#include "bcp.h"
static const char* bcp = XENEVA_BOOTCLASSPATH;

static void sleep_ms(long ms) {
	struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

int main(int argc, char** argv) {
	setenv("ANDROID_ROOT", "/system", 1);
	setenv("ANDROID_DATA", "/data", 1);
	setenv("ANDROID_STORAGE", "/storage", 1);
	setenv("ANDROID_ART_ROOT", ART, 1);
	setenv("ANDROID_I18N_ROOT", I18N, 1);
	setenv("ANDROID_TZDATA_ROOT", "/apex/com.android.tzdata", 1);
	setenv("ANDROID_ASSETS", "/system/app", 1);
	setenv("BOOTCLASSPATH", bcp, 1);
	setenv("DEX2OATBOOTCLASSPATH", bcp, 1);
	setenv("CLASSPATH", "/java/hello.dex", 1);

	/* the service manager, once */
	char ready[PROP_VALUE_MAX] = {0};
	__system_property_get("servicemanager.ready", ready);
	if (strcmp(ready, "true") != 0) {
		pid_t sm = fork();
		if (sm == 0) {
			execl("/system/bin/servicemanager", "servicemanager", (char*)NULL);
			_exit(127);
		}
		for (int i = 0; i < 50; i++) {
			sleep_ms(100);
			__system_property_get("servicemanager.ready", ready);
			if (!strcmp(ready, "true"))
				break;
		}
		printf("[apprun] servicemanager %s\n", strcmp(ready, "true") ? "did not start" : "ready");
	}

	char* args[64];
	int n = 0;
	args[n++] = (char*)"/system/bin/app_process64";
	args[n++] = (char*)"-cp";
	args[n++] = (char*)"/java/hello.dex";
	args[n++] = (char*)"/system/bin";
	args[n++] = argc > 1 ? argv[1] : (char*)"xeneva.demo.FrameworkDemo";
	for (int i = 2; i < argc && n < 62; i++)
		args[n++] = argv[i];
	args[n] = NULL;
	printf("[apprun] %s ... %s\n", args[0], args[4]);
	fflush(stdout);
	execv(args[0], args);
	perror("[apprun] exec app_process64");
	return 127;
}
