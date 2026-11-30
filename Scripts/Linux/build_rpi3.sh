#!/bin/bash
set -e

# Build + image script for XenevaOS on Raspberry Pi 3B / 3B+ (AArch64).
#
# Boot chain on the Pi:
#   bootcode.bin -> start.elf (VideoCore firmware) reads config.txt
#     -> loads kernel8.img (LittleBoot) at 0x80000, xeneva.img as initramfs,
#        and the board DTB, then enters LittleBoot at EL2 with x0 = DTB
#     -> LittleBoot finds EFI/XENEVA/xnkrnl.exe inside the initramfs (FAT32),
#        maps it and jumps to KernelAA64 (built with BOARD=rpi3)
#     -> KernelAA64 mounts the same initramfs as its root file system.
#
# So xeneva.img is the QEMU initrd2.img contents plus EFI/XENEVA/xnkrnl.exe.
#
# Usage: Scripts/Linux/build_rpi3.sh [OPTIONS]
#
#   --llvm                  Build with LLVM/Clang (default).
#   --gcc                   Build with GCC (aarch64-linux-gnu-).
#   --skip-build            Don't build anything; reassemble the images from the
#                           last rpi3 build (Build/rpi3/xnkrnl.exe, kernel8.img).
#   --force-user-apps       Also rebuild userspace libs/apps and redeploy them
#                           into Resources/resources/ before packing.
#   --apps=LIST             Rebuild only the listed apps (comma separated).
#   --bleed                 Streamlined profile (same meaning as the QEMU script).
#   --soak / --debug-alloc  Kernel test/debug options (same as the QEMU script).
#   --weight-cache-mb=N     Kernel profile (same as the QEMU script): 0 is the
#                           general purpose kernel, N > 0 the LLM kernel with
#                           an N MiB weight cache. The Pi 3 has 1 GiB of RAM.
#   --no-network            Leave the network userspace out of the image.
#   --no-audio              Leave the audio userspace out of the image.
#   --no-doom               Leave doom.exe/doom2.wad out of the image.
#   --no-netsurf            Leave NetSurf out of the image.
#   --isolate-cpus=LIST     Reserve cores for bound threads (writes
#                           /cores.cnf, e.g. --isolate-cpus=3). Without it
#                           every core is general purpose, as in the QEMU
#                           script; Resources/resources/cores.cnf is ignored.
#   --initrd-size-mb=N      Size of xeneva.img (default: auto).
#   --sd-size-mb=N          Size of the SD card image (default: auto); a weight
#                           store partition is added on top.
#   --hdmi-cvt=WxH          Drive HDMI with a custom mode (hdmi_group=2,
#                           hdmi_mode=87, hdmi_cvt W H 60 6), e.g. 800x480 for
#                           the Waveshare 5"/7" HDMI touch LCDs, which
#                           otherwise come up in a 640x480 fallback mode.
#   --initrd-addr=ADDR      Physical address the firmware loads xeneva.img at
#                           (default 0x08000000, same place QEMU puts -initrd).
#   --firmware-dir=DIR      Use Pi firmware files from DIR instead of fetching
#                           them (also $RPI_FIRMWARE_DIR). DIR must contain
#                           bootcode.bin, start.elf, fixup.dat and the DTBs.
#   --firmware-ref=REF      raspberrypi/firmware git tag/branch to fetch
#                           (default 1.20250430, also $RPI_FIRMWARE_REF).
#   --out=DIR               Output directory (default Build/rpi3).
#   --no-sd-image           Only produce kernel8.img, xeneva.img and boot/.
#   --no-usb                Leave the DWC2 USB host driver (dwc2.dll) out of
#                           the image; it is loaded through /board.cnf.
#                           --no-audio likewise leaves out the headphone jack
#                           driver (rpisnd.dll) along with the audio userspace.
#   --no-watchdog           Do not arm the hardware watchdog (/wdog.cnf is
#                           written for real-hardware images by default).
#   --no-bt                 Leave the on-board Bluetooth driver (rpibt.dll) and
#                           its controller patch out of the image.
#   --no-wifi               Leave the CYW43455 WLAN driver (cyw43455.dll) and
#                           its firmware out of the image. Without it the
#                           kernel is built with RPI3_WIFI=1: the EMMC
#                           controller drives the WLAN (GPIO34-39) and the SD
#                           card moves to SDHOST (Board/Rpi3bp/rpi3sdhost.c).
#   --maibra[=APPS]         Maibra transfers between devices
#                           (Docs/Development/Maibra.md): pack the transport
#                           daemon maibrad.exe, /maibra.cnf and the element
#                           blocks (calceq.mbk, pbframe.mbk), and rebuild what
#                           carries them (Chitralekha, DeodhaiXR, Init,
#                           Calculator, XENotes, Phulbari). init opens APPS one
#                           after another (comma separated: calc, xenotes,
#                           phulbari; default xenotes). Devices on the
#                           same network find each other by UDP broadcast
#                           (port 47801) and show as portals on the right edge
#                           of the screen while a widget is dragged.
#   --maibra-peer=IP[,NAME] Also add a device by address, for networks that
#                           keep Wi-Fi clients from seeing each other's
#                           broadcasts (e.g. the Pi 5's address).
#   --maibra-name=NAME      This device's name on the other screen
#                           (default rpi3).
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
#   --serve-name=NAME       This device's name on the chat page (default rpi3).
#   --wifi-ssid=NAME        Join this Wi-Fi network at boot and stay joined
#   --wifi-pass=PASSPHRASE  (wifictl auto, /wifi.cnf). Leave the pass out for an
#                           open network. Written into the image only.
#   --wifi-firmware-dir=DIR Use cyfmac43455-sdio-standard.bin,
#                           cyfmac43455-sdio.clm_blob, brcmfmac43455-sdio.txt
#                           (Pi 3B+) and cyfmac43430-sdio.bin,
#                           cyfmac43430-sdio.clm_blob, brcmfmac43430-sdio.txt
#                           (Pi 3B) from DIR instead of downloading them (also
#                           $RPI_WIFI_FIRMWARE_DIR). Packed as /cyw43455.* and
#                           /cyw43430.* (.bin, .clm, .txt).
#   --wifi-firmware-ref=REF RPi-Distro/firmware-nonfree commit to fetch them
#                           from (also $RPI_WIFI_FIRMWARE_REF).
#   --no-sd                 Leave the SD card driver (rpisd.dll) out of the
#                           image. With it, every MBR partition of the card
#                           is a vdisk (the boot partition mounts as FAT).
#   --model=FILE.gguf       LLM kernel: convert FILE with Tools/wstore/mkwstore
#                           and write it to a second, raw partition of the SD
#                           image (type 0xda); the kernel opens it as
#                           /dev/wstore0 and llmchat.exe is packed. Without
#                           --weight-cache-mb the cache is sized to map the
#                           whole model.
#   --llama-bench=FILE      Pack FILE, a static AArch64 Linux build of llama.cpp's
#                           llama-bench, as /lbench.elf (it runs through the
#                           kernel's Linux ABI). Point it at the weight store:
#                           lbench.elf -m /dev/wstore0 -t 4 -C 0xf --cpu-strict 1
#   --core-freq=MHZ         The VPU/core clock, which also drives the L2 cache and
#                           the memory bus (default 250, which keeps the serial
#                           console steady; Raspberry Pi OS runs it at 400, and
#                           memory bound work such as LLM inference is faster).
#   --head-q4               With --model: requantize the output projection to
#                           Q4_0 (Tools/wstore/ggufq). About 10-20% fewer bytes
#                           per token, but small models lose factual recall
#                           with it (Qwen2.5-0.5B starts refusing questions).
#   --weight-store=IMG      Same, with a ready mkwstore image.
#   --fake-model-mb=N       Same, with a generated N MiB test model the
#                           kernel verifies end to end at boot.
#   --bt-firmware=FILE      Use FILE as the CYW43455 Bluetooth patch
#                           (BCM4345C0.hcd) instead of fetching it (also
#                           $RPI_BT_FIRMWARE). Packed as /bt43455.hcd.
#   --bt-firmware-ref=REF   RPi-Distro/bluez-firmware commit to fetch the patch
#                           and its licence from (also $RPI_BT_FIRMWARE_REF).
#   --term                  Console only: no compositor or desktop, init
#                           starts the xesh shell on the HDMI console.
#   --term=CMD              Console only, init runs CMD instead of xesh,
#                           e.g. --term="llmchat -c 512" (written to /shell.cnf).
#   --qemu                  After building, boot it on QEMU's raspi3b machine.
#   --headless              With --qemu: no display, stop after a timeout
#                           ($XENEVA_QEMU_TIMEOUT seconds, default 60).
#   -h, --help              Show this help and exit.
#
# Outputs (in Build/rpi3 by default):
#   kernel8.img         LittleBoot flat binary
#   xnkrnl.exe          KernelAA64 built with BOARD=rpi3
#   xeneva.img          FAT32 initramfs: EFI/XENEVA/xnkrnl.exe + system files
#   boot/               Contents of the SD card boot partition (copy these
#                       onto a FAT32-formatted card if you prefer)
#   xeneva-rpi3.img     Whole SD card image (MBR + FAT32 boot partition,
#                       plus the raw weight store partition with --model)
#
# Write the SD image with, e.g.:
#   udisksctl unmount -b /dev/sdX1     (a mounted partition is written back on eject)
#   sudo dd if=Build/rpi3/xeneva-rpi3.img of=/dev/sdX bs=4M conv=fsync oflag=direct status=progress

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
WEIGHT_CACHE_MB="${WEIGHT_CACHE_MB:-0}"
WEIGHT_CACHE_FRAME_KB="${WEIGHT_CACHE_FRAME_KB:-256}"
MODEL_GGUF=""
HEAD_Q4=0
CORE_FREQ=250
LLAMA_BENCH=""
WEIGHT_CACHE_SET=0
WEIGHT_STORE=""
FAKE_MODEL_MB=0
NO_SD=0
NO_NETWORK=0
NO_AUDIO=0
NO_DOOM=0
NO_NETSURF=0
ISOLATE_CPUS=""
HDMI_CVT=""
INITRD_SIZE_MB=""
SD_SIZE_MB=""
INITRD_ADDR="${RPI_INITRD_ADDR:-0x08000000}"
FW_DIR="${RPI_FIRMWARE_DIR:-}"
FW_REF="${RPI_FIRMWARE_REF:-1.20250430}"
OUT_DIR="$REPO_ROOT/Build/rpi3"
NO_SD_IMAGE=0
NO_USB=0
NO_BT=0
NO_WIFI=0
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
# RPi-Distro/firmware-nonfree, the same files build_rpi5.sh packs: the Pi 3B+
# and the Pi 5 carry the same CYW43455
WIFI_FW_REF="${RPI_WIFI_FIRMWARE_REF:-5d2295b633d94641253e16ba90fc847436fc9d4a}"
NO_WATCHDOG=0
BT_FW_FILE="${RPI_BT_FIRMWARE:-}"
# RPi-Distro/bluez-firmware (pios/trixie, 2025-10-02): BCM4345C0.hcd and
# LICENSE.cypress, the Cypress licence it is redistributed under.
BT_FW_REF="${RPI_BT_FIRMWARE_REF:-cdf61dc691a49ff01a124752bd04194907f0f9cd}"
RUN_QEMU=0
HEADLESS=0
TERM_MODE=0
TERM_CMD=""

