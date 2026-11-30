#!/bin/bash
set -e

# Build + image script for XenevaOS on Raspberry Pi 5 (BCM2712, AArch64).
#
# Boot chain on the Pi 5:
#   EEPROM bootloader + firmware (no start*.elf on the card) reads config.txt
#     -> loads kernel8.img (LittleBoot) at kernel_address 0x80000,
#        xeneva.img as initramfs and the board DTB, runs TF-A (bl31) at
#        EL3 and enters LittleBoot at EL2 with x0 = DTB
#     -> LittleBoot finds EFI/XENEVA/xnkrnl.exe inside the initramfs (FAT32),
#        asks the firmware for an HDMI framebuffer, maps the kernel and jumps
#        to KernelAA64 (built with BOARD=rpi5, __TARGET_BUILD_RPI5__)
#     -> KernelAA64 mounts the same initramfs as its root file system.
#
# Same image layout as the Pi 3 (Scripts/Linux/build_rpi3.sh); the Pi 3
# board drivers (dwc2, rpisnd, rpibt, rpisd) are BCM2835 parts and are not
# packed. USB, Ethernet and the GPIO header sit behind the RP1 south bridge
# on PCIe, which has no driver yet: the desktop comes up on HDMI with the
# serial console on the debug UART.
#
# Usage: Scripts/Linux/build_rpi5.sh [OPTIONS]
#
#   --llvm                  Build with LLVM/Clang (default).
#   --gcc                   Build with GCC (aarch64-linux-gnu-).
#   --skip-build            Don't build anything; reassemble the images from the
#                           last rpi5 build (Build/rpi5/xnkrnl.exe, kernel8.img).
#   --force-user-apps       Also rebuild userspace libs/apps and redeploy them
#                           into Resources/resources/ before packing.
#   --apps=LIST             Rebuild only the listed apps (comma separated).
#   --bleed                 Streamlined profile (same meaning as the QEMU script).
#   --soak / --debug-alloc  Kernel test/debug options (same as the QEMU script).
#   --no-network            Leave the network userspace out of the image.
#   --no-audio              Leave the audio userspace out of the image.
#   --no-doom               Leave doom.exe/doom2.wad out of the image.
#   --no-netsurf            Leave NetSurf out of the image.
#   --initrd-size-mb=N      Size of xeneva.img (default: auto).
#   --sd-size-mb=N          Size of the SD card image (default: auto).
#   --initrd-addr=ADDR      Physical address the firmware loads xeneva.img at
#                           (default 0x08000000).
#   --firmware-dir=DIR      Use the Pi 5 device trees from DIR instead of
#                           fetching them (also $RPI_FIRMWARE_DIR). DIR must
#                           contain bcm2712-rpi-5-b.dtb, bcm2712d0-rpi-5-b.dtb
#                           and overlays/bcm2712d0.dtbo.
#   --firmware-ref=REF      raspberrypi/firmware git tag/branch to fetch
#                           (default 1.20250430, also $RPI_FIRMWARE_REF).
#   --out=DIR               Output directory (default Build/rpi5).
#   --no-sd-image           Only produce kernel8.img, xeneva.img and boot/.
#   --hdmi-cvt=WxH          Drive HDMI with a custom mode (hdmi_group=2,
#                           hdmi_mode=87, hdmi_cvt W H 60 6), e.g. 800x480 for
#                           the Waveshare 5"/7" HDMI touch LCDs. Without it they
#                           get a fallback mode the panel rescales, which
#                           smears text. Same option as build_rpi3.sh.
#   --fb-size=WxH           Desktop size (default: the HDMI mode's own size).
#   --desktop-size=WxH      The Pi 5 firmware drives its display from the
#                           panel's EDID, ignores hdmi_cvt and does not scale
#                           the framebuffer: Waveshare HDMI LCDs come up at
#                           1920x1080. The framebuffer stays at the mode and
#                           the kernel stretches a desktop of this size over
#                           it, so use e.g. 800x480 to fill the panel.
#                           Also rebuilds LittleBoot with --skip-build.
#   --no-usb                Leave the DWC3 USB host driver (dwc3.dll, RP1's
#                           two USB hosts) out of the image; it is loaded
#                           through /board.cnf.
#   --no-usb-write          Mount USB disks read only (dwc3.dll without
#                           USB_MSC_WRITE). Writes are on by default: the
#                           monitor and llmchat logs go to /b (usb0p1).
#   --isolate-cpus=LIST     Reserve cores for bound threads (writes /cores.cnf,
#                           e.g. --isolate-cpus=1-3): llmchat then runs its model
#                           threads one per reserved core and the desktop keeps core 0.
#   --hand                  Hand gesture pointer: pack handctl.exe and the
#                           MediaPipe hand models (fetched once into
#                           Build/models, converted by Tools/netra/tflite2nnb.py).
#                           init starts handctl, which drives the pointer from
#                           /dev/video0: knuckles move, thumb-index pinch is the
#                           left button, thumb-middle the right, two fingers
#                           scroll, a fist pauses.
#   --no-sd                 Leave the SD card driver (rpisd.dll, shared with the
#                           Pi 3) out of the image. With it, every MBR partition
#                           of the card is a vdisk.
#   --no-wifi               Leave the CYW43455 WLAN driver (cyw43455.dll, on
#                           the sdio2 host) and its firmware out of the image.
#                           So far it boots the chip's firmware, prints its
#                           console log and scans (no joining a network yet).
#   --no-bt                 Leave the on-board Bluetooth driver (rpibt.dll,
#                           built with BOARD=rpi5: uarta on GPIO24-27, BT_ON
#                           on gio 29) and its controller patch out.
#   --bt-firmware=FILE      Use FILE as the CYW43455 Bluetooth patch
#                           (BCM4345C0.hcd) instead of fetching it (also
#                           $RPI_BT_FIRMWARE). Packed as /bt43455.hcd.
#   --bt-firmware-ref=REF   RPi-Distro/bluez-firmware commit to fetch it from
#                           (also $RPI_BT_FIRMWARE_REF).
#   --maibra[=APPS]         Maibra transfers between devices
#                           (Docs/Development/Maibra.md): pack the transport
#                           daemon maibrad.exe, /maibra.cnf and the element
#                           blocks (calceq.mbk, pbframe.mbk), and rebuild what
#                           carries them (Chitralekha, DeodhaiXR, Init,
#                           Calculator, XENotes, Phulbari). init opens APPS one
#                           after another (comma separated: calc, xenotes,
#                           phulbari; default phulbari,calc,xenotes). Devices on the
#                           same network find each other by UDP broadcast
#                           (port 47801) and show as portals on the right edge
#                           of the screen while a widget is dragged.
#   --maibra-peer=IP[,NAME] Also add a device by address, for networks that
#                           keep Wi-Fi clients from seeing each other's
#                           broadcasts (e.g. the Pi 3's address).
#   --maibra-name=NAME      This device's name on the other screen
#                           (default rpi5).
#   --serve[=PORT]          Chat from a phone: Init starts llmchat --serve
#                           (the chat page on PORT, default 8080) and a window
#                           with a QR code of its address. Needs --model.
#   --worker                Hold some of the model's layers for the device that
#                           runs --serve (one model across two devices). Needs
#                           --model with the same GGUF as that device.
#   --serve-run=MODE        auto (default: split only when the model does not
#                           fit here), split or local.
#   --serve-peer=IP         A worker at a fixed address, for networks that keep
#                           Wi-Fi clients from hearing each other's beacons.
#   --serve-name=NAME       This device's name on the chat page (default rpi5).
#   --wifi-ssid=NAME        Join this Wi-Fi network at boot and stay joined
#   --wifi-pass=PASSPHRASE  (wifictl auto, /wifi.cnf). Leave the pass out for an
#                           open network. Written into the image only.
#   --wifi-firmware-dir=DIR Use cyfmac43455-sdio-standard.bin,
#                           cyfmac43455-sdio.clm_blob and brcmfmac43455-sdio.txt
#                           from DIR instead of fetching them (also
#                           $RPI_WIFI_FIRMWARE_DIR). Packed as /cyw43455.bin,
#                           /cyw43455.clm and /cyw43455.txt.
#   --wifi-firmware-ref=REF RPi-Distro/firmware-nonfree commit to fetch them
#                           from (also $RPI_WIFI_FIRMWARE_REF).
#   --weight-cache-mb=N     Kernel profile (same as the QEMU and Pi 3 scripts):
#                           0 is the general purpose kernel, N > 0 the LLM
#                           kernel with an N MiB weight cache.
#   --model=FILE.gguf       LLM kernel: convert FILE with Tools/wstore/mkwstore
#                           and write it to a second, raw partition of the SD
#                           image (type 0xda); the kernel opens it as
#                           /dev/wstore0 and llmchat.exe is packed, built for
#                           the Cortex-A76 (SDOT int8 kernels). Without
#                           --weight-cache-mb the cache maps the whole model.
#                           E.g. --model=Build/models/Qwen_Qwen3-1.7B-Q4_0.gguf
#   --head-q4               With --model: requantize the output projection to
#                           Q4_0 (Tools/wstore/ggufq).
#   --weight-store=IMG      Same, with a ready mkwstore image.
#   --fake-model-mb=N       Same, with a generated N MiB test model the
#                           kernel verifies end to end at boot.
#   --quiet-firmware        Don't print the firmware's own boot log on the
#                           debug UART (uart_2ndstage=1 is set by default).
#   --term                  Console only: no compositor or desktop, init
#                           starts the xesh shell on the HDMI console.
#   --term=CMD              Console only, init runs CMD instead of xesh
#                           (written to /shell.cnf).
#   -h, --help              Show this help and exit.
#
# Outputs (in Build/rpi5 by default):
#   kernel8.img         LittleBoot flat binary (BOARD=rpi5)
#   xnkrnl.exe          KernelAA64 built with BOARD=rpi5
#   xeneva.img          FAT32 initramfs: EFI/XENEVA/xnkrnl.exe + system files
#   boot/               Contents of the SD card boot partition (copy these
#                       onto a FAT32-formatted card if you prefer)
#   xeneva-rpi5.img     Whole SD card image (MBR + FAT32 boot partition,
#                       plus the raw weight store partition with --model)
#
# Write the SD image with, e.g.:
#   udisksctl unmount -b /dev/sdX1     (a mounted partition is written back on eject)
#   sudo dd if=Build/rpi5/xeneva-rpi5.img of=/dev/sdX bs=4M conv=fsync oflag=direct status=progress
#
# Serial console: the 3-pin debug UART connector between the two micro-HDMI
# ports (Raspberry Pi Debug Probe or any 3.3 V USB-UART), 115200 8N1.
#
# Without a probe, boot progress shows on HDMI as a strip of blocks along
# the top edge, one per stage (BaseHdr/bootdiag.h):
#   1-4  LittleBoot: framebuffer, MMU on, kernel loaded, jump (blue, cyan,
#        green, white -- if the colours look different, the three squares
#        at the right end are pure red, green and blue)
#   5-11 kernel, white: entry, physical memory, heap, GIC + timer, board,
#        secondary cores, root file system; then its console clears the
#        screen and prints text
# A red bar across the whole strip means a failure (exception, or no
# EFI/XENEVA/xnkrnl.exe). Count the blocks to see where boot stopped.

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SCRIPT_DIR="$REPO_ROOT/Scripts/Linux"
ORIG_PWD="$PWD"

