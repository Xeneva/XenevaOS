#!/bin/bash
# Android NDK programs with XenevaOS windows (Android/xewin):
#   /ndkdemo.elf   dynamically linked against the system image's bionic
set -e
cd "$(dirname "$0")"
NDK="${ANDROID_NDK:-../../../toolchains/android-ndk-r27c}"
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
[ -x "$CC" ] || { echo "no NDK clang at $CC (set ANDROID_NDK)"; exit 1; }
"$CC" -O2 -Wall -I../xewin -I../../Libs/Chitralekha -o ndkdemo.elf ndkdemo/ndkdemo.c ../xewin/xewin.c -lm
cp -f ndkdemo.elf ../../Resources/resources/
echo "ndkdemo.elf -> Resources/resources"