# Files the Pi 3 boot partition needs from raspberrypi/firmware (boot/).
FW_FILES=(
    bootcode.bin
    start.elf
    fixup.dat
    bcm2710-rpi-3-b-plus.dtb
    bcm2710-rpi-3-b.dtb
    LICENCE.broadcom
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
    printf "${STY_CYAN}[rpi3]${STY_RST} %s\n" "$*"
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
        --weight-cache-mb=*) WEIGHT_CACHE_MB="${1#*=}"; WEIGHT_CACHE_SET=1 ;;
        --weight-cache-mb) shift; WEIGHT_CACHE_MB="${1:-}"; WEIGHT_CACHE_SET=1 ;;
        --head-q4) HEAD_Q4=1 ;;
        --core-freq=*) CORE_FREQ="${1#*=}" ;;
        --llama-bench=*) LLAMA_BENCH="$(abs_path "${1#*=}")" ;;
        --no-network) NO_NETWORK=1 ;;
        --no-audio) NO_AUDIO=1 ;;
        --no-doom) NO_DOOM=1 ;;
        --no-netsurf) NO_NETSURF=1 ;;
        --isolate-cpus=*) ISOLATE_CPUS="${1#*=}" ;;
        --hdmi-cvt=*) HDMI_CVT="${1#*=}" ;;
        --initrd-size-mb=*) INITRD_SIZE_MB="${1#*=}" ;;
        --sd-size-mb=*) SD_SIZE_MB="${1#*=}" ;;
        --initrd-addr=*) INITRD_ADDR="${1#*=}" ;;
        --firmware-dir=*) FW_DIR="$(abs_path "${1#*=}")" ;;
        --firmware-ref=*) FW_REF="${1#*=}" ;;
        --out=*) OUT_DIR="$(abs_path "${1#*=}")" ;;
        --no-sd-image) NO_SD_IMAGE=1 ;;
        --no-usb) NO_USB=1 ;;
        --no-bt) NO_BT=1 ;;
        --no-wifi) NO_WIFI=1 ;;
        --maibra) MAIBRA=1; MAIBRADEMO="xenotes" ;;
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
        --no-sd) NO_SD=1 ;;
        --model=*) MODEL_GGUF="$(abs_path "${1#*=}")" ;;
        --weight-store=*) WEIGHT_STORE="$(abs_path "${1#*=}")" ;;
        --fake-model-mb=*) FAKE_MODEL_MB="${1#*=}" ;;
        --no-watchdog) NO_WATCHDOG=1 ;;
        --bt-firmware=*) BT_FW_FILE="$(abs_path "${1#*=}")" ;;
        --bt-firmware-ref=*) BT_FW_REF="${1#*=}" ;;
        --term) TERM_MODE=1 ;;
        --term=*) TERM_MODE=1; TERM_CMD="${1#*=}" ;;
        --qemu) RUN_QEMU=1 ;;
        --headless) HEADLESS=1 ;;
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
    [ -n "$MAIBRA_NAME" ] || MAIBRA_NAME="rpi3"
    # one Pathik in the world: he starts on the Pi 5, this meadow waits
    PATHIK_AWAY="${PATHIK_AWAY:-1}"
    [ "$SKIP_BUILD" -eq 0 ] || info "--maibra with --skip-build: packing whatever Maibra files the last build left in Resources/resources."
