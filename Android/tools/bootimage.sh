#!/bin/bash
# Build ART's boot image for XenevaOS: the core libraries (the boot class
# path artrun.elf gives dalvikvm) compiled ahead of time to arm64, so ART
# starts from a ready heap instead of initializing every core class in the
# interpreter. Android's own dex2oat64 (the ART APEX) runs on the host under
# qemu-aarch64 with the staged Android root as its file system prefix.
#
#   Android/tools/bootimage.sh [ANDROID_ROOT]
#   -> ANDROID_ROOT/system/framework/arm64/boot*.{art,oat,vdex}
#
# Then, when the framework is staged (system/framework/framework.jar), an
# extension of it for the framework's jars (boot-framework*.art), compiled
# with Android's boot profile (speed-profile): what app_process runs.
# The class path order is apprun.c's.
#
# Needs qemu-user (qemu-aarch64) and the APEXes extract.py unpacked
# (apex:com.android.art apex:com.android.i18n apex:com.android.runtime ...).
set -e
cd "$(dirname "$0")"
R="$(realpath "${1:-../../../toolchains/android-root}")"
NDK="${ANDROID_NDK:-$(realpath ../../../toolchains/android-ndk-r27c)}"
CC="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android29-clang"
OUT="$R/system/framework/arm64"
mkdir -p "$R/host" "$R/data" "$R/linkerconfig" "$OUT"
cp -f ../config/linkerconfig/ld.config.txt "$R/linkerconfig/"
"$CC" -O2 -shared -fPIC -o "$R/host/liblogstderr.so" logstderr.c

# Android/config/bootclasspath.txt: six core jars, then the framework's
ALL=$(grep -v '^#' ../config/bootclasspath.txt)
JARS=$(echo "$ALL" | head -6 | tr '\n' ' ')
ARGS=()
for j in $JARS; do
    ARGS+=("--dex-file=$R$j" "--dex-location=$j")
done
LIBS=/apex/com.android.art/lib64:/apex/com.android.i18n/lib64:/apex/com.android.os.statsd/lib64
LIBS=$LIBS:/apex/com.android.adbd/lib64:/system/lib64:/apex/com.android.runtime/lib64/bionic
rm -f "$OUT"/boot*
QEMU_LD_PREFIX="$R" qemu-aarch64 \
    -E LD_PRELOAD=/host/liblogstderr.so -E LD_LIBRARY_PATH=$LIBS \
    -E ANDROID_ROOT=/system -E ANDROID_ART_ROOT=/apex/com.android.art \
    -E ANDROID_I18N_ROOT=/apex/com.android.i18n -E ANDROID_DATA="$R/data" \
    "$R/apex/com.android.art/bin/dex2oat64" \
    --runtime-arg -Xms64m --runtime-arg -Xmx1g \
    "${ARGS[@]}" \
    --image="$OUT/boot.art" --oat-file="$OUT/boot.oat" \
    --oat-location=/system/framework/arm64/boot.oat \
    --instruction-set=arm64 --instruction-set-features=default \
    --compiler-filter=speed --base=0x70000000 --android-root=/system \
    --generate-mini-debug-info -j"$(nproc)"

FW=/system/framework
EXT=$(echo "$ALL" | tail -n +7 | tr '\n' ' ')
if [ -f "$R$FW/framework.jar" ]; then
    BCP=""
    for j in $JARS $EXT; do BCP="$BCP${BCP:+:}$j"; done
    EARGS=()
    for j in $EXT; do
        EARGS+=("--dex-file=$R$j" "--dex-location=$j")
    done
    QEMU_LD_PREFIX="$R" qemu-aarch64 \
        -E LD_PRELOAD=/host/liblogstderr.so -E LD_LIBRARY_PATH=$LIBS \
        -E ANDROID_ROOT=/system -E ANDROID_ART_ROOT=/apex/com.android.art \
        -E ANDROID_I18N_ROOT=/apex/com.android.i18n -E ANDROID_DATA="$R/data" \
        "$R/apex/com.android.art/bin/dex2oat64" \
        --runtime-arg -Xms64m --runtime-arg -Xmx512m \
        --runtime-arg -Xbootclasspath:"$BCP" --runtime-arg -Xbootclasspath-locations:"$BCP" \
        --boot-image=/system/framework/boot.art \
        "${EARGS[@]}" \
        --image="$OUT/boot-framework.art" --oat-file="$OUT/boot-framework.oat" --single-image \
        --oat-location=/system/framework/arm64/boot-framework.oat \
        --instruction-set=arm64 --instruction-set-features=default \
        --compiler-filter=speed-profile --profile-file="$R/system/etc/boot-image.prof" \
        --dirty-image-objects="$R/system/etc/dirty-image-objects" \
        --android-root=/system --generate-mini-debug-info -j"$(nproc)"
    # one image for the whole extension, named as dalvik.vm.boot-image says
    # (dex2oat names it after its first jar)
    for ext in art oat vdex; do
        mv -f "$OUT/boot-framework-framework.$ext" "$OUT/boot-framework.$ext"
    done
fi
ls -la "$OUT"
