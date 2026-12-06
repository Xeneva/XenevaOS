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
 * artrun -- start Java on Android's runtime: dalvikvm from the ART APEX with
 * the environment Android's init would give it (APEX roots, the boot class
 * path of the core libraries, library search path).
 *
 *   artrun.elf                      the Hello program (/java/hello.dex)
 *   artrun.elf CLASS [CLASSPATH]    another main class
 *   artrun.elf -- ARGS...           dalvikvm's own arguments
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ART "/apex/com.android.art"
#define I18N "/apex/com.android.i18n"

int main(int argc, char** argv) {
	setenv("ANDROID_ROOT", "/system", 1);
	setenv("ANDROID_DATA", "/data", 1);
	setenv("ANDROID_ART_ROOT", ART, 1);
	setenv("ANDROID_I18N_ROOT", I18N, 1);
	setenv("ANDROID_TZDATA_ROOT", "/apex/com.android.tzdata", 1);
	/* the APEXes' libraries, then the system's; the runtime APEX's bionic
	 * last (libdl_android.so), so one libc is used */
	setenv("LD_LIBRARY_PATH",
		   ART "/lib64:" I18N "/lib64:/apex/com.android.os.statsd/lib64:/apex/com.android.adbd/lib64:"
			   "/system/lib64:/apex/com.android.runtime/lib64/bionic",
		   1);
	/* the core libraries; the same list is what boot images are made of */
	const char* bcp = ART "/javalib/core-oj.jar:" ART "/javalib/core-libart.jar:" ART
						  "/javalib/okhttp.jar:" ART "/javalib/bouncycastle.jar:" ART
						  "/javalib/apache-xml.jar:" I18N "/javalib/core-icu4j.jar";
	setenv("BOOTCLASSPATH", bcp, 1);
	setenv("DEX2OATBOOTCLASSPATH", bcp, 1);

	char* args[64];
	int n = 0;
	args[n++] = (char*)ART "/bin/dalvikvm64";
	if (argc > 1 && !strcmp(argv[1], "--")) {
		for (int i = 2; i < argc && n < 62; i++)
			args[n++] = argv[i];
	} else {
		/* the boot image Android/tools/bootimage.sh builds: the core
		 * libraries compiled ahead of time (without it ART falls back to
		 * "imageless" running, minutes to start); app code interpreted,
		 * no JIT yet */
		args[n++] = (char*)"-Ximage:/system/framework/boot.art";
		args[n++] = (char*)"-Xnoimage-dex2oat";
		args[n++] = (char*)"-Xusejit:false";
		args[n++] = (char*)"-cp";
		args[n++] = argc > 2 ? argv[2] : (char*)"/java/hello.dex";
		args[n++] = argc > 1 ? argv[1] : (char*)"Hello";
	}
	args[n] = NULL;
	printf("[artrun] %s", args[0]);
	for (int i = 1; i < n; i++)
		printf(" %s", args[i]);
	printf("\n");
	fflush(stdout);
	execv(args[0], args);
	perror("[artrun] exec dalvikvm64");
	return 127;
}
