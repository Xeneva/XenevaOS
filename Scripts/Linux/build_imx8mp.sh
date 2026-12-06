#!/bin/bash
set -e
#
# build_imx8mp.sh -- XenevaOS for the Toradex Verdin iMX8M Plus
#
# Boot chain: U-Boot (on the module's eMMC, runs at EL2) -> bootefi
#   EFI/BOOT/BOOTAA64.EFI (BootAA64, BOARD=imx8mp) -> EFI/XENEVA/xnkrnl.exe
#   (KernelAA64, BOARD=imx8mp, __TARGET_BOARD_IMX8MP_VERDIN_DAHLIA__) with
#   initrd.img (FAT32 root file system) loaded next to it.
#
# Toradex's U-Boot offers no GOP framebuffer, so the kernel boots headless
# on UART3, the Verdin debug UART (USB-C debug port on the Dahlia /
# Development Board), 115200 8N1. hdmi.dll then brings up HDMI (LCDIF3 ->
# PVI -> HDMI TX -> Samsung PHY, mode from the display's EDID or a display
# profile) and the kernel console moves onto it; init's --term shell (xesh)
# stays on UART3, the desktop (--desktop) runs on HDMI.
#
# Usage: Scripts/Linux/build_imx8mp.sh [options]
#   --skip-build          Repack Build/imx8mp from the last build.
#   --desktop             Build init for the desktop (DeodhaiXR on HDMI)
#                         instead of --term.
#   --term=CMD            Console mode, init runs CMD instead of xesh
#                         (written to /shell.cnf, max 128 chars).
#   --no-hdmi             Leave hdmi.dll (HDMI output) out of /board.cnf.
#   --no-usb              Leave dwc3.dll (USB host: the Dahlia's USB-A ports
#                         behind its USB5744 hub) out of /board.cnf.
#   --no-audio            Leave imx8snd.dll (the Dahlia's headphone jack:
#                         WM8904 codec, SAI1, SDMA2) out of /board.cnf.
#   --no-gpu              Leave vivante.dll (GC520L 2D / GC7000UL 3D GPU,
#                         /dev/vivante) out of /board.cnf.
#   --no-vpu              Leave vpu.dll (Hantro G1 / G2 video decoders,
#                         /dev/vpu) out of /board.cnf.
#   --display=ID          HDMI display profile from Drivers/hdmi/edid/
#                         displays.cpp (e.g. waveshare35: Waveshare 3.5"
#                         HDMI LCD, driven at 640x480). Default: auto, the
#                         mode comes from the display's EDID.
#   --no-hdmi-power       Kernel skips the HDMIMIX power/clock bring-up at boot.
#   --force-user-apps     Rebuild all of user space (lib/llvm.sh) first.
#   --sd-size-mb=N        Size of the SD card image (default: auto).
#   --no-sd-image         Only produce Build/imx8mp/boot/ (copy it by hand).
#   --no-compress         Put initrd.img on the boot partition as is, not
#                         LZ4-compressed as initrd.lz4.
#
# Output (Build/imx8mp):
#   boot/EFI/BOOT/BOOTAA64.EFI   the loader
#   boot/EFI/XENEVA/xnkrnl.exe   the kernel
#   boot/initrd.img              root file system
#   xeneva-imx8mp.img            MBR + FAT32 partition holding boot/, for dd:
#     sudo dd if=Build/imx8mp/xeneva-imx8mp.img of=/dev/sdX bs=4M conv=fsync status=progress
#
# On the board, at the U-Boot prompt (the SD card slot is usually mmc 1;
# "mmc list" shows it):
#   load mmc 1:1 ${loadaddr} EFI/BOOT/BOOTAA64.EFI
#   bootefi ${loadaddr} ${fdtcontroladdr}

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SCRIPT_DIR="$REPO_ROOT/Scripts/Linux"

source "$SCRIPT_DIR/lib/enviorment_variables.sh"

