#!/bin/bash
# Java programs for Android's runtime (ART) on XenevaOS:
#   /java/hello.dex   src/ (Hello, xeneva.graphics, xeneva.demo.JavaDemo),
#                     compiled (JDK) and dexed (d8)
#   /artrun.elf       the launcher: dalvikvm with Android's environment
#   /system/lib64/libxecanvas.so  xeneva.graphics's native side (JNI)
#   /system/lib64/libmedia_jni.so MediaPlayer on XenevaOS sound (jni/xemedia.c)
# Tools outside the repository: ../toolchains/jdk-21*, android-sdk
# (build-tools d8, platform android.jar), android-ndk-r27c.
set -e
cd "$(dirname "$0")"
TC=../../../toolchains
JDK="${JAVA_HOME:-$(ls -d $TC/jdk-21* | head -1)}"
D8="$(ls -d $TC/android-sdk/build-tools/*/d8 | head -1)"
NDK="${ANDROID_NDK:-$TC/android-ndk-r27c}"
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
OUT=../../Resources/resources
rm -rf build && mkdir -p build/classes "$OUT/java"
# against the platform's API (android.jar), for the framework programs
"$JDK/bin/javac" --release 17 -cp "$(ls -d $TC/android-sdk/platforms/android-35/android.jar)" \
    -d build/classes $(find src -name '*.java')
JAVA_HOME="$JDK" PATH="$JDK/bin:$PATH" "$D8" --release --min-api 34 --output build $(find build/classes -name '*.class')
cp -f build/classes.dex "$OUT/java/hello.dex"
"$CC" -O2 -Wall -static -o "$OUT/artrun.elf" artrun.c
# apprun's boot class path, from Android/config/bootclasspath.txt
printf '#define XENEVA_BOOTCLASSPATH "%s"\n' "$(grep -v '^#' ../config/bootclasspath.txt | paste -sd:)" > build/bcp.h
"$CC" -O2 -Wall -static -Ibuild -o "$OUT/apprun.elf" apprun.c
mkdir -p "$OUT/system/lib64"
"$CC" -O2 -Wall -shared -fPIC -I../xewin -I../../Libs/Chitralekha -o "$OUT/system/lib64/libxecanvas.so" \
    jni/xecanvas.c ../xewin/xewin.c -lm
# android.media.MediaPlayer on XenevaOS's sound device, in place of Android's
# libmedia_jni (MP3 through the Accent player's minimp3, WAV)
"$CC" -O2 -Wall -shared -fPIC -I../../Process/AudioPlayer -o "$OUT/system/lib64/libmedia_jni.so" \
    jni/xemedia.c -llog
# real application packages (from the Android system image) for AppHost
if ls $TC/apks/*.apk >/dev/null 2>&1; then
    mkdir -p "$OUT/apps"
    cp -f $TC/apks/*.apk "$OUT/apps/"
    # their compiled code (Android/tools/appoat.sh), where ART looks for it
    if [ -d "$TC/android-root/apps/oat" ]; then
        mkdir -p "$OUT/apps/oat"
        cp -rf "$TC/android-root/apps/oat/." "$OUT/apps/oat/"
    fi
fi
echo "java/hello.dex artrun.elf apprun.elf system/lib64/libxecanvas.so libmedia_jni.so apps/*.apk -> Resources/resources"