source "$SCRIPT_DIR/lib/enviorment_variables.sh"
source "$SCRIPT_DIR/lib/functions.sh"

TOOLCHAIN=llvm
SKIP_BUILD=0
BUILD_USER_APPS=0
USER_APPS=""
BLEED=0
SOAK=0
DEBUG_ALLOC=0
NO_NETWORK=0
NO_AUDIO=0
NO_DOOM=0
NO_NETSURF=0
INITRD_SIZE_MB=""
SD_SIZE_MB=""
INITRD_ADDR="${RPI_INITRD_ADDR:-0x08000000}"
FW_DIR="${RPI_FIRMWARE_DIR:-}"
FW_REF="${RPI_FIRMWARE_REF:-1.20250430}"
OUT_DIR="$REPO_ROOT/Build/rpi5"
NO_SD_IMAGE=0
QUIET_FIRMWARE=0
NO_USB=0
NO_SD=0
NO_WIFI=0
NO_BT=0
BT_FW_LICENSE=""
BT_FW_FILE="${RPI_BT_FIRMWARE:-}"
# RPi-Distro/bluez-firmware, same ref as build_rpi3.sh: BCM4345C0.hcd
BT_FW_REF="${RPI_BT_FIRMWARE_REF:-cdf61dc691a49ff01a124752bd04194907f0f9cd}"
MAIBRA=0
MAIBRADEMO=0
MAIBRA_NAME="${MAIBRA_NAME:-}"
MAIBRA_PEER="${MAIBRA_PEER:-}"
MAIBRA_PEER_NAME="${MAIBRA_PEER_NAME:-}"
AIPOOL=0
AIPOOL_NAME=""
AIPOOL_PORT=8080
AIPOOL_ROLE=""
AIPOOL_RUN=""
AIPOOL_PEER=""
WIFI_SSID=""
WIFI_PASS=""
WIFI_FW_DIR="${RPI_WIFI_FIRMWARE_DIR:-}"
# RPi-Distro/firmware-nonfree (trixie, 2026-11-09): the files Raspberry Pi OS
# uses on the Pi 5 (brcmfmac43455-sdio.raspberrypi,5-model-b.* link to them)
WIFI_FW_REF="${RPI_WIFI_FIRMWARE_REF:-5d2295b633d94641253e16ba90fc847436fc9d4a}"
HAND=0
ISOLATE_CPUS=""
USB_WRITE=1
WEIGHT_CACHE_MB="${WEIGHT_CACHE_MB:-0}"
WEIGHT_CACHE_FRAME_KB="${WEIGHT_CACHE_FRAME_KB:-256}"
WEIGHT_CACHE_SET=0
MODEL_GGUF=""
HEAD_Q4=0
WEIGHT_STORE=""
FAKE_MODEL_MB=0
HDMI_CVT=""
FB_SIZE=""
TERM_MODE=0
TERM_CMD=""

# Files the Pi 5 boot partition needs from raspberrypi/firmware (boot/).
# The firmware itself lives in the bootloader EEPROM; it picks the DTB that
# matches the SoC stepping (C1: bcm2712, D0: bcm2712d0). D0 boards (2 GB,
# and the later 4/8/16 GB production) also apply overlays/bcm2712d0.dtbo:
# without it the bootloader rejects the partition and cycles through its
# BOOT_ORDER (the diagnostics screen repeating "... order f4...").
FW_FILES=(
    bcm2712-rpi-5-b.dtb
    bcm2712d0-rpi-5-b.dtb
    overlays/bcm2712d0.dtbo
    LICENCE.broadcom
)
# what the SD card must have, checked on the finished image
REQUIRED_FW_FILES=(
    bcm2712-rpi-5-b.dtb
    bcm2712d0-rpi-5-b.dtb
    overlays/bcm2712d0.dtbo
)