SKIP_BUILD=0
TERM_MODE=1
TERM_CMD=""
NO_HDMI=0
HDMI_DISPLAY=auto
NO_USB=0
NO_AUDIO=0
NO_GPU=0
NO_VPU=0
NO_HDMI_POWER=0
BUILD_USER_APPS=0
SD_SIZE_MB=""
NO_SD_IMAGE=0
NO_COMPRESS=0
OUT_DIR="$REPO_ROOT/Build/imx8mp"

die() {
    printf "${STY_RED}[%s]: %s${STY_RST}\n" "$(basename "$0")" "$*" >&2
    exit 1
}

info() {
    printf "${STY_CYAN}[imx8mp]${STY_RST} %s\n" "$*"
}

print_help() {
    sed -n '4,/^REPO_ROOT=/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --skip-build) SKIP_BUILD=1 ;;
        --desktop) TERM_MODE=0 ;;
        --term) TERM_MODE=1 ;;
        --term=*) TERM_MODE=1; TERM_CMD="${1#--term=}" ;;
        --no-hdmi) NO_HDMI=1 ;;
        --display=*) HDMI_DISPLAY="${1#*=}" ;;
        --no-usb) NO_USB=1 ;;
        --no-audio) NO_AUDIO=1 ;;
        --no-gpu) NO_GPU=1 ;;
        --no-vpu) NO_VPU=1 ;;
        --no-hdmi-power) NO_HDMI_POWER=1 ;;
        --force-user-apps) BUILD_USER_APPS=1 ;;
        --sd-size-mb=*) SD_SIZE_MB="${1#*=}" ;;
        --no-sd-image) NO_SD_IMAGE=1 ;;
        --no-compress) NO_COMPRESS=1 ;;
        -h|--help) print_help; exit 0 ;;
        *) die "unknown option $1 (see --help)" ;;
    esac
    shift
done

[ "${#TERM_CMD}" -le 128 ] || die "--term=CMD is longer than init's 128 character limit."
case "$HDMI_DISPLAY" in
    ''|*[!A-Za-z0-9_-]*) die "--display=ID takes a profile id (letters, digits, _ and -)." ;;
esac
case "$SD_SIZE_MB" in
    ''|*[!0-9]*) [ -z "$SD_SIZE_MB" ] || die "--sd-size-mb must be a whole number." ;;
esac

need_tools=(clang clang++ ld.lld llvm-nm mkfs.vfat mcopy mmd mdel mdir truncate)
[ "$NO_SD_IMAGE" -eq 1 ] || need_tools+=(sfdisk)
for t in "${need_tools[@]}"; do
    command -v "$t" >/dev/null 2>&1 || die "$t not found (mtools, dosfstools, util-linux, clang/lld)."
done

mkdir -p "$OUT_DIR"
cd "$REPO_ROOT"

# --- Build ---

