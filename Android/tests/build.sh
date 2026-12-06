#!/bin/bash
# Builds the Android ABI tests with the NDK and stages them, with the
# Android files they run against, into Resources/resources:
#   /abitest.elf   static bionic (Android/tests/abitest.c)
#   /dyntest.elf   dynamically linked (Android/tests/dyntest.c)
#   /sigtest.elf   static, signals and processes (Android/tests/sigtest.c)
#   /proctest.elf  static, /proc and /sys (Android/tests/proctest.c)
#   /bindtest.elf  static, binder IPC (Android/tests/bindtest.c)
#   /shmtest.elf   static, memfd shared memory (Android/tests/shmtest.c)
#   /smtest.elf    static, Android's servicemanager (Android/tests/smtest.c)
#   /system/...    Android 15's linker64, libc/libm/libdl and sh, from
#                  ANDROID_ROOT (extracted from the emulator system image;
#                  see Android/README.md). Not part of the repository.
#   ANDROID_NDK   the NDK (default ../../../toolchains/android-ndk-r27c)
#   ANDROID_ROOT  default ../../../toolchains/android-root
set -e
cd "$(dirname "$0")"
NDK="${ANDROID_NDK:-../../../toolchains/android-ndk-r27c}"
ROOT="${ANDROID_ROOT:-../../../toolchains/android-root}"
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
[ -x "$CC" ] || { echo "no NDK clang at $CC (set ANDROID_NDK)"; exit 1; }
"$CC" -O2 -static -Wall -o abitest.elf abitest.c
"$CC" -O2 -Wall -o dyntest.elf dyntest.c -lm -ldl
"$CC" -O2 -static -Wall -o sigtest.elf sigtest.c
"$CC" -O2 -static -Wall -o proctest.elf proctest.c
"$CC" -O2 -static -Wall -o bindtest.elf bindtest.c
"$CC" -O2 -static -Wall -o shmtest.elf shmtest.c
"$CC" -O2 -static -Wall -o smtest.elf smtest.c
"$CC" -O2 -static -Wall -o memtest.elf memtest.c
"$CC" -O2 -static -Wall -o runall.elf runall.c
cp -f abitest.elf dyntest.elf sigtest.elf proctest.elf bindtest.elf shmtest.elf smtest.elf memtest.elf runall.elf ../../Resources/resources/
echo "abitest.elf dyntest.elf sigtest.elf proctest.elf bindtest.elf shmtest.elf smtest.elf memtest.elf runall.elf -> Resources/resources"
# the Android partitions Android/tools/extract.py staged: system, vendor,
# product, system_ext (and apex once there)
for part in system vendor product system_ext apex; do
    [ -d "$ROOT/$part" ] || continue
    mkdir -p ../../Resources/resources/$part
    cp -rf "$ROOT/$part/." ../../Resources/resources/$part/
    echo "$ROOT/$part -> Resources/resources/$part"
done
# XenevaOS's own Android configuration (Android/config): the linker's
# namespaces and the public library list, over the image's
mkdir -p ../../Resources/resources/linkerconfig ../../Resources/resources/system/etc
cp -f ../config/linkerconfig/ld.config.txt ../../Resources/resources/linkerconfig/ld.config.txt
cp -f ../config/public.libraries.txt ../../Resources/resources/system/etc/public.libraries.txt
echo "Android/config -> Resources/resources"
# APEX native libraries nothing uses stay out (Android/config/apex-libs.txt
# lists the ones kept; ART, bionic and ICU are kept whole)
pruned=0
for so in ../../Resources/resources/apex/*/lib64/*.so; do
    [ -e "$so" ] || continue
    rel="/${so#../../Resources/resources/}"
    case "$rel" in
        /apex/com.android.art/*|/apex/com.android.runtime/*|/apex/com.android.i18n/*) continue ;;
    esac
    grep -qxF "$rel" ../config/apex-libs.txt && continue
    rm -f "$so"
    pruned=$((pruned + 1))
done
echo "apex: $pruned unused native libraries left out"
# Android's writable /data: application data directories, temporary files
for d in data/data data/local/tmp data/system data/misc; do
    mkdir -p ../../Resources/resources/$d
    [ -e ../../Resources/resources/$d/keep ] || : > ../../Resources/resources/$d/keep
done