fi

# --serve: llmchat's chat page + the QR window; --wifi-ssid: join at boot.
# Init, wifictl and AIPool carry them: a partial build (--apps) gets them too
if [ "$AIPOOL" -eq 1 ]; then
    [ "$NO_NETWORK" -eq 0 ] || die "--serve needs the network (drop --no-network)."
    [ -n "$MODEL_GGUF" ] || [ -n "$WEIGHT_STORE" ] || die "--serve needs a model: add --model=FILE.gguf."
    [[ "$AIPOOL_PORT" =~ ^[0-9]+$ ]] && [ "$AIPOOL_PORT" -gt 0 ] && [ "$AIPOOL_PORT" -lt 65536 ] \
        || die "--serve=PORT: '$AIPOOL_PORT' is not a port number."
    [ -n "$AIPOOL_NAME" ] || AIPOOL_NAME="rpi3"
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
if [ -n "$HDMI_CVT" ]; then
    case "$HDMI_CVT" in
        [0-9]*x[0-9]*) ;;
        *) die "--hdmi-cvt must look like 800x480." ;;
    esac
fi
case "$INITRD_ADDR" in
    0x[0-9a-fA-F]*) ;;
    *) die "--initrd-addr must be a hex address like 0x08000000." ;;
esac
case "$CORE_FREQ" in
    ''|*[!0-9]*) die "--core-freq must be a whole number of MHz." ;;
esac
[ "$CORE_FREQ" -ge 250 ] && [ "$CORE_FREQ" -le 500 ] || die "--core-freq must be between 250 and 500 MHz (the Pi 3B+ default is 400)."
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
if [ -n "$LLAMA_BENCH" ]; then
    [ -f "$LLAMA_BENCH" ] || die "--llama-bench: $LLAMA_BENCH not found."
    [ "$(head -c 4 "$LLAMA_BENCH" | od -An -tx1 | tr -d ' \n')" = "7f454c46" ] || die "--llama-bench: $LLAMA_BENCH is not an ELF file."
fi
[ "${#TERM_CMD}" -le 127 ] || die "--term=CMD is limited to 127 characters (init reads /shell.cnf into 128 bytes)."

# --- Host tools ---