if [ "$SKIP_BUILD" -eq 0 ]; then
    if [ "$BUILD_USER_APPS" -eq 1 ]; then
        info "Rebuilding user space (lib/llvm.sh, BOARD=imx8mp)..."
        BOARD=imx8mp
        SKIP_BOOTAA64=1
        STATIC_COMPONENTS=0
        export BOARD SKIP_BOOTAA64 STATIC_COMPONENTS BUILD_USER_APPS
        pushd "$SCRIPT_DIR" >/dev/null
        source ./lib/llvm.sh
        popd >/dev/null
    fi

    info "Building the EFI loader (BootAA64, BOARD=imx8mp)..."
    ( cd BootAA64 && make BOARD=imx8mp clean >/dev/null && make BOARD=imx8mp llvm ) \
        || die "BootAA64 failed to build."

    info "Building the kernel (KernelAA64, BOARD=imx8mp)..."
    hdmi_flag=0
    [ "$NO_HDMI_POWER" -eq 1 ] && hdmi_flag=1
    ( cd KernelAA64 && make BOARD=imx8mp clean >/dev/null && \
      make BOARD=imx8mp IMX8MP_NO_HDMI_POWER="$hdmi_flag" llvm -j"$(nproc)" ) \
        || die "KernelAA64 failed to build."

    # init picks desktop or console at build time. Build it here, stash a
    # copy, then put the tree's desktop build back so the QEMU flow
    # (--skip-build) never picks up a console-only init by accident.
    if [ "$TERM_MODE" -eq 1 ]; then
        info "Building init.exe (console only, --term)..."
        ( cd Process/Init && make clean >/dev/null && make BLEED_FLAGS="-D__XENEVA_TERM__" llvm ) \
            || die "init.exe failed to build."
    else
        info "Building init.exe (desktop)..."
        ( cd Process/Init && make clean >/dev/null && make llvm ) || die "init.exe failed to build."
    fi
    cp -f Process/Init/init.exe "$OUT_DIR/init.exe"
    if [ "$TERM_MODE" -eq 1 ]; then
        info "Restoring the tree's desktop init.exe..."
        ( cd Process/Init && make clean >/dev/null && make llvm >/dev/null ) \
            || info "warning: could not rebuild the desktop init.exe; rebuild Process/Init by hand."
    fi

    cp -f BootAA64/Build-imx8mp/EFI/BOOT/BOOTAA64.efi "$OUT_DIR/BOOTAA64.efi"
    cp -f KernelAA64/KernelAA64_imx8mp.exe "$OUT_DIR/xnkrnl.exe"
    cp -f KernelAA64/KernelAA64_imx8mp.lib "$OUT_DIR/KernelAA64_imx8mp.lib"
    printf '%s\n' "$TERM_MODE" > "$OUT_DIR/.term_mode"
else
    info "--skip-build: repacking the last build in $OUT_DIR."
    for f in BOOTAA64.efi xnkrnl.exe init.exe KernelAA64_imx8mp.lib; do
        [ -f "$OUT_DIR/$f" ] || die "$OUT_DIR/$f missing; run once without --skip-build."
    done
    if [ "$(cat "$OUT_DIR/.term_mode" 2>/dev/null)" != "$TERM_MODE" ]; then
        die "the stored init.exe was built for the other mode; run without --skip-build."
    fi
fi

if [ "$NO_HDMI" -eq 0 ]; then
    info "Building the HDMI driver (hdmi.dll: LCDIF3, PVI, HDMI TX, Samsung PHY)..."
    link_log="$(mktemp)"
    info "HDMI display profile: $HDMI_DISPLAY"
    ( cd Drivers/hdmi && make clean >/dev/null && \
      make KERNEL_LIB="$OUT_DIR/KernelAA64_imx8mp.lib" HDMI_DISPLAY="$HDMI_DISPLAY" ) \
        >"$link_log" 2>&1 || { cat "$link_log"; rm -f "$link_log"; die "hdmi.dll failed to build."; }
    # -force:unresolved turns a missing kernel export into a call to 0
    if grep -q "undefined symbol" "$link_log"; then
        grep "undefined symbol" "$link_log"
        rm -f "$link_log"
        die "hdmi.dll imports a symbol the kernel does not export."
    fi
    rm -f "$link_log"
    cp -f Drivers/hdmi/hdmi.dll "$OUT_DIR/hdmi.dll"
fi

if [ "$NO_USB" -eq 0 ]; then
    info "Building the USB host driver (dwc3.dll, BOARD=imx8mp: USB_2 + hubs, HID)..."
    link_log="$(mktemp)"
    ( cd Drivers/USB/dwc3 && make clean >/dev/null && \
      make BOARD=imx8mp KERNEL_LIB="$OUT_DIR/KernelAA64_imx8mp.lib" ) \
        >"$link_log" 2>&1 || { cat "$link_log"; rm -f "$link_log"; die "dwc3.dll failed to build."; }
    rm -f "$link_log"
    cp -f Drivers/USB/dwc3/dwc3.dll "$OUT_DIR/dwc3.dll"
    # leave the tree's dwc3 objects as the Pi 5 build expects them
    ( cd Drivers/USB/dwc3 && make clean >/dev/null )