abs_path() {
    case "$1" in
        /*) printf '%s\n' "$1" ;;
        *) printf '%s\n' "$ORIG_PWD/$1" ;;
    esac
}

die() {
    printf "${STY_RED}[%s]: %s${STY_RST}\n" "$(basename "$0")" "$*" >&2
    exit 1
}

info() {
    printf "${STY_CYAN}[rpi5]${STY_RST} %s\n" "$*"
}

print_help() {
    sed -n '4,/^REPO_ROOT=/p' "$0" | sed '$d' | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
    case "$1" in
        --llvm) TOOLCHAIN=llvm ;;
        --gcc) TOOLCHAIN=gcc ;;
        --skip-build) SKIP_BUILD=1 ;;
        --force-user-apps) BUILD_USER_APPS=1 ;;
        --apps=*|--user-apps=*) BUILD_USER_APPS=1; USER_APPS="${1#*=}" ;;
        --apps|--user-apps) BUILD_USER_APPS=1; shift; USER_APPS="$1" ;;
        --bleed) BLEED=1 ;;
        --soak) SOAK=1 ;;
        --debug-alloc) DEBUG_ALLOC=1 ;;
        --no-network) NO_NETWORK=1 ;;
        --no-audio) NO_AUDIO=1 ;;
        --no-doom) NO_DOOM=1 ;;
        --no-netsurf) NO_NETSURF=1 ;;
        --initrd-size-mb=*) INITRD_SIZE_MB="${1#*=}" ;;
        --sd-size-mb=*) SD_SIZE_MB="${1#*=}" ;;
        --initrd-addr=*) INITRD_ADDR="${1#*=}" ;;
        --firmware-dir=*) FW_DIR="$(abs_path "${1#*=}")" ;;
        --firmware-ref=*) FW_REF="${1#*=}" ;;
        --out=*) OUT_DIR="$(abs_path "${1#*=}")" ;;
        --no-sd-image) NO_SD_IMAGE=1 ;;
        --quiet-firmware) QUIET_FIRMWARE=1 ;;
        --no-usb) NO_USB=1 ;;
        --no-sd) NO_SD=1 ;;
        --no-wifi) NO_WIFI=1 ;;
        --no-bt) NO_BT=1 ;;
        --bt-firmware=*) BT_FW_FILE="$(abs_path "${1#*=}")" ;;
        --bt-firmware-ref=*) BT_FW_REF="${1#*=}" ;;
        --maibra) MAIBRA=1; MAIBRADEMO="phulbari,calc,xenotes" ;;
        --maibra=*) MAIBRA=1; MAIBRADEMO="${1#*=}" ;;
        --maibra-peer=*)
            MAIBRA_PEER="${1#*=}"
            if [[ "$MAIBRA_PEER" == *,* ]]; then
                MAIBRA_PEER_NAME="${MAIBRA_PEER#*,}"
                MAIBRA_PEER="${MAIBRA_PEER%%,*}"
            fi ;;
        --maibra-name=*) MAIBRA_NAME="${1#*=}" ;;
        --serve) AIPOOL=1 ;;
        --serve=*) AIPOOL=1; AIPOOL_PORT="${1#*=}" ;;
        --serve-name=*) AIPOOL_NAME="${1#*=}" ;;
        --worker) AIPOOL=1; AIPOOL_ROLE=worker ;;
        --serve-run=*) AIPOOL_RUN="${1#*=}" ;;
        --serve-peer=*) AIPOOL_PEER="${1#*=}" ;;
        --wifi-ssid=*) WIFI_SSID="${1#*=}" ;;
        --wifi-pass=*) WIFI_PASS="${1#*=}" ;;
        --wifi-firmware-dir=*) WIFI_FW_DIR="$(abs_path "${1#*=}")" ;;
        --wifi-firmware-ref=*) WIFI_FW_REF="${1#*=}" ;;
        --hand) HAND=1 ;;
        --isolate-cpus=*) ISOLATE_CPUS="${1#*=}" ;;
        --usb-write) USB_WRITE=1 ;;
        --no-usb-write) USB_WRITE=0 ;;
        --weight-cache-mb=*) WEIGHT_CACHE_MB="${1#*=}"; WEIGHT_CACHE_SET=1 ;;
        --model=*) MODEL_GGUF="$(abs_path "${1#*=}")" ;;
        --head-q4) HEAD_Q4=1 ;;
        --weight-store=*) WEIGHT_STORE="$(abs_path "${1#*=}")" ;;
        --fake-model-mb=*) FAKE_MODEL_MB="${1#*=}" ;;
        --hdmi-cvt=*) HDMI_CVT="${1#*=}" ;;
        --fb-size=*|--desktop-size=*) FB_SIZE="${1#*=}" ;;
        --term) TERM_MODE=1 ;;
        --term=*) TERM_MODE=1; TERM_CMD="${1#*=}" ;;
        -h|--help) print_help; exit 0 ;;
        *) die "Unknown option: $1 (see --help)" ;;
    esac
    shift
done

# Maibra: the apps that carry widgets between devices must be the current
# build (the capsule is in the static Chitralekha library)
if [ "$MAIBRA" -eq 1 ]; then
    [ "$NO_NETWORK" -eq 0 ] || die "--maibra needs the network (drop --no-network)."
    [ "$NO_WIFI" -eq 0 ] || info "--maibra with --no-wifi: only a wired network can reach the other device."
    MAIBRA_APPS="Init,DeodhaiXR,Calculator,XENotes,Phulbari,Pathik,maibrad"
    if [ "$BUILD_USER_APPS" -eq 0 ]; then
        BUILD_USER_APPS=1
        USER_APPS="$MAIBRA_APPS"
    elif [ -n "$USER_APPS" ]; then
        USER_APPS="$USER_APPS,$MAIBRA_APPS"
    fi
    [ -n "$MAIBRA_NAME" ] || MAIBRA_NAME="rpi5"
    [ "$SKIP_BUILD" -eq 0 ] || info "--maibra with --skip-build: packing whatever Maibra files the last build left in Resources/resources."
fi

# --serve: llmchat's chat page + the QR window; --wifi-ssid: join at boot.
# Init, wifictl and AIPool carry them: a partial build (--apps) gets them too
if [ "$AIPOOL" -eq 1 ]; then
    [ "$NO_NETWORK" -eq 0 ] || die "--serve needs the network (drop --no-network)."
    [ -n "$MODEL_GGUF" ] || [ -n "$WEIGHT_STORE" ] || die "--serve needs a model: add --model=FILE.gguf."
    [[ "$AIPOOL_PORT" =~ ^[0-9]+$ ]] && [ "$AIPOOL_PORT" -gt 0 ] && [ "$AIPOOL_PORT" -lt 65536 ] \
        || die "--serve=PORT: '$AIPOOL_PORT' is not a port number."
    [ -n "$AIPOOL_NAME" ] || AIPOOL_NAME="rpi5"
    [[ "$AIPOOL_NAME" =~ ^[A-Za-z0-9._-]{1,30}$ ]] || die "--serve-name: letters, digits, . _ - only (30 at most)."
    [ -z "$AIPOOL_RUN" ] || [[ "$AIPOOL_RUN" =~ ^(auto|split|local)$ ]] || die "--serve-run: auto, split or local."
    [ -z "$AIPOOL_PEER" ] || [[ "$AIPOOL_PEER" =~ ^[0-9]{1,3}(\.[0-9]{1,3}){3}(:[0-9]{1,5})?$ ]] \
        || die "--serve-peer: an IPv4 address, optionally :PORT."
fi
if [ -n "$WIFI_SSID" ]; then
    [ "$NO_NETWORK" -eq 0 ] && [ "$NO_WIFI" -eq 0 ] || die "--wifi-ssid needs Wi-Fi (drop --no-network / --no-wifi)."
    [ "${#WIFI_SSID}" -le 32 ] || die "--wifi-ssid: at most 32 characters."
    [ -z "$WIFI_PASS" ] || { [ "${#WIFI_PASS}" -ge 8 ] && [ "${#WIFI_PASS}" -le 63 ]; } \
        || die "--wifi-pass: a WPA2 passphrase has 8 to 63 characters."
fi
if { [ "$AIPOOL" -eq 1 ] || [ -n "$WIFI_SSID" ]; } && [ "$BUILD_USER_APPS" -eq 1 ] && [ -n "$USER_APPS" ]; then
    USER_APPS="$USER_APPS,Init,wifictl"
    [ "$AIPOOL" -eq 0 ] || USER_APPS="$USER_APPS,AIPool"
fi

prevent_privelage_run

for n in "$INITRD_SIZE_MB" "$SD_SIZE_MB"; do
    case "$n" in
        ''|*[!0-9]*) [ -z "$n" ] || die "--initrd-size-mb / --sd-size-mb must be whole numbers." ;;
    esac
done
case "$INITRD_ADDR" in
    0x[0-9a-fA-F]*) ;;
    *) die "--initrd-addr must be a hex address like 0x08000000." ;;
esac
if [ -n "$FB_SIZE" ]; then
    case "$FB_SIZE" in
        [0-9]*x[0-9]*) ;;
        *) die "--fb-size must look like 800x480." ;;
    esac
fi
if [ -n "$HDMI_CVT" ]; then
    case "$HDMI_CVT" in
        [0-9]*x[0-9]*) ;;
        *) die "--hdmi-cvt must look like 800x480." ;;
    esac
fi
[ "${#TERM_CMD}" -le 127 ] || die "--term=CMD is limited to 127 characters (init reads /shell.cnf into 128 bytes)."
case "$WEIGHT_CACHE_MB" in
    ''|*[!0-9]*) die "--weight-cache-mb must be a whole number of MiB (0 = general purpose kernel)." ;;
esac
case "$FAKE_MODEL_MB" in
    ''|*[!0-9]*) die "--fake-model-mb must be a whole number of MiB." ;;
esac
FAKE_MODEL_MB=$((10#$FAKE_MODEL_MB))
case "$WEIGHT_CACHE_FRAME_KB" in
    4|8|16|32|64|128|256|512|1024|2048|4096) ;;
    *) die "WEIGHT_CACHE_FRAME_KB must be a power of two from 4 to 4096." ;;
esac
store_sources=0
[ "$FAKE_MODEL_MB" -gt 0 ] && store_sources=$((store_sources + 1))
[ -n "$WEIGHT_STORE" ] && store_sources=$((store_sources + 1))
[ -n "$MODEL_GGUF" ] && store_sources=$((store_sources + 1))
[ "$store_sources" -le 1 ] || die "--fake-model-mb, --weight-store and --model all fill the weight store partition; pick one."
if [ "$store_sources" -gt 0 ]; then
    [ "$NO_SD_IMAGE" -eq 0 ] || die "the weight store partition is part of the SD image; drop --no-sd-image."
    [ "$NO_SD" -eq 0 ] || die "the weight store is read through rpisd.dll; drop --no-sd."
fi
if [ -n "$MODEL_GGUF" ] && { [ ! -f "$MODEL_GGUF" ] || [ "$(head -c 4 "$MODEL_GGUF")" != "GGUF" ]; }; then
    die "--model: $MODEL_GGUF is not a GGUF file."
fi
[ -z "$WEIGHT_STORE" ] || [ -f "$WEIGHT_STORE" ] || die "--weight-store: $WEIGHT_STORE not found."

# --- Host tools ---

need_tools=(mkfs.vfat mcopy mmd mdel mdir truncate)
[ "$NO_SD_IMAGE" -eq 1 ] || need_tools+=(sfdisk)
[ -n "$FW_DIR" ] || need_tools+=(curl)
for tool in "${need_tools[@]}"; do
    command -v "$tool" >/dev/null 2>&1 || die "Required host tool '$tool' not found."
done

mkdir -p "$OUT_DIR"
cd "$REPO_ROOT"

# the weight store (mkwstore image) goes into a raw partition after the boot
# partition; mkwstore output is cached in Build/wstore, shared with the
# QEMU and Pi 3 scripts
WSTORE_IMG=""
if [ "$store_sources" -gt 0 ]; then
    wstore_dir="$REPO_ROOT/Build/wstore"
    mkdir -p "$wstore_dir"
    # relative OUT: make can't name targets in a path with spaces
    make -s -C "$REPO_ROOT/Tools/wstore" OUT=../../Build/wstore ../../Build/wstore/mkwstore
    if [ "$FAKE_MODEL_MB" -gt 0 ]; then
        WSTORE_IMG="$wstore_dir/fake-${FAKE_MODEL_MB}m-${WEIGHT_CACHE_FRAME_KB}k.img"
        if [ ! -f "$WSTORE_IMG" ] || [ "$wstore_dir/mkwstore" -nt "$WSTORE_IMG" ]; then
            info "Generating a ${FAKE_MODEL_MB} MiB fake model weight store..."
            "$wstore_dir/mkwstore" -o "$WSTORE_IMG" --fake "$FAKE_MODEL_MB" -c "$WEIGHT_CACHE_FRAME_KB" -n "fake-${FAKE_MODEL_MB}m"
        fi
    elif [ -n "$WEIGHT_STORE" ]; then
        WSTORE_IMG="$WEIGHT_STORE"
    else
        model_base="$(basename "$MODEL_GGUF" .gguf)"
        model_in="$MODEL_GGUF"
        img_tag=""
        if [ "$HEAD_Q4" -eq 1 ]; then
            make -s -C "$REPO_ROOT/Tools/wstore" OUT=../../Build/wstore ../../Build/wstore/ggufq
            model_in="$wstore_dir/${model_base}-headq4.gguf"
            img_tag="-headq4"
            if [ ! -f "$model_in" ] || [ "$MODEL_GGUF" -nt "$model_in" ] || [ "$wstore_dir/ggufq" -nt "$model_in" ]; then
                info "Requantizing the output projection of $model_base to Q4_0..."
                "$wstore_dir/ggufq" -i "$MODEL_GGUF" -o "$model_in" || die "ggufq failed on $MODEL_GGUF."
            fi
        fi
        WSTORE_IMG="$wstore_dir/${model_base}${img_tag}-${WEIGHT_CACHE_FRAME_KB}k.img"
        if [ ! -f "$WSTORE_IMG" ] || [ "$model_in" -nt "$WSTORE_IMG" ] || [ "$wstore_dir/mkwstore" -nt "$WSTORE_IMG" ]; then
            info "Converting $model_in into a weight store..."
            "$wstore_dir/mkwstore" -o "$WSTORE_IMG" -i "$model_in" -c "$WEIGHT_CACHE_FRAME_KB" -n "$model_base"
        fi
    fi
    [ "$(head -c 8 "$WSTORE_IMG")" = "XWSTORE1" ] || die "$WSTORE_IMG is not a mkwstore image."

    # a model is mapped whole when the cache's pin limit (90% of the frames,
    # WCACHE_PIN_LIMIT_PERCENT) covers every chunk plus llmchat's 8 spare frames
    store_chunks=$(od -An -tu8 -j32 -N8 "$WSTORE_IMG" | tr -d ' ')
    store_chunk_kb=$(( $(od -An -tu4 -j16 -N4 "$WSTORE_IMG" | tr -d ' ') / 1024 ))
    need_frames=$(( ((store_chunks + 8) * 100 + 89) / 90 + 1 ))
    need_mb=$(( (need_frames * store_chunk_kb + 8191) / 8192 * 8 ))
    if [ "$WEIGHT_CACHE_SET" -eq 0 ]; then
        WEIGHT_CACHE_MB=$need_mb
        info "Weight cache sized to map the whole model: ${WEIGHT_CACHE_MB} MiB ($store_chunks chunks of ${store_chunk_kb} KiB)"
    elif [ "$WEIGHT_CACHE_MB" -eq 0 ]; then
        info "warning: the weight store needs the LLM kernel; drop --weight-cache-mb=0 to size it automatically."
    elif [ "$WEIGHT_CACHE_MB" -lt "$need_mb" ]; then
        info "warning: ${WEIGHT_CACHE_MB} MiB can't map the whole model (needs ${need_mb} MiB); llmchat maps it layer by layer."
    fi
fi
WEIGHT_CACHE_MB=$((10#$WEIGHT_CACHE_MB))

# --- Build ---

if [ "$SKIP_BUILD" -eq 0 ]; then
    if [ "$BUILD_USER_APPS" -eq 0 ] && [ ! -f "$REPO_ROOT/Process/Init/init.exe" ]; then
        info "Process/Init/init.exe not found; building user space too (same as --force-user-apps)."
        BUILD_USER_APPS=1
    fi

    info "Building LittleBoot (kernel8.img, BOARD=rpi5) with $TOOLCHAIN..."
    ( cd "$REPO_ROOT/LittleBoot" && make clean && make BOARD=rpi5 DESKTOP_SIZE="$FB_SIZE" "$TOOLCHAIN" )

    info "Building KernelAA64 (BOARD=rpi5)$([ "$BUILD_USER_APPS" -eq 1 ] && echo ' and user space') with $TOOLCHAIN..."
    # lib/{llvm,gcc}.sh are the same build steps build_and_run_qemu.sh uses.
    # BOARD=rpi5 selects __TARGET_BUILD_RPI5__ in the kernel; the EFI loader
    # is skipped because the Pi boots through LittleBoot. The virtio drivers
    # (and static components) are QEMU-only, so they are not built here.
    if [ "$WEIGHT_CACHE_MB" -gt 0 ]; then
        info "Kernel profile: LLM (weight cache ${WEIGHT_CACHE_MB} MiB)"
        [ "$WEIGHT_CACHE_MB" -le 2560 ] || info "warning: a ${WEIGHT_CACHE_MB} MiB weight cache leaves little of a 4 GiB Pi 5 for the system"
    else
        info "Kernel profile: general purpose (no weight cache)"
    fi
    BOARD=rpi5
    SKIP_BOOTAA64=1
    STATIC_COMPONENTS=0
    export MAIBRA MAIBRADEMO MAIBRA_NAME MAIBRA_PEER MAIBRA_PEER_NAME PATHIK_AWAY
    export AIPOOL AIPOOL_NAME AIPOOL_PORT
    export BOARD SKIP_BOOTAA64 STATIC_COMPONENTS BUILD_USER_APPS USER_APPS BLEED SOAK DEBUG_ALLOC WEIGHT_CACHE_MB \
           WEIGHT_CACHE_FRAME_KB NO_NETWORK NO_AUDIO NO_DOOM NO_NETSURF
    pushd "$SCRIPT_DIR" >/dev/null
    if [ "$TOOLCHAIN" = llvm ]; then
        source ./lib/llvm.sh
    else
        source ./lib/gcc.sh
    fi
    popd >/dev/null

    # Stash the rpi5 build: LittleBoot/kernel8.img and KernelAA64/KernelAA64.exe
    # are shared with the rpi3 and QEMU flows. --skip-build packs these copies.
    cp -f "$REPO_ROOT/LittleBoot/kernel8.img" "$OUT_DIR/kernel8.img"
    cp -f "$REPO_ROOT/KernelAA64/KernelAA64.exe" "$OUT_DIR/xnkrnl.exe"
    # board drivers link against this kernel's import library; keep it with
    # the kernel so --skip-build can rebuild them
    cp -f "$REPO_ROOT/KernelAA64/KernelAA64.lib" "$OUT_DIR/KernelAA64.lib"

    # init decides desktop or console at build time; always rebuild it, as
    # build_and_run_qemu.sh --term leaves a console-only one in the tree
    if [ "$TERM_MODE" -eq 1 ]; then
        info "Building init.exe (console only, --term)..."
        term_flags="-D__XENEVA_TERM__"
        [ "$BLEED" -eq 1 ] && term_flags="-D__XENEVA_BLEED__ -D__XENEVA_TERM__"
        ( cd "$REPO_ROOT/Process/Init" && make clean && make BLEED_FLAGS="$term_flags" llvm )
    else
        info "Building init.exe (desktop)..."
        ( cd "$REPO_ROOT/Process/Init" && make clean && make llvm )
    fi
    if [ "$WEIGHT_CACHE_MB" -gt 0 ]; then
        # SDOT int8 dot products on the Cortex-A76 (quant.c)
        info "Building llmchat.exe for the Cortex-A76..."
        ( cd "$REPO_ROOT/Process/llmchat" && make clean && make CPU=cortex-a76 )
        cp -f "$REPO_ROOT/Process/llmchat/llmchat.exe" "$OUT_DIR/llmchat.exe"
    else
        rm -f "$OUT_DIR/llmchat.exe"
    fi
    printf "${STY_YELLOW}[rpi5] Note: KernelAA64/KernelAA64.exe and LittleBoot/kernel8.img are now the rpi5 build; rebuild before booting QEMU virt or a Pi 3.${STY_RST}\n"
else
    info "--skip-build: reusing the last rpi5 build in $OUT_DIR."
    if [ -n "$FB_SIZE" ]; then
        # the desktop size is compiled into LittleBoot: rebuild just it
        info "Rebuilding LittleBoot for --fb-size=$FB_SIZE..."
        ( cd "$REPO_ROOT/LittleBoot" && make clean >/dev/null && make BOARD=rpi5 DESKTOP_SIZE="$FB_SIZE" "$TOOLCHAIN" )
        cp -f "$REPO_ROOT/LittleBoot/kernel8.img" "$OUT_DIR/kernel8.img"
    fi
    [ -f "$OUT_DIR/xnkrnl.exe" ] || die "$OUT_DIR/xnkrnl.exe missing; run once without --skip-build."
    [ -f "$OUT_DIR/kernel8.img" ] || die "$OUT_DIR/kernel8.img missing; run once without --skip-build."
    [ -f "$REPO_ROOT/Process/Init/init.exe" ] || die "Process/Init/init.exe missing; run without --skip-build."
    if grep -q "tty, skipping compositor" "$REPO_ROOT/Process/Init/init.exe"; then
        [ "$TERM_MODE" -eq 1 ] || die "Process/Init/init.exe is a console-only build; run without --skip-build (or pass --term)."
    else
        [ "$TERM_MODE" -eq 0 ] || die "Process/Init/init.exe is a desktop build; run without --skip-build to use --term."
    fi
fi

KERNEL8="$OUT_DIR/kernel8.img"
XNKRNL="$OUT_DIR/xnkrnl.exe"
INITRD="$OUT_DIR/xeneva.img"

# --- Assemble xeneva.img (initramfs: kernel + system files) ---

if [ -n "$INITRD_SIZE_MB" ]; then
    initrd_size_mb="$INITRD_SIZE_MB"
elif [ "$BLEED" -eq 1 ]; then
    initrd_size_mb=48
else
    resources_mb=$(du -sm Resources/resources | cut -f1)
    computed_mb=$(( (resources_mb * 3 + 1) / 2 ))   # ceil(resources * 1.5)
    initrd_size_mb=$(( computed_mb > 96 ? computed_mb : 96 ))
fi
kernel_mb=$(( ($(stat -c %s "$XNKRNL") + 1048575) / 1048576 ))
initrd_size_mb=$(( initrd_size_mb + kernel_mb ))
# --hand: the two fp32 hand models (~15 MiB) are packed from Build/hand
if [ "$HAND" -eq 1 ] && [ -z "$INITRD_SIZE_MB" ]; then
    initrd_size_mb=$(( initrd_size_mb + 20 ))
fi

info "Creating ${initrd_size_mb}MB FAT32 xeneva.img..."
rm -f "$INITRD"
truncate -s "${initrd_size_mb}M" "$INITRD"
# 4 KiB clusters (-s 8 x 512 B) are required: LittleBoot (ramdisk.c) loads
# xnkrnl.exe one cluster per 4 KiB page and parses directories assuming that
# geometry (same as build_rpi3.sh).
mkfs_out="$(mkfs.vfat -F 32 -S 512 -s 8 -n XENEVA "$INITRD" 2>&1)" \
    || die "mkfs.vfat failed on xeneva.img: $mkfs_out"

# EFI/XENEVA first, so its directory entry sits in the first root cluster
# (LittleBoot only scans the first cluster of each directory).
mmd -i "$INITRD" ::/EFI ::/EFI/XENEVA
mcopy -o -i "$INITRD" "$XNKRNL" ::/EFI/XENEVA/xnkrnl.exe

pack_excluded() {
    case "$1" in
        # QEMU virtio drivers: no virtio/PCI on the Pi
        virtnet.dll|virtgpu.dll|virtsnd.dll|virtblk.dll|nvme.dll)
            return 0 ;;
        # the LLM kernel profile is not wired up for the Pi 5 yet
        llmchat.exe)
            return 0 ;;
        MUSIC|ARCH_X64|snd.wav|RoLight.ttf|RoLiIta.ttf|RoThin.ttf|corbel.ttf)
            [ "$BLEED" -eq 1 ] && return 0 || return 1 ;;
        netmngr.exe|route.exe|iptable.exe|ping.exe|udpecho.exe|dig.exe|nslook.exe|telnet.exe|finger.exe|gopher.exe|ntpd.exe|curl.exe|wifictl.exe)
            [ "$NO_NETWORK" -eq 1 ] && return 0 || return 1 ;;
        doom.exe|doom2.wad)
            [ "$NO_DOOM" -eq 1 ] && return 0 || return 1 ;;
        netsurf.exe)
            [ "$NO_NETSURF" -eq 1 ] && return 0 || return 1 ;;
        hello.elf|musl.elf)
            return 0 ;;
        # init runs the DCL self-test on every boot while it is present
        dcltest.exe)
            return 0 ;;
        # QEMU's simulated station (802.11 framed over virtio-net): the
        # kernel loads /wifi.dll whenever it exists, and on the Pi 5 it
        # would fake a wlan0 next to the real CYW43455 (cyw43455.dll)
        wifi.dll)
            return 0 ;;
        # board specific configuration is written below, never a stale copy
        cores.cnf|board.cnf|wdog.cnf)
            return 0 ;;
        deoaud.exe|audplr.exe|piano.exe)
            [ "$NO_AUDIO" -eq 1 ] && return 0 || return 1 ;;
    esac
    return 1
}

info "Packing Resources/resources into xeneva.img..."
for resource in Resources/resources/*; do
    pack_excluded "$(basename "$resource")" && continue
    mcopy -o -s -i "$INITRD" "$resource" ::/
done

# Launcher menu: only list apps whose binaries made it into the image
# (same filter as build_rpi3.sh).
if [ -f Resources/resources/lncher.cnf ]; then
    tmp_cnf="$(mktemp)"
    entry=""
    while IFS= read -r line || [ -n "$line" ]; do
        entry="${entry}${line}"$'\n'
        if [[ "$line" =~ (\}|>)[[:space:]]*$ ]]; then
            app="$(printf '%s' "$entry" | sed -n 's/.*\[App\]\/\([^|>\r\n}]*\).*/\1/p')"
            if [ -z "$app" ] || { [ -f "Resources/resources/$app" ] && ! pack_excluded "$app"; }; then
                printf '%s\n' "$entry" >> "$tmp_cnf"
            fi
            entry=""
        fi
    done < Resources/resources/lncher.cnf
    if [ -s "$tmp_cnf" ]; then
        sed -i -e '/^[[:space:]]*$/d' "$tmp_cnf"
        sed -i -e '$ { s/}[[:space:]]*$/>/ }' "$tmp_cnf"
        mcopy -o -i "$INITRD" "$tmp_cnf" ::/lncher.cnf
    fi
    rm -f "$tmp_cnf"
fi

mcopy -o -i "$INITRD" Process/Init/init.exe ::/init.exe

if [ -n "$ISOLATE_CPUS" ]; then
    info "Reserving cores $ISOLATE_CPUS for bound threads (/cores.cnf)"
    cores_tmp="$(mktemp)"
    printf 'isolate=%s\n' "$ISOLATE_CPUS" > "$cores_tmp"
    mcopy -o -i "$INITRD" "$cores_tmp" ::/cores.cnf
    rm -f "$cores_tmp"
fi
# the tree's shell.cnf belongs to build_and_run_qemu.sh: only --term=CMD sets one
mdel -i "$INITRD" ::/shell.cnf >/dev/null 2>&1 || true
if [ "$TERM_MODE" -eq 1 ]; then
    if [ -n "$TERM_CMD" ]; then
        shell_tmp="$(mktemp)"
        printf '%s\n' "$TERM_CMD" > "$shell_tmp"
        mcopy -o -i "$INITRD" "$shell_tmp" ::/shell.cnf
        rm -f "$shell_tmp"
        info "Console only (--term): init runs \"$TERM_CMD\""
    else
        mdir -i "$INITRD" ::/xesh.exe >/dev/null 2>&1 || die "--term needs xesh.exe in Resources/resources (build Process/XEShell)."
        info "Console only (--term): init starts xesh"
    fi
fi

# --- Board drivers ---
# PCI class drivers in the tree's audrv.cnf are QEMU's (virtio, NVMe): RP1
# reports class 02/00 and would be handed to virtnet.dll. On the Pi 5 the
# driver manager gets an empty table and loads RP1's drivers from /board.cnf
# ("(count)" then one "[name]/file|" line per driver, as on the Pi 3).
audrv_tmp="$(mktemp)"
printf '(0)\r\n' > "$audrv_tmp"
mcopy -o -i "$INITRD" "$audrv_tmp" ::/audrv.cnf
rm -f "$audrv_tmp"

board_entries=()
kernel_lib="$OUT_DIR/KernelAA64.lib"
if [ "$NO_USB" -eq 0 ] || [ "$NO_SD" -eq 0 ] || [ "$NO_WIFI" -eq 0 ] || [ "$NO_BT" -eq 0 ]; then
    [ -f "$kernel_lib" ] || die "$kernel_lib missing; run once without --skip-build."
fi
if [ "$NO_USB" -eq 0 ]; then
    info "Building the DWC3 USB host driver (dwc3.dll)..."
    ( cd "$REPO_ROOT/Drivers/USB/dwc3" && make clean >/dev/null && make KERNEL_LIB="$kernel_lib" USB_MSC_WRITE="$USB_WRITE" ) \
        || die "dwc3.dll failed to build."
    cp -f "$REPO_ROOT/Drivers/USB/dwc3/dwc3.dll" "$OUT_DIR/dwc3.dll"
    mcopy -o -i "$INITRD" "$OUT_DIR/dwc3.dll" ::/dwc3.dll
    board_entries+=("[RP1-DWC3]/dwc3.dll|")
fi
if [ "$NO_SD" -eq 0 ]; then
    info "Building the SD card driver (rpisd.dll, BOARD=rpi5)..."
    ( cd "$REPO_ROOT/Drivers/SD/RPI" && make clean >/dev/null && make BOARD=rpi5 KERNEL_LIB="$kernel_lib" ) \
        || die "rpisd.dll failed to build."
    cp -f "$REPO_ROOT/Drivers/SD/RPI/rpisd.dll" "$OUT_DIR/rpisd.dll"
    mcopy -o -i "$INITRD" "$OUT_DIR/rpisd.dll" ::/rpisd.dll
    board_entries+=("[RPI-SD]/rpisd.dll|")
fi
if [ "$NO_WIFI" -eq 0 ]; then
    info "Building the CYW43455 WLAN driver (cyw43455.dll)..."
    ( cd "$REPO_ROOT/Drivers/Net/wifi/cyw43455" && make clean >/dev/null && make BOARD=rpi5 KERNEL_LIB="$kernel_lib" ) \
        || die "cyw43455.dll failed to build."
    cp -f "$REPO_ROOT/Drivers/Net/wifi/cyw43455/cyw43455.dll" "$OUT_DIR/cyw43455.dll"
    mcopy -o -i "$INITRD" "$OUT_DIR/cyw43455.dll" ::/cyw43455.dll
    board_entries+=("[RPI-WIFI]/cyw43455.dll|")
    # the chip's firmware, regulatory (CLM) blob and board NVRAM. The FAT
    # root has no long names: 8.3 copies
    if [ -z "$WIFI_FW_DIR" ]; then
        WIFI_FW_DIR="$REPO_ROOT/Build/wifi-firmware/$WIFI_FW_REF"
        mkdir -p "$WIFI_FW_DIR"
        for f in cypress/cyfmac43455-sdio-standard.bin cypress/cyfmac43455-sdio.clm_blob \
                 brcm/brcmfmac43455-sdio.txt; do
            name="$(basename "$f")"
            [ -f "$WIFI_FW_DIR/$name" ] && continue
            info "Fetching WLAN firmware $name ($WIFI_FW_REF)..."
            curl -fsSL --retry 3 -o "$WIFI_FW_DIR/$name.part" \
                "https://raw.githubusercontent.com/RPi-Distro/firmware-nonfree/$WIFI_FW_REF/debian/added-firmware/$f" \
                || die "Download of $name failed. Pass --wifi-firmware-dir=DIR (or --no-wifi) instead."
            mv -f "$WIFI_FW_DIR/$name.part" "$WIFI_FW_DIR/$name"
        done
        if [ ! -f "$WIFI_FW_DIR/copyright" ]; then
            curl -fsSL --retry 3 -o "$WIFI_FW_DIR/copyright" \
                "https://raw.githubusercontent.com/RPi-Distro/firmware-nonfree/$WIFI_FW_REF/debian/copyright" || true
        fi
    fi
    for name in cyfmac43455-sdio-standard.bin cyfmac43455-sdio.clm_blob brcmfmac43455-sdio.txt; do
        [ -f "$WIFI_FW_DIR/$name" ] || die "$WIFI_FW_DIR/$name missing (or pass --no-wifi)."
    done
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/cyfmac43455-sdio-standard.bin" ::/cyw43455.bin
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/cyfmac43455-sdio.clm_blob" ::/cyw43455.clm
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/brcmfmac43455-sdio.txt" ::/cyw43455.txt
    info "WLAN firmware packed from $WIFI_FW_DIR"
fi
if [ "$NO_BT" -eq 0 ]; then
    info "Building the on-board Bluetooth driver (rpibt.dll, BOARD=rpi5)..."
    ( cd "$REPO_ROOT/Drivers/Bt/RPI" && make clean >/dev/null && make BOARD=rpi5 KERNEL_LIB="$kernel_lib" ) \
        || die "rpibt.dll failed to build."
    cp -f "$REPO_ROOT/Drivers/Bt/RPI/rpibt.dll" "$OUT_DIR/rpibt.dll"
    # the Pi 5 has the same CYW43455 (BCM4345C0) as the Pi 3B+: same patch
    if [ -n "$BT_FW_FILE" ]; then
        [ -f "$BT_FW_FILE" ] || die "Bluetooth patch $BT_FW_FILE does not exist."
        BT_FW_HCD="$BT_FW_FILE"
    else
        bt_fw_dir="$REPO_ROOT/Build/bt-firmware/$BT_FW_REF"
        mkdir -p "$bt_fw_dir"
        for f in BCM4345C0.hcd LICENSE.cypress; do
            [ -f "$bt_fw_dir/$f" ] && continue
            info "Fetching Bluetooth firmware $f ($BT_FW_REF)..."
            curl -fsSL --retry 3 -o "$bt_fw_dir/$f.part" \
                "https://github.com/RPi-Distro/bluez-firmware/raw/$BT_FW_REF/debian/firmware/broadcom/$f" \
                || die "Download of $f failed. Pass --bt-firmware=FILE (or --no-bt) instead."
            mv -f "$bt_fw_dir/$f.part" "$bt_fw_dir/$f"
        done
        BT_FW_HCD="$bt_fw_dir/BCM4345C0.hcd"
        BT_FW_LICENSE="$bt_fw_dir/LICENSE.cypress"
    fi
    # an .hcd is a list of HCI commands: the first one is a write RAM (4C FC)
    if [ "$(head -c 2 "$BT_FW_HCD" | od -An -tx1 | tr -d ' \n')" != "4cfc" ]; then
        die "$BT_FW_HCD does not look like a Broadcom .hcd patch."
    fi
    mcopy -o -i "$INITRD" "$OUT_DIR/rpibt.dll" ::/rpibt.dll
    mcopy -o -i "$INITRD" "$BT_FW_HCD" ::/bt43455.hcd
    board_entries+=("[RPI-BT]/rpibt.dll|")
fi
if [ "$HAND" -eq 1 ]; then
    hand_dir="$REPO_ROOT/Build/hand"
    hand_task="$REPO_ROOT/Build/models/hand_landmarker.task"
    mkdir -p "$hand_dir" "$REPO_ROOT/Build/models"
    if [ ! -f "$hand_task" ]; then
        info "Fetching MediaPipe's hand landmarker models (Apache-2.0)..."
        curl -sfL -o "$hand_task" \
            https://storage.googleapis.com/mediapipe-models/hand_landmarker/hand_landmarker/float16/1/hand_landmarker.task \
            || die "could not download hand_landmarker.task; put it in Build/models by hand."
    fi
    if [ ! -f "$hand_dir/handlm.nnb" ] || [ "$hand_task" -nt "$hand_dir/handlm.nnb" ] || \
       [ "$REPO_ROOT/Tools/netra/tflite2nnb.py" -nt "$hand_dir/handlm.nnb" ]; then
        info "Converting the hand models for Netra..."
        python3 -m zipfile -e "$hand_task" "$hand_dir/task" || die "hand_landmarker.task is not a model bundle."
        python3 "$REPO_ROOT/Tools/netra/tflite2nnb.py" "$hand_dir/task/hand_detector.tflite" "$hand_dir/handdet.nnb" \
            || die "palm detector conversion failed."
        python3 "$REPO_ROOT/Tools/netra/tflite2nnb.py" "$hand_dir/task/hand_landmarks_detector.tflite" "$hand_dir/handlm.nnb" \
            || die "hand landmark model conversion failed."
    fi
    info "Building handctl.exe for the Cortex-A76..."
    ( cd "$REPO_ROOT/Process/handctl" && make clean >/dev/null && make CPU=cortex-a76 llvm ) \
        || die "handctl.exe failed to build."
    mcopy -o -i "$INITRD" "$REPO_ROOT/Process/handctl/handctl.exe" ::/handctl.exe
    mcopy -o -i "$INITRD" "$hand_dir/handdet.nnb" ::/handdet.nnb
    mcopy -o -i "$INITRD" "$hand_dir/handlm.nnb" ::/handlm.nnb
    info "Hand gesture pointer packed: handctl.exe, handdet.nnb, handlm.nnb"
fi
if [ -f "$OUT_DIR/llmchat.exe" ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/llmchat.exe" ::/llmchat.exe
    info "llmchat.exe packed (Cortex-A76 build)"
fi
# --wifi-ssid: straight into the image, never into the source tree
mdel -i "$INITRD" ::/wifi.cnf >/dev/null 2>&1 || true
if [ -n "$WIFI_SSID" ]; then
    wifi_tmp="$(mktemp)"
    chmod 600 "$wifi_tmp"
    { printf 'ssid %s\n' "$WIFI_SSID"; [ -z "$WIFI_PASS" ] || printf 'pass %s\n' "$WIFI_PASS"; } > "$wifi_tmp"
    mcopy -o -i "$INITRD" "$wifi_tmp" ::/wifi.cnf
    rm -f "$wifi_tmp"
    info "Wi-Fi: joins '$WIFI_SSID' at boot (/wifi.cnf)"
fi
# --serve: written here, not taken from Resources/resources (--skip-build
# would pack whatever the last build left there)
mdel -i "$INITRD" ::/aipool.cnf >/dev/null 2>&1 || true
if [ "$AIPOOL" -eq 1 ]; then
    [ -f "$OUT_DIR/llmchat.exe" ] || die "--serve: llmchat.exe was not built (no weight cache?)."
    # the window: the page's QR code, or a worker's address to add on the page
    [ -f "$REPO_ROOT/Process/AIPool/aipool.exe" ] || die "--serve: Process/AIPool/aipool.exe is missing (build without --skip-build)."
    mcopy -o -i "$INITRD" "$REPO_ROOT/Process/AIPool/aipool.exe" ::/aipool.exe
    ai_tmp="$(mktemp)"
    printf 'name %s\nport %s\n' "$AIPOOL_NAME" "$AIPOOL_PORT" > "$ai_tmp"
    [ "$AIPOOL_ROLE" != worker ] || printf 'role worker\n' >> "$ai_tmp"
    [ -z "$AIPOOL_RUN" ] || printf 'run %s\n' "$AIPOOL_RUN" >> "$ai_tmp"
    [ -z "$AIPOOL_PEER" ] || printf 'peer %s\n' "$AIPOOL_PEER" >> "$ai_tmp"
    mcopy -o -i "$INITRD" "$ai_tmp" ::/aipool.cnf
    rm -f "$ai_tmp"
    if [ "$AIPOOL_ROLE" = worker ]; then
        info "Worker: llmchat --worker 47900 as '$AIPOOL_NAME' (layers for the --serve device)"
    else
        info "Chat page: llmchat --serve $AIPOOL_PORT as '$AIPOOL_NAME'${AIPOOL_RUN:+, run $AIPOOL_RUN}${AIPOOL_PEER:+, worker $AIPOOL_PEER}, QR code on screen (aipool.exe)"
    fi
else
    mdel -i "$INITRD" ::/aipool.exe >/dev/null 2>&1 || true
fi
if [ "${#board_entries[@]}" -gt 0 ]; then
    board_tmp="$(mktemp)"
    printf '(%d)\r\n' "${#board_entries[@]}" > "$board_tmp"
    printf '%s\r\n' "${board_entries[@]}" >> "$board_tmp"
    mcopy -o -i "$INITRD" "$board_tmp" ::/board.cnf
    rm -f "$board_tmp"
    info "Board drivers packed via /board.cnf: ${board_entries[*]}"
fi

# --- Pi 5 device trees ---

if [ -n "$FW_DIR" ]; then
    [ -d "$FW_DIR" ] || die "Firmware directory $FW_DIR does not exist."
else
    FW_DIR="$REPO_ROOT/Build/rpi-firmware/$FW_REF"
    for f in "${FW_FILES[@]}"; do
        [ -f "$FW_DIR/$f" ] && continue
        info "Fetching firmware $f ($FW_REF)..."
        mkdir -p "$(dirname "$FW_DIR/$f")"
        curl -fsSL --retry 3 -o "$FW_DIR/$f.part" \
            "https://github.com/raspberrypi/firmware/raw/$FW_REF/boot/$f" \
            || die "Download of $f failed. Pass --firmware-dir=DIR with the Pi 5 device trees instead."
        mv -f "$FW_DIR/$f.part" "$FW_DIR/$f"
    done
fi
for f in "${REQUIRED_FW_FILES[@]}"; do
    [ -f "$FW_DIR/$f" ] || die "Firmware file $f missing in $FW_DIR."
done

# --- Boot partition tree ---

BOOT_DIR="$OUT_DIR/boot"
info "Assembling boot partition contents in $BOOT_DIR..."
rm -rf "$BOOT_DIR"
mkdir -p "$BOOT_DIR"
for f in "${FW_FILES[@]}"; do
    [ -f "$FW_DIR/$f" ] || continue
    mkdir -p "$(dirname "$BOOT_DIR/$f")"
    cp -f "$FW_DIR/$f" "$BOOT_DIR/$f"
done
cp -f "$KERNEL8" "$BOOT_DIR/kernel8.img"
cp -f "$INITRD" "$BOOT_DIR/xeneva.img"
[ -z "$BT_FW_LICENSE" ] || [ ! -f "$BT_FW_LICENSE" ] || cp -f "$BT_FW_LICENSE" "$BOOT_DIR/LICENCE.cypress"

UART_STAGE_LINE="uart_2ndstage=1"
[ "$QUIET_FIRMWARE" -eq 0 ] || UART_STAGE_LINE="# uart_2ndstage=1 left out (--quiet-firmware)"

cat > "$BOOT_DIR/config.txt" <<EOF
# XenevaOS -- Raspberry Pi 5 boot configuration
# Generated by Scripts/Linux/build_rpi5.sh; edits are lost on rebuild.

[all]
# 64-bit boot: the firmware loads kernel8.img (LittleBoot) at 0x80000,
# where LittleBoot is linked, right above TF-A's 512 KiB, and enters it
# at EL2 with x0 = device tree.
arm_64bit=1
kernel=kernel8.img
kernel_address=0x80000

# The firmware checks that the OS on the card looks like one it knows how
# to boot on a Pi 5; LittleBoot is not a Linux kernel.
os_check=0

# Full USB current even on a supply that does not negotiate 5 V / 5 A
# (otherwise the firmware stops with "USB boot requires 5 volt 5 amp").
# A USB stick or the USB ports can draw more than a small supply allows:
# use the official 27 W supply if the board resets under load.
usb_max_current_enable=1

# FAT32 initramfs holding EFI/XENEVA/xnkrnl.exe and the system files, at
# a fixed address well clear of LittleBoot's ~8 MiB .bss.
initramfs xeneva.img ${INITRD_ADDR}

# Serial console: the 3-pin debug UART between the micro-HDMI ports
# (PL011, 115200 8N1). LittleBoot and the kernel print there;
# uart_2ndstage also routes the firmware's own boot log to it.
enable_uart=1
${UART_STAGE_LINE}

# HDMI console on HDMI0, the micro-HDMI port next to USB-C: LittleBoot
# selects display 0 and asks the firmware for a 32bpp framebuffer the
# size of its mode through the mailbox. Drive it even if hotplug is missed.
hdmi_force_hotplug:0=1
disable_overscan=1
# The Pi 5 display plane honours the alpha byte; Xeneva does not keep it
# meaningful (the kernel console clears to 0x00000000), so scan the
# framebuffer out opaque.
framebuffer_depth=32
framebuffer_ignore_alpha=1
EOF

if [ -n "$HDMI_CVT" ]; then
    cat >> "$BOOT_DIR/config.txt" <<EOF

# custom HDMI mode for the panel on HDMI0 (--hdmi-cvt=$HDMI_CVT)
hdmi_group:0=2
hdmi_mode:0=87
hdmi_cvt:0=${HDMI_CVT%x*} ${HDMI_CVT#*x} 60 6 0 0 0
hdmi_drive:0=1
EOF
fi

# --- SD card image ---

SD_IMG="$OUT_DIR/xeneva-rpi5.img"
if [ "$NO_SD_IMAGE" -eq 0 ]; then
    boot_used_mb=$(( $(du -sm "$BOOT_DIR" | cut -f1) ))
    if [ -n "$SD_SIZE_MB" ]; then
        sd_mb="$SD_SIZE_MB"
    else
        sd_mb=$(( boot_used_mb + 32 ))
        sd_mb=$(( sd_mb > 64 ? sd_mb : 64 ))
    fi
    store_mb=0
    if [ -n "$WSTORE_IMG" ]; then
        store_mb=$(( ($(stat -c %s "$WSTORE_IMG") + 1048575) / 1048576 ))
        # 4 MiB aligned, right after the boot partition
        store_mb=$(( (store_mb + 3) / 4 * 4 ))
        sd_mb=$(( (sd_mb + 3) / 4 * 4 ))
    fi
    # Same layout Raspberry Pi Imager writes: MBR, one bootable FAT32 (LBA,
    # type 0x0c) partition starting at 4 MiB (sector 8192), formatted in
    # place so its hidden-sectors field equals the partition start.
    part_start=8192
    part_sectors=$(( sd_mb * 2048 - part_start ))
    [ $(( part_sectors / 2048 )) -gt "$boot_used_mb" ] || die "--sd-size-mb=$sd_mb is too small (boot files need ${boot_used_mb}MB)."
    # largest cluster size that keeps the volume above FAT32's minimum
    # cluster count (65525)
    spc=1
    for c in 8 4 2; do
        if [ $(( part_sectors / c )) -ge 70000 ]; then spc=$c; break; fi
    done

    info "Creating ${sd_mb}MB SD card image $SD_IMG ($(( spc * 512 )) B clusters)..."
    rm -f "$SD_IMG"
    truncate -s "$(( sd_mb + store_mb ))M" "$SD_IMG"
    if [ "$store_mb" -gt 0 ]; then
        # second partition, type 0xda (raw data): rpisd.dll makes it a vdisk
        # and the kernel's weight store finds the mkwstore header on it
        printf 'label: dos\nstart=%s, size=%s, type=c, bootable\nstart=%s, size=%s, type=da\n' \
            "$part_start" "$part_sectors" "$(( sd_mb * 2048 ))" "$(( store_mb * 2048 ))" | sfdisk --quiet "$SD_IMG"
        dd if="$WSTORE_IMG" of="$SD_IMG" bs=1M seek="$sd_mb" conv=notrunc status=none
        info "Weight store partition: $(basename "$WSTORE_IMG"), ${store_mb}MB at ${sd_mb}MB (type 0xda)"
    else
        printf 'label: dos\nstart=%s, type=c, bootable\n' "$part_start" | sfdisk --quiet "$SD_IMG"
    fi
    # mkfs.vfat takes the filesystem size in 1 KiB blocks
    mkfs.vfat -F 32 -S 512 -s "$spc" -n XENEVABOOT -h "$part_start" --offset "$part_start" "$SD_IMG" $(( part_sectors / 2 )) >/dev/null \
        || die "mkfs.vfat failed on the SD image."
    sd_part="$SD_IMG@@$(( part_start * 512 ))"
    # with a weight store partition the image runs past the FAT volume;
    # mtools would warn that the sizes disagree
    export MTOOLS_SKIP_CHECK=1
    for entry in "$BOOT_DIR"/*; do
        mcopy -o -s -i "$sd_part" "$entry" ::/
    done

    for f in config.txt kernel8.img xeneva.img "${REQUIRED_FW_FILES[@]}"; do
        mdir -i "$sd_part" "::/$f" >/dev/null 2>&1 || die "$f is missing from the SD image boot partition."
    done
    info "Verified boot files on the SD image boot partition."
fi

# --- Summary ---

printf "${STY_GREEN}[rpi5] Done.${STY_RST}\n"
echo "    kernel8.img : $KERNEL8"
echo "    xeneva.img  : $INITRD (${initrd_size_mb}MB, loaded at $INITRD_ADDR)"
echo "    boot files  : $BOOT_DIR/"
if [ "$NO_SD_IMAGE" -eq 0 ]; then
    echo "    SD image    : $SD_IMG"
    echo "    Flash with  : udisksctl unmount -b /dev/sdX1   (every mounted partition first)"
    echo "                  sudo dd if=\"$SD_IMG\" of=/dev/sdX bs=4M conv=fsync oflag=direct status=progress"
    echo "                  udisksctl power-off -b /dev/sdX"
fi
echo "    Display     : HDMI0, the micro-HDMI port next to USB-C power"
echo "    Serial      : debug UART connector between the micro-HDMI ports, 115200 8N1"
[ "$NO_BT" -eq 1 ] || echo "    Bluetooth   : rpibt.dll (BOARD=rpi5) + /bt43455.hcd, advertised as \"XenevaOS\""