need_tools=(mkfs.vfat mcopy mmd mdel mdir minfo truncate)
[ "$NO_SD_IMAGE" -eq 1 ] || need_tools+=(sfdisk dd)
[ "$RUN_QEMU" -eq 0 ] || need_tools+=(qemu-system-aarch64)
{ [ -n "$FW_DIR" ] && { [ "$NO_BT" -eq 1 ] || [ -n "$BT_FW_FILE" ]; } && { [ "$NO_WIFI" -eq 1 ] || [ -n "$WIFI_FW_DIR" ]; }; } || need_tools+=(curl)
for tool in "${need_tools[@]}"; do
    command -v "$tool" >/dev/null 2>&1 || die "Required host tool '$tool' not found."
done

mkdir -p "$OUT_DIR"
cd "$REPO_ROOT"

# the weight store (mkwstore image) goes into a raw partition after the boot
# partition; mkwstore output is cached in Build/wstore like the QEMU script
WSTORE_IMG=""
if [ "$store_sources" -gt 0 ] && [ "$NO_SD_IMAGE" -eq 0 ]; then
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
            # the output projection is read whole for every token: Q4_0 halves it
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
fi

# a model is mapped whole when the cache's pin limit (90% of the frames,
# WCACHE_PIN_LIMIT_PERCENT) covers every chunk plus llmchat's 8 spare frames
if [ -n "$WSTORE_IMG" ]; then
    store_chunks=$(od -An -tu8 -j32 -N8 "$WSTORE_IMG" | tr -d ' ')
    store_chunk_kb=$(( $(od -An -tu4 -j16 -N4 "$WSTORE_IMG" | tr -d ' ') / 1024 ))
    need_frames=$(( ((store_chunks + 8) * 100 + 89) / 90 + 1 ))
    need_mb=$(( (need_frames * store_chunk_kb + 8191) / 8192 * 8 ))
    if [ "$WEIGHT_CACHE_SET" -eq 0 ] && [ "$AIPOOL_ROLE" = worker ] && [ "$need_mb" -gt 480 ]; then
        # a worker holds only the layers the --serve device gives it, and
        # the planner asks how much that can be: leave the Pi 3 its memory
        WEIGHT_CACHE_MB=480
        info "Weight cache ${WEIGHT_CACHE_MB} MiB for a worker (the whole model would need ${need_mb} MiB): it holds a share of the layers"
    elif [ "$WEIGHT_CACHE_SET" -eq 0 ]; then
        WEIGHT_CACHE_MB=$need_mb
        info "Weight cache sized to map the whole model: ${WEIGHT_CACHE_MB} MiB ($store_chunks chunks of ${store_chunk_kb} KiB)"
    elif [ "$WEIGHT_CACHE_MB" -eq 0 ]; then
        info "warning: the weight store needs the LLM kernel; drop --weight-cache-mb=0 to size it automatically."
    elif [ "$WEIGHT_CACHE_MB" -lt "$need_mb" ]; then
        info "warning: ${WEIGHT_CACHE_MB} MiB can't map the whole model (needs ${need_mb} MiB); llmchat maps it layer by layer."
    fi
fi

# --- Build ---