fi

if [ "$NO_AUDIO" -eq 0 ]; then
    info "Building the audio driver (imx8snd.dll: WM8904 headphone jack, SAI1, SDMA2)..."
    link_log="$(mktemp)"
    ( cd Drivers/Sound/imx8mp && make clean >/dev/null && \
      make KERNEL_LIB="$OUT_DIR/KernelAA64_imx8mp.lib" ) \
        >"$link_log" 2>&1 || { cat "$link_log"; rm -f "$link_log"; die "imx8snd.dll failed to build."; }
    rm -f "$link_log"
    cp -f Drivers/Sound/imx8mp/imx8snd.dll "$OUT_DIR/imx8snd.dll"
fi

if [ "$NO_GPU" -eq 0 ]; then
    info "Building the GPU driver (vivante.dll: GC520L 2D, GC7000UL 3D)..."
    link_log="$(mktemp)"
    ( cd Drivers/GPU/vivante && make clean >/dev/null && \
      make KERNEL_LIB="$OUT_DIR/KernelAA64_imx8mp.lib" ) \
        >"$link_log" 2>&1 || { cat "$link_log"; rm -f "$link_log"; die "vivante.dll failed to build."; }
    rm -f "$link_log"
    cp -f Drivers/GPU/vivante/vivante.dll "$OUT_DIR/vivante.dll"
fi

if [ "$NO_VPU" -eq 0 ]; then
    info "Building the video decoder driver (vpu.dll: Hantro G1 H.264, G2)..."
    link_log="$(mktemp)"
    ( cd Drivers/VPU/imx8mp && make clean >/dev/null && \
      make KERNEL_LIB="$OUT_DIR/KernelAA64_imx8mp.lib" ) \
        >"$link_log" 2>&1 || { cat "$link_log"; rm -f "$link_log"; die "vpu.dll failed to build."; }
    rm -f "$link_log"
    cp -f Drivers/VPU/imx8mp/vpu.dll "$OUT_DIR/vpu.dll"
fi

# --- Android programs (Android/README.md) ---
# Staged and rebuilt here when the NDK is present, then packed like any
# resource: the Android files extract.py and bootimage.sh made (system,
# APEXes, the ART boot image, Android/config), ndkdemo.elf (the bionic
# window demo), and the Java demo (artrun.elf, java/hello.dex,
# libxecanvas.so). The test programs Android/tests builds are QEMU
# material and stay out (pack_excluded).
if [ -d ../toolchains/android-ndk-r27c ] || [ -n "${ANDROID_NDK:-}" ]; then
    for android_build in Android/tests/build.sh Android/apps/build.sh Android/java/build.sh; do
        [ -x "$android_build" ] || continue
        "$android_build" >/dev/null 2>&1 || info "Note: $android_build failed; packing what is staged."
    done
fi
for staged in ndkdemo.elf artrun.elf java system apex linkerconfig system/framework/arm64/boot.art; do
    [ -e "Resources/resources/$staged" ] && info "Android: packing $staged"
done

# --- initrd.img: the root file system ---

INITRD="$OUT_DIR/initrd.img"
resources_mb=$(du -sm Resources/resources | cut -f1)
# the content, 10% for FAT's own, and 48 MiB free: the loader reads all of
# it into RAM (Android apps keep their data in the kernel's datafs, not here)
initrd_size_mb=$(( resources_mb + resources_mb / 10 + 48 ))
[ "$initrd_size_mb" -ge 96 ] || initrd_size_mb=96

