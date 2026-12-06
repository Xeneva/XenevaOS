#!/bin/bash
# appoat.sh -- compile the application packages AppHost runs ahead of time.
#
# An APK without compiled code costs, every time it starts: ART verifies
# all its classes (and AndroidX's), then interprets them (no JIT here).
# dex2oat64, run on the host under qemu-user like bootimage.sh, writes
# the compiled code where ART looks for it next to the APK:
#   /apps/X.apk -> /apps/oat/arm64/X.odex + X.vdex
#
#   Android/tools/appoat.sh [ANDROID_ROOT]
#
# Input: ../toolchains/apks/*.apk; output: ANDROID_ROOT/apps (the APKs and
# their oat/ directory), which Android/java/build.sh copies to /apps.
# Needs the boot images (bootimage.sh) and qemu-user (qemu-aarch64).
# The class loader context is an app's own: a PathClassLoader whose parent
# is the boot class loader (PCL[]). If the runtime's differs, ART ignores
# the odex and the APK runs as before (verified and interpreted).
set -e
cd "$(dirname "$0")"
R="$(realpath "${1:-../../../toolchains/android-root}")"
APKS="$(realpath ../../../toolchains/apks)"
OUT="$R/apps/oat/arm64"
mkdir -p "$OUT" "$R/data"
[ -f "$R/host/liblogstderr.so" ] || { echo "run bootimage.sh first (host/liblogstderr.so)"; exit 1; }

BCP=$(grep -v '^#' ../config/bootclasspath.txt | paste -sd:)
LIBS=/apex/com.android.art/lib64:/apex/com.android.i18n/lib64:/apex/com.android.os.statsd/lib64
LIBS=$LIBS:/apex/com.android.adbd/lib64:/system/lib64:/apex/com.android.runtime/lib64/bionic

for apk in "$APKS"/*.apk; do
    name=$(basename "$apk" .apk)
    cp -f "$apk" "$R/apps/$name.apk"
    echo "appoat: $name"
    QEMU_LD_PREFIX="$R" qemu-aarch64 \
        -E LD_PRELOAD=/host/liblogstderr.so -E LD_LIBRARY_PATH=$LIBS \
        -E ANDROID_ROOT=/system -E ANDROID_ART_ROOT=/apex/com.android.art \
        -E ANDROID_I18N_ROOT=/apex/com.android.i18n -E ANDROID_DATA="$R/data" \
        "$R/apex/com.android.art/bin/dex2oat64" \
        --runtime-arg -Xms64m --runtime-arg -Xmx512m \
        --runtime-arg -Xbootclasspath:"$BCP" --runtime-arg -Xbootclasspath-locations:"$BCP" \
        --boot-image=/system/framework/boot.art:/system/framework/boot-framework.art \
        --dex-file="$R/apps/$name.apk" --dex-location="/apps/$name.apk" \
        --oat-file="$OUT/$name.odex" --oat-location="/apps/oat/arm64/$name.odex" \
        --class-loader-context='PCL[]' \
        --instruction-set=arm64 --instruction-set-features=default \
        --compiler-filter=speed --android-root=/system -j"$(nproc)" \
        2>&1 | grep -v "^$" | tail -3 || true
done
ls -la "$OUT"