if [ "$SKIP_BUILD" -eq 0 ]; then
    if [ "$BUILD_USER_APPS" -eq 0 ] && [ ! -f "$REPO_ROOT/Process/Init/init.exe" ]; then
        info "Process/Init/init.exe not found; building user space too (same as --force-user-apps)."
        BUILD_USER_APPS=1
    fi

    info "Building LittleBoot (kernel8.img) with $TOOLCHAIN..."
    ( cd "$REPO_ROOT/LittleBoot" && make clean && make BOARD=rpi3 "$TOOLCHAIN" )

    case "$WEIGHT_CACHE_MB" in
        ''|*[!0-9]*)
            echo "--weight-cache-mb must be a whole number of MiB (0 = general purpose kernel)" >&2
            exit 1
        ;;
    esac
    WEIGHT_CACHE_MB=$((10#$WEIGHT_CACHE_MB))
    if [ "$WEIGHT_CACHE_MB" -gt 0 ]; then
        info "Kernel profile: LLM (weight cache ${WEIGHT_CACHE_MB} MiB)"
        if [ "$WEIGHT_CACHE_MB" -gt 512 ]; then
            echo "warning: a ${WEIGHT_CACHE_MB} MiB weight cache leaves little of the Pi 3's 1 GiB for the system" >&2
        fi
    else
        info "Kernel profile: general purpose (no weight cache)"
    fi
    info "Building KernelAA64 (BOARD=rpi3)$([ "$BUILD_USER_APPS" -eq 1 ] && echo ' and user space') with $TOOLCHAIN..."
    # lib/{llvm,gcc}.sh are the same build steps build_and_run_qemu.sh uses.
    # BOARD=rpi3 selects __TARGET_BOARD_RPI3__ in the kernel; the EFI loader
    # is skipped because the Pi boots through LittleBoot. The virtio drivers
    # (and static components) are QEMU-only, so they are not built here.
    BOARD=rpi3
    SKIP_BOOTAA64=1
    STATIC_COMPONENTS=0
    # the WLAN takes the EMMC controller, the SD card moves to SDHOST
    RPI3_WIFI=$(( NO_WIFI ? 0 : 1 ))
    export MAIBRA MAIBRADEMO MAIBRA_NAME MAIBRA_PEER MAIBRA_PEER_NAME PATHIK_AWAY
    export AIPOOL AIPOOL_NAME AIPOOL_PORT
    export BOARD SKIP_BOOTAA64 STATIC_COMPONENTS BUILD_USER_APPS USER_APPS BLEED SOAK DEBUG_ALLOC WEIGHT_CACHE_MB WEIGHT_CACHE_FRAME_KB \
           NO_NETWORK NO_AUDIO NO_DOOM NO_NETSURF RPI3_WIFI
    pushd "$SCRIPT_DIR" >/dev/null
    if [ "$TOOLCHAIN" = llvm ]; then
        source ./lib/llvm.sh
    else
        source ./lib/gcc.sh
    fi
    popd >/dev/null

    # Stash the rpi3 kernel: KernelAA64/KernelAA64.exe is shared with the QEMU
    # flow, which rebuilds it for qemu_virt. --skip-build packs this copy.
    cp -f "$REPO_ROOT/LittleBoot/kernel8.img" "$OUT_DIR/kernel8.img"
    cp -f "$REPO_ROOT/KernelAA64/KernelAA64.exe" "$OUT_DIR/xnkrnl.exe"
    # which SD controller this kernel uses: --skip-build must not pair it
    # with an image built the other way
    echo "$RPI3_WIFI" > "$OUT_DIR/.rpi3_wifi"

    # board drivers loaded by the driver manager from /board.cnf; they link
    # against the import library of the kernel just built
    if [ "$NO_USB" -eq 0 ]; then
        info "Building the DWC2 USB host driver (dwc2.dll)..."
        ( cd "$REPO_ROOT/Drivers/USB/dwc2-otg" && make clean && make )
        cp -f "$REPO_ROOT/Drivers/USB/dwc2-otg/dwc2.dll" "$OUT_DIR/dwc2.dll"
    fi
    if [ "$NO_AUDIO" -eq 0 ]; then
        info "Building the headphone jack audio driver (rpisnd.dll)..."
        ( cd "$REPO_ROOT/Drivers/Sound/RPI" && make clean && make )
        cp -f "$REPO_ROOT/Drivers/Sound/RPI/rpisnd.dll" "$OUT_DIR/rpisnd.dll"
    fi
    if [ "$NO_BT" -eq 0 ]; then
        info "Building the on-board Bluetooth driver (rpibt.dll)..."
        ( cd "$REPO_ROOT/Drivers/Bt/RPI" && make clean && make )
        cp -f "$REPO_ROOT/Drivers/Bt/RPI/rpibt.dll" "$OUT_DIR/rpibt.dll"
    fi
    if [ "$NO_WIFI" -eq 0 ]; then
        info "Building the CYW43455 WLAN driver (cyw43455.dll)..."
        ( cd "$REPO_ROOT/Drivers/Net/wifi/cyw43455" && make clean >/dev/null && make BOARD=rpi3 ) \
            || die "cyw43455.dll failed to build."
        cp -f "$REPO_ROOT/Drivers/Net/wifi/cyw43455/cyw43455.dll" "$OUT_DIR/cyw43455.dll"
    fi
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
    if [ "$NO_SD" -eq 0 ]; then
        info "Building the SD card driver (rpisd.dll)..."
        ( cd "$REPO_ROOT/Drivers/SD/RPI" && make clean && make )
        cp -f "$REPO_ROOT/Drivers/SD/RPI/rpisd.dll" "$OUT_DIR/rpisd.dll"
    fi
    if [ "$WEIGHT_CACHE_MB" -gt 0 ]; then
        info "Building llmchat.exe..."
        ( cd "$REPO_ROOT/Process/llmchat" && make clean && make )
        cp -f "$REPO_ROOT/Process/llmchat/llmchat.exe" "$OUT_DIR/llmchat.exe"
    else
        rm -f "$OUT_DIR/llmchat.exe"
    fi
    printf "${STY_YELLOW}[rpi3] Note: KernelAA64/KernelAA64.exe is now the rpi3 build; run build_and_run_qemu.sh without --skip-build before booting QEMU virt.${STY_RST}\n"
else
    info "--skip-build: reusing the last rpi3 build in $OUT_DIR."
    [ -f "$OUT_DIR/xnkrnl.exe" ] || die "$OUT_DIR/xnkrnl.exe missing; run once without --skip-build."
    if [ "$NO_USB" -eq 0 ] && [ ! -f "$OUT_DIR/dwc2.dll" ]; then
        die "$OUT_DIR/dwc2.dll missing; run once without --skip-build (or pass --no-usb)."
    fi
    if [ "$NO_AUDIO" -eq 0 ] && [ ! -f "$OUT_DIR/rpisnd.dll" ]; then
        die "$OUT_DIR/rpisnd.dll missing; run once without --skip-build (or pass --no-audio)."
    fi
    if [ "$NO_BT" -eq 0 ] && [ ! -f "$OUT_DIR/rpibt.dll" ]; then
        die "$OUT_DIR/rpibt.dll missing; run once without --skip-build (or pass --no-bt)."
    fi
    if [ "$NO_SD" -eq 0 ] && [ ! -f "$OUT_DIR/rpisd.dll" ]; then
        die "$OUT_DIR/rpisd.dll missing; run once without --skip-build (or pass --no-sd)."
    fi
    if [ "$NO_WIFI" -eq 0 ] && [ ! -f "$OUT_DIR/cyw43455.dll" ]; then
        die "$OUT_DIR/cyw43455.dll missing; run once without --skip-build (or pass --no-wifi)."
    fi
    built_wifi="$(cat "$OUT_DIR/.rpi3_wifi" 2>/dev/null || echo 0)"
    if [ "$built_wifi" != "$(( NO_WIFI ? 0 : 1 ))" ]; then
        die "the last rpi3 kernel was built $([ "$built_wifi" = 1 ] && echo with || echo without) Wi-Fi (SD card on $([ "$built_wifi" = 1 ] && echo SDHOST || echo EMMC)); rebuild without --skip-build, or $([ "$built_wifi" = 1 ] && echo drop --no-wifi || echo pass --no-wifi)."
    fi
    # the tree copy is current only if LittleBoot was last built for the
    # Pi 3: build_rpi5.sh (BOARD=rpi5) writes the same kernel8.img
    lb_board="$(cat "$REPO_ROOT/LittleBoot/obj/.board" 2>/dev/null || echo rpi3)"
    if [ -f "$REPO_ROOT/LittleBoot/kernel8.img" ] && [ "$lb_board" = rpi3 ]; then
        cp -f "$REPO_ROOT/LittleBoot/kernel8.img" "$OUT_DIR/kernel8.img"
    fi
    [ -f "$OUT_DIR/kernel8.img" ] || die "kernel8.img missing; run once without --skip-build."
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

# --- Bluetooth controller patch ---
# The CYW43455 runs a RAM patch that the driver uploads over the UART on
# every boot (controller RAM does not survive power off). It is Cypress
# firmware, redistributable under LICENSE.cypress, which goes onto the boot
# partition next to the Broadcom licence of the Pi firmware.

BT_FW_HCD=""
BT_FW_LICENSE=""
if [ "$NO_BT" -eq 0 ]; then
    if [ -n "$BT_FW_FILE" ]; then
        [ -f "$BT_FW_FILE" ] || die "Bluetooth patch $BT_FW_FILE does not exist."
        BT_FW_HCD="$BT_FW_FILE"
        lic="$(dirname "$BT_FW_FILE")/LICENSE.cypress"
        [ -f "$lic" ] && BT_FW_LICENSE="$lic"
    else
        bt_fw_dir="$REPO_ROOT/Build/bt-firmware/$BT_FW_REF"
        mkdir -p "$bt_fw_dir"
        # BCM4345C0: Pi 3B+ (CYW43455); BCM43430A1: Pi 3B (CYW43438)
        for f in BCM4345C0.hcd BCM43430A1.hcd LICENSE.cypress; do
            [ -f "$bt_fw_dir/$f" ] && continue
            info "Fetching Bluetooth firmware $f ($BT_FW_REF)..."
            curl -fsSL --retry 3 -o "$bt_fw_dir/$f.part" \
                "https://github.com/RPi-Distro/bluez-firmware/raw/$BT_FW_REF/debian/firmware/broadcom/$f" \
                || die "Download of $f failed. Pass --bt-firmware=FILE (or --no-bt) instead."
            mv -f "$bt_fw_dir/$f.part" "$bt_fw_dir/$f"
        done
        BT_FW_HCD="$bt_fw_dir/BCM4345C0.hcd"
        BT_FW_HCD_43430="$bt_fw_dir/BCM43430A1.hcd"
        BT_FW_LICENSE="$bt_fw_dir/LICENSE.cypress"
    fi
    # an .hcd is a list of HCI commands: the first one is a write RAM (4C FC)
    if [ "$(head -c 2 "$BT_FW_HCD" | od -An -tx1 | tr -d ' \n')" != "4cfc" ]; then
        die "$BT_FW_HCD does not look like a Broadcom .hcd patch."
    fi
fi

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

info "Creating ${initrd_size_mb}MB FAT32 xeneva.img..."
rm -f "$INITRD"
truncate -s "${initrd_size_mb}M" "$INITRD"
# 4 KiB clusters (-s 8 x 512 B) are required: LittleBoot (ramdisk.c) loads
# xnkrnl.exe one cluster per 4 KiB page and parses directories assuming that
# geometry. The image is smaller than FAT32's "suggested" 65525 clusters;
# mkfs.vfat warns but the volume is valid FAT32 (BPB fat32 fields set), which
# is what both LittleBoot and the kernel's FAT driver read.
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
        # QEMU's simulated WLAN: the kernel loads /wifi.dll whenever it
        # exists and it would fake a wlan0 next to the CYW43455
        wifi.dll)
            [ "$NO_WIFI" -eq 0 ] && return 0 || return 1 ;;
        # packed from $OUT_DIR when the kernel has a weight cache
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
        # init runs the DCL self-test on every boot while it is present; it
        # holds the BKL for ~300 ms right as the desktop starts
        dcltest.exe)
            return 0 ;;
        # core reservation is decided by --isolate-cpus, not a stale file
        cores.cnf)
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
# (same filter as build_and_run_qemu.sh).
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