pack_excluded() {
    case "$1" in
        # QEMU virtio and PCI drivers: the Verdin has neither
        virtnet.dll|virtgpu.dll|virtsnd.dll|virtblk.dll|nvme.dll|wifi.dll)
            return 0 ;;
        # init and the board configuration are written below
        init.exe|cores.cnf|board.cnf|wdog.cnf|shell.cnf|audrv.cnf)
            return 0 ;;
        # DCL self-test and the musl samples are QEMU test material
        dcltest.exe|hello.elf|musl.elf|abitest.elf|dyntest.elf|sigtest.elf|proctest.elf|bindtest.elf|shmtest.elf|smtest.elf|memtest.elf|runall.elf)
            return 0 ;;
    esac
    return 1
}

info "Creating ${initrd_size_mb}MB FAT32 initrd.img..."
rm -f "$INITRD"
truncate -s "${initrd_size_mb}M" "$INITRD"
mkfs.vfat -F 32 -n XENEVA "$INITRD" >/dev/null || die "mkfs.vfat failed on initrd.img."
for resource in Resources/resources/*; do
    pack_excluded "$(basename "$resource")" && continue
    mcopy -o -s -i "$INITRD" "$resource" ::/
done
mcopy -o -i "$INITRD" "$OUT_DIR/init.exe" ::/init.exe

if [ "$TERM_MODE" -eq 1 ]; then
    if [ -n "$TERM_CMD" ]; then
        shell_tmp="$(mktemp)"
        printf '%s\n' "$TERM_CMD" > "$shell_tmp"
        mcopy -o -i "$INITRD" "$shell_tmp" ::/shell.cnf
        rm -f "$shell_tmp"
        info "Console only: init runs \"$TERM_CMD\" on UART3"
    else
        mdir -i "$INITRD" ::/xesh.exe >/dev/null 2>&1 || die "xesh.exe missing from Resources/resources (build Process/XEShell)."
        info "Console only: init starts xesh on UART3"
    fi
fi

# The tree's audrv.cnf lists QEMU's PCI class drivers; the kernel has no
# PCI bus here, but an empty table keeps it from guessing. Without
# /audrv.cnf at all the driver manager stops before IPC and srvfs.
audrv_tmp="$(mktemp)"
printf '(0)\r\n' > "$audrv_tmp"
mcopy -o -i "$INITRD" "$audrv_tmp" ::/audrv.cnf
rm -f "$audrv_tmp"

board_entries=()
if [ "$NO_HDMI" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/hdmi.dll" ::/hdmi.dll
    board_entries+=("[IMX8MP-HDMI]/hdmi.dll|")
fi
if [ "$NO_USB" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/dwc3.dll" ::/dwc3.dll
    board_entries+=("[IMX8MP-DWC3]/dwc3.dll|")
fi
if [ "$NO_AUDIO" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/imx8snd.dll" ::/imx8snd.dll
    board_entries+=("[IMX8MP-SND]/imx8snd.dll|")
fi
if [ "$NO_GPU" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/vivante.dll" ::/vivante.dll
    board_entries+=("[IMX8MP-GPU]/vivante.dll|")
fi
if [ "$NO_VPU" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/vpu.dll" ::/vpu.dll
    board_entries+=("[IMX8MP-VPU]/vpu.dll|")
fi
board_tmp="$(mktemp)"
printf '(%d)\r\n' "${#board_entries[@]}" > "$board_tmp"
[ "${#board_entries[@]}" -eq 0 ] || printf '%s\r\n' "${board_entries[@]}" >> "$board_tmp"
mcopy -o -i "$INITRD" "$board_tmp" ::/board.cnf
rm -f "$board_tmp"
[ "${#board_entries[@]}" -eq 0 ] || info "Board drivers (/board.cnf): ${board_entries[*]}"

# --- boot/: what goes on the FAT partition U-Boot reads ---

BOOT_DIR="$OUT_DIR/boot"
rm -rf "$BOOT_DIR"
mkdir -p "$BOOT_DIR/EFI/BOOT" "$BOOT_DIR/EFI/XENEVA"
cp -f "$OUT_DIR/BOOTAA64.efi" "$BOOT_DIR/EFI/BOOT/BOOTAA64.EFI"
cp -f "$OUT_DIR/xnkrnl.exe" "$BOOT_DIR/EFI/XENEVA/xnkrnl.exe"
# compressed: the loader reads half the bytes from the USB stick / SD card
# and decompresses them (BootAA64/lz4.cpp). --no-compress: initrd.img as is
if [ "$NO_COMPRESS" -eq 0 ] && command -v lz4 >/dev/null 2>&1; then
    info "Compressing the root file system (initrd.lz4)..."
    lz4 -9 -q -f --content-size "$INITRD" "$BOOT_DIR/initrd.lz4" || die "lz4 failed on initrd.img."
    ROOTFS="$BOOT_DIR/initrd.lz4"
else
    cp -f "$INITRD" "$BOOT_DIR/initrd.img"
    ROOTFS="$BOOT_DIR/initrd.img"
fi
# no resolution menu: there is no GOP to pick a mode on
: > "$BOOT_DIR/NOMENU"

# --- SD card image ---

SD_IMG="$OUT_DIR/xeneva-imx8mp.img"
if [ "$NO_SD_IMAGE" -eq 0 ]; then
    boot_used_mb=$(( $(du -sm "$BOOT_DIR" | cut -f1) + 8 ))
    if [ -n "$SD_SIZE_MB" ]; then
        sd_mb="$SD_SIZE_MB"
    else
        sd_mb=$(( boot_used_mb + 64 ))
        [ "$sd_mb" -ge 256 ] || sd_mb=256
    fi
    sd_mb=$(( (sd_mb + 3) / 4 * 4 ))
    # one FAT32 (LBA, 0x0c) partition at 4 MiB
    part_start=8192
    part_sectors=$(( sd_mb * 2048 - part_start ))
    [ $(( part_sectors / 2048 )) -gt "$boot_used_mb" ] || die "--sd-size-mb=$sd_mb is too small (boot files need ${boot_used_mb}MB)."
    info "Creating ${sd_mb}MB SD card image $(basename "$SD_IMG")..."
    rm -f "$SD_IMG"
    truncate -s "${sd_mb}M" "$SD_IMG"
    printf 'label: dos\nstart=%s, type=c, bootable\n' "$part_start" | sfdisk --quiet "$SD_IMG"
    mkfs.vfat -F 32 -S 512 -n XENEVABOOT -h "$part_start" --offset "$part_start" "$SD_IMG" $(( part_sectors / 2 )) >/dev/null \
        || die "mkfs.vfat failed on the SD image."
    sd_part="$SD_IMG@@$(( part_start * 512 ))"
    for entry in "$BOOT_DIR"/*; do
        mcopy -o -s -i "$sd_part" "$entry" ::/
    done
fi

echo
printf "${STY_GREEN}[imx8mp] Done.${STY_RST}\n"
echo "    Loader      : $BOOT_DIR/EFI/BOOT/BOOTAA64.EFI"
echo "    Kernel      : $BOOT_DIR/EFI/XENEVA/xnkrnl.exe"
echo "    Root fs     : $ROOTFS"
if [ "$NO_SD_IMAGE" -eq 0 ]; then
    echo "    SD image    : $SD_IMG"
    echo "                  sudo dd if=\"$SD_IMG\" of=/dev/sdX bs=4M conv=fsync status=progress"
fi
echo "    Console     : UART3 (Verdin debug UART), 115200 8N1"
echo "    U-Boot      : load mmc 1:1 \${loadaddr} EFI/BOOT/BOOTAA64.EFI"
echo "                  bootefi \${loadaddr} \${fdtcontroladdr}"