# board drivers: the driver manager reads /board.cnf on non-PCIe boards,
# "(count)" then one "[name]/file|" line per driver
board_entries=()
if [ "$NO_USB" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/dwc2.dll" ::/dwc2.dll
    board_entries+=("[DWC2-USB]/dwc2.dll|")
fi
if [ "$NO_AUDIO" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/rpisnd.dll" ::/rpisnd.dll
    board_entries+=("[RPI-AUDIO]/rpisnd.dll|")
fi
if [ "$NO_BT" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/rpibt.dll" ::/rpibt.dll
    mcopy -o -i "$INITRD" "$BT_FW_HCD" ::/bt43455.hcd
    # Pi 3B: rpibt.dll picks the patch by the controller's LMP subversion
    [ -z "${BT_FW_HCD_43430:-}" ] || mcopy -o -i "$INITRD" "$BT_FW_HCD_43430" ::/bt43430.hcd
    board_entries+=("[RPI-BT]/rpibt.dll|")
fi
if [ "$NO_SD" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/rpisd.dll" ::/rpisd.dll
    board_entries+=("[RPI-SD]/rpisd.dll|")
fi
if [ "$NO_WIFI" -eq 0 ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/cyw43455.dll" ::/cyw43455.dll
    board_entries+=("[RPI-WIFI]/cyw43455.dll|")
    # the chip's firmware, regulatory (CLM) blob and board NVRAM, cached in
    # Build/wifi-firmware/<ref> (shared with build_rpi5.sh); 8.3 names. Both
    # chips: the Pi 3B+ has the CYW43455, the Pi 3B the CYW43438 (43430)
    if [ -z "$WIFI_FW_DIR" ]; then
        WIFI_FW_DIR="$REPO_ROOT/Build/wifi-firmware/$WIFI_FW_REF"
        mkdir -p "$WIFI_FW_DIR"
        for f in cypress/cyfmac43455-sdio-standard.bin cypress/cyfmac43455-sdio.clm_blob \
                 brcm/brcmfmac43455-sdio.txt \
                 cypress/cyfmac43430-sdio.bin cypress/cyfmac43430-sdio.clm_blob \
                 brcm/brcmfmac43430-sdio.txt; do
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
    for name in cyfmac43455-sdio-standard.bin cyfmac43455-sdio.clm_blob brcmfmac43455-sdio.txt \
                cyfmac43430-sdio.bin cyfmac43430-sdio.clm_blob brcmfmac43430-sdio.txt; do
        [ -f "$WIFI_FW_DIR/$name" ] || die "$WIFI_FW_DIR/$name missing (or pass --no-wifi)."
    done
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/cyfmac43455-sdio-standard.bin" ::/cyw43455.bin
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/cyfmac43455-sdio.clm_blob" ::/cyw43455.clm
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/brcmfmac43455-sdio.txt" ::/cyw43455.txt
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/cyfmac43430-sdio.bin" ::/cyw43430.bin
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/cyfmac43430-sdio.clm_blob" ::/cyw43430.clm
    mcopy -o -i "$INITRD" "$WIFI_FW_DIR/brcmfmac43430-sdio.txt" ::/cyw43430.txt
    info "WLAN firmware (CYW43455 and CYW43438) packed from $WIFI_FW_DIR"
fi
if [ -f "$OUT_DIR/llmchat.exe" ]; then
    mcopy -o -i "$INITRD" "$OUT_DIR/llmchat.exe" ::/llmchat.exe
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
if [ -n "$LLAMA_BENCH" ]; then
    lb_tmp="$(mktemp)"
    aarch64-linux-gnu-strip -o "$lb_tmp" "$LLAMA_BENCH" 2>/dev/null || cp -f "$LLAMA_BENCH" "$lb_tmp"
    mcopy -o -i "$INITRD" "$lb_tmp" ::/lbench.elf
    rm -f "$lb_tmp"
    info "llama-bench packed as /lbench.elf"
fi
if [ "${#board_entries[@]}" -gt 0 ]; then
    board_tmp="$(mktemp)"
    printf '(%d)\r\n' "${#board_entries[@]}" > "$board_tmp"
    printf '%s\r\n' "${board_entries[@]}" >> "$board_tmp"
    mcopy -o -i "$INITRD" "$board_tmp" ::/board.cnf
    rm -f "$board_tmp"
    info "Board drivers packed via /board.cnf: ${board_entries[*]}"
fi

# hardware watchdog: reset after 15 s without the kernel's 1 s pet. Left out of
# --qemu runs, whose power manager resets the moment the watchdog is armed.
if [ "$RUN_QEMU" -eq 0 ] && [ "$NO_WATCHDOG" -eq 0 ]; then
    wdog_tmp="$(mktemp)"
    printf 'timeout=15000\n' > "$wdog_tmp"
    mcopy -o -i "$INITRD" "$wdog_tmp" ::/wdog.cnf
    rm -f "$wdog_tmp"
    info "Hardware watchdog enabled (/wdog.cnf, 15 s)"
fi

if [ -n "$ISOLATE_CPUS" ]; then
    info "Reserving cores $ISOLATE_CPUS for bound threads (/cores.cnf)"
    cores_tmp="$(mktemp)"
    printf 'isolate=%s\n' "$ISOLATE_CPUS" > "$cores_tmp"
    mcopy -o -i "$INITRD" "$cores_tmp" ::/cores.cnf
    rm -f "$cores_tmp"
fi

# --- Pi firmware ---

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
            || die "Download of $f failed. Pass --firmware-dir=DIR with the Pi firmware files instead."
        mv -f "$FW_DIR/$f.part" "$FW_DIR/$f"
    done
fi
for f in bootcode.bin start.elf fixup.dat bcm2710-rpi-3-b-plus.dtb; do
    [ -f "$FW_DIR/$f" ] || die "Firmware file $f missing in $FW_DIR."
done

# --- Boot partition tree ---

BOOT_DIR="$OUT_DIR/boot"
info "Assembling boot partition contents in $BOOT_DIR..."
rm -rf "$BOOT_DIR"
mkdir -p "$BOOT_DIR/overlays"
for f in "${FW_FILES[@]}"; do
    [ -f "$FW_DIR/$f" ] && cp -f "$FW_DIR/$f" "$BOOT_DIR/$f"
done
rmdir "$BOOT_DIR/overlays" 2>/dev/null || true
cp -f "$KERNEL8" "$BOOT_DIR/kernel8.img"
[ -z "$BT_FW_LICENSE" ] || cp -f "$BT_FW_LICENSE" "$BOOT_DIR/LICENCE.cypress"
cp -f "$INITRD" "$BOOT_DIR/xeneva.img"

# enable_uart=1 makes the firmware pin the core clock at 250 MHz: leave it
# out when a different clock was asked for (LittleBoot sets up the mini UART
# itself and computes its divisor from the clock the firmware reports)
UART_LINE="enable_uart=1"
[ "$CORE_FREQ" = 250 ] || UART_LINE="# enable_uart=1 left out: it would pin core_freq to 250"

cat > "$BOOT_DIR/config.txt" <<EOF
# XenevaOS -- Raspberry Pi 3B/3B+ boot configuration
# Generated by Scripts/Linux/build_rpi3.sh; edits are lost on rebuild.

[all]
# 64-bit boot: start.elf loads kernel8.img (LittleBoot) at 0x80000 and
# enters it at EL2 with x0 = device tree.
arm_64bit=1
kernel=kernel8.img

# FAT32 initramfs holding EFI/XENEVA/xnkrnl.exe and the system files.
# Fixed address instead of "followkernel": LittleBoot's .bss reaches
# ~8.5 MiB past the end of kernel8.img and would overwrite it.
initramfs xeneva.img ${INITRD_ADDR}

# Serial console: LittleBoot and the kernel drive the mini UART on
# GPIO14/15 (pins 8/10), 115200 8N1. The PL011 stays on GPIO30-33 for the
# on-board Bluetooth controller (rpibt.dll). The mini UART's baud rate
# follows the VPU core clock, so keep that clock fixed (enable_uart=1 also
# does this when the mini UART is the primary UART).
${UART_LINE}
core_freq=${CORE_FREQ}

# HDMI console: LittleBoot asks the VideoCore for a 1024x768x32
# framebuffer through the mailbox; drive HDMI even if hotplug is missed.
hdmi_force_hotplug=1
disable_overscan=1
gpu_mem=64

# Pi 3B+: the firmware drops the ARM from 1.4 to 1.2 GHz at this soft limit
# (default 60 C, 70 C is the documented maximum). Hard throttling at 85 C and
# under-voltage protection are unchanged.
temp_soft_limit=70
EOF

if [ -n "$HDMI_CVT" ]; then
    cat >> "$BOOT_DIR/config.txt" <<EOF

# custom HDMI mode for the attached panel (--hdmi-cvt=$HDMI_CVT)
hdmi_group=2
hdmi_mode=87
hdmi_cvt ${HDMI_CVT%x*} ${HDMI_CVT#*x} 60 6 0 0 0
hdmi_drive=1
EOF
fi

# --- SD card image ---

SD_IMG="$OUT_DIR/xeneva-rpi3.img"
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
    # type 0x0c) partition starting at 4 MiB (sector 8192), filesystem
    # formatted in place so its hidden-sectors field equals the partition
    # start, as the Pi boot ROM / firmware see on every stock card.
    part_start=8192
    part_sectors=$(( sd_mb * 2048 - part_start ))
    [ $(( part_sectors / 2048 )) -gt "$boot_used_mb" ] || die "--sd-size-mb=$sd_mb is too small (boot files need ${boot_used_mb}MB)."
    # largest cluster size that keeps the volume above FAT32's minimum
    # cluster count (65525); the ROM treats fewer clusters as FAT16
    spc=1
    for c in 8 4 2; do
        if [ $(( part_sectors / c )) -ge 70000 ]; then spc=$c; break; fi
    done

    info "Creating ${sd_mb}MB SD card image $SD_IMG ($(( spc * 512 )) B clusters)..."
    rm -f "$SD_IMG"
    truncate -s "$(( sd_mb + store_mb ))M" "$SD_IMG"
    if [ "$store_mb" -gt 0 ]; then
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
    for entry in "$BOOT_DIR"/*; do
        mcopy -o -s -i "$sd_part" "$entry" ::/
    done

    # the Pi boot ROM needs exactly these at the partition root
    for f in bootcode.bin start.elf fixup.dat config.txt kernel8.img xeneva.img bcm2710-rpi-3-b-plus.dtb; do
        mdir -i "$sd_part" "::/$f" >/dev/null 2>&1 || die "$f is missing from the SD image boot partition."
    done
    info "Verified firmware files on the SD image boot partition."
fi

# --- Summary ---

printf "${STY_GREEN}[rpi3] Done.${STY_RST}\n"
echo "    kernel8.img : $KERNEL8"
echo "    xeneva.img  : $INITRD (${initrd_size_mb}MB, loaded at $INITRD_ADDR)"
echo "    boot files  : $BOOT_DIR/"
if [ "$NO_SD_IMAGE" -eq 0 ]; then
    echo "    SD image    : $SD_IMG"
    echo "    Flash with  : udisksctl unmount -b /dev/sdX1   (every mounted partition first)"
    echo "                  sudo dd if=\"$SD_IMG\" of=/dev/sdX bs=4M conv=fsync oflag=direct status=progress"
    echo "                  udisksctl power-off -b /dev/sdX"
fi
echo "    Serial      : mini UART on GPIO14 (TX, pin 8) / GPIO15 (RX, pin 10), 115200 8N1"
[ "$NO_BT" -eq 1 ] || echo "    Bluetooth   : rpibt.dll + /bt43455.hcd, advertised as \"XenevaOS\""

# --- Optional QEMU raspi3b run ---

if [ "$RUN_QEMU" -eq 1 ]; then
    QEMU_ARGS=(
        -M raspi3b
        -kernel "$KERNEL8"
        -dtb "$FW_DIR/bcm2710-rpi-3-b-plus.dtb"
        -initrd "$INITRD"
        # serial0 is the PL011 (Bluetooth), serial1 the mini UART console
        -serial null
        -serial stdio
    )
    # QEMU's SD card must be a power of two in size: boot a padded copy
    if [ "$NO_SD_IMAGE" -eq 0 ] && [ -f "$SD_IMG" ]; then
        qemu_sd="$OUT_DIR/xeneva-rpi3-qemu.img"
        sd_bytes=$(stat -c %s "$SD_IMG")
        pow2=1048576
        while [ "$pow2" -lt "$sd_bytes" ]; do pow2=$(( pow2 * 2 )); done
        cp -f --reflink=auto "$SD_IMG" "$qemu_sd"
        truncate -s "$pow2" "$qemu_sd"
        QEMU_ARGS+=(-drive "file=${qemu_sd//,/,,},format=raw,if=sd")
        info "SD card: $qemu_sd ($(( pow2 / 1048576 ))MB)"
    fi
    info "Booting on QEMU raspi3b..."
    if [ "$HEADLESS" -eq 1 ]; then
        timeout --foreground "${XENEVA_QEMU_TIMEOUT:-60}" \
            qemu-system-aarch64 "${QEMU_ARGS[@]}" -display none || true
    else
        qemu-system-aarch64 "${QEMU_ARGS[@]}"
    fi
fi
