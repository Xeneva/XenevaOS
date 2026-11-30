#!/bin/bash
set -e

# Build + image + QEMU run for XenevaOS on x86_64 (PC, UEFI).
#
# The kernel is the same source as the AArch64 one (KernelAA64/, ARCH=x86_64
# selects Hal/x86_64), the user space is built with ARCH=x86_64 (see
# Libs/arch.mk): x86_64 binaries land in the x86_64/ directory next to each
# Makefile, so the AArch64 build (Scripts/Linux/build_and_run_qemu.sh) and
# this one never overwrite each other.
#
# Usage: Scripts/Linux/build_and_run_qemu_x86_64.sh [OPTIONS]
#
#   --skip-build            Don't build; pack and boot what is on disk.
#   --kernel-only           Rebuild the kernel (and loader) only, reuse the
#                           user space binaries already built.
#   --all-apps              Also try every other program/driver Makefile with
#                           the ARCH switch. Failures are listed and skipped.
#   --term [cmd args...]    Console only: init starts xesh.exe (or the given
#                           command, written to /shell.cnf) on the
#                           framebuffer TTY, no compositor.
#   --headless              No window: -display none, serial on stdout,
#                           ends after --timeout seconds.
#   --timeout=SEC           Headless run time (default 60).
#   --smp=N                 Cores (default 4).
#   --mem=MB                Memory (default 2048).
#   --resolution=WxH        Boot at this mode without the menu: 640x480,
#                           1024x768 (the default), 1280x1024, 1920x1080.
#   --boot-menu             Show the loader's resolution menu.
#   --accel=MODE            kvm: hardware virtualisation (needs /dev/kvm,
#                           runs at near native speed, -cpu host);
#                           tcg: full emulation, works anywhere (-cpu max,
#                           much slower); auto (default): kvm when /dev/kvm
#                           is usable, tcg otherwise.
#   --no-kvm                Same as --accel=tcg.
#   --no-network            No network card (and no network programs).
#   --hostfwd=SPEC          Forward a host port into the guest, QEMU syntax,
#                           e.g. tcp::8080-:80 (repeatable).
#   --audio=BACKEND         Host side of the emulated Intel HD Audio card
#                           (intel-hda + hda-duplex, driven by ihda.dll):
#                           pipewire, pa, alsa, sdl, none; auto (default)
#                           picks pipewire, then pa, then none.
#   --audio-wav=FILE        Record everything the guest plays into FILE
#                           (QEMU wav backend) instead of the speakers.
#   --no-audio              No sound card.
#   --add=NAME              Also put the x86_64 build of program/driver NAME
#                           (e.g. sndplay.exe) into the image (repeatable).
#                           The image otherwise carries the programs of the
#                           AArch64 image (Resources/resources) that have an
#                           x86_64 build, plus init, xesh and ihda.dll.
#   --put=FILE[:NAME]       Copy a host file into the initrd root, as NAME
#                           (default: its own name); replaces a resource of
#                           the same name (repeatable). E.g. a song, or an
#                           mbrdemo.cnf with "apps audplr:/MUSIC/asilu.mp3"
#                           to open Accent Player playing it at boot.
#   --weight-cache-mb=N     Kernel profile: 0 (default) is the general purpose
#                           kernel; N > 0 builds the LLM kernel with an N MiB
#                           weight cache and puts llmchat.exe and nvme.dll in
#                           the image. Also read from $WEIGHT_CACHE_MB.
#   --model=FILE.gguf       Convert FILE with Tools/wstore/mkwstore and attach
#                           it as an NVMe weight store (/dev/wstore0). Sets
#                           --weight-cache-mb=504 when none is given.
#   --weight-store=IMG      Same, with a ready mkwstore image.
#   --qemu-args="..."       Extra QEMU arguments.
#   -h, --help              This text.
#
# Output: Build/x86_64/ (git ignored): root/ (initrd contents), initrd2.img,
# esp.img, OVMF variable store, serial.log.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"
OUT="$REPO_ROOT/Build/x86_64"

SKIP_BUILD=0
KERNEL_ONLY=0
ALL_APPS=0
TERM_MODE=0
TERM_CMD=""
HEADLESS=0
TIMEOUT=60
SMP=4
MEM=2048
RESOLUTION=""
BOOT_MENU=0
ACCEL_MODE=auto
NETWORK=1
HOSTFWD=""
AUDIO=auto
AUDIO_WAV=""
EXTRA_BINS=""
PUT_FILES=()
QEMU_EXTRA=""
WEIGHT_CACHE_MB="${WEIGHT_CACHE_MB:-}"
WEIGHT_CACHE_FRAME_KB="${WEIGHT_CACHE_FRAME_KB:-256}"
MODEL_GGUF=""
WEIGHT_STORE=""

print_help() {
	sed -n '/^# Usage:/,/^# Output:/p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
	case "$1" in
	--skip-build) SKIP_BUILD=1 ;;
	--kernel-only) KERNEL_ONLY=1 ;;
	--all-apps) ALL_APPS=1 ;;
	--term)
		TERM_MODE=1
		shift
		[ "${1:-}" = "--" ] && shift
		TERM_CMD="$*"
		break
		;;
	--headless) HEADLESS=1 ;;
	--timeout=*) TIMEOUT="${1#*=}" ;;
	--smp=*) SMP="${1#*=}" ;;
	--mem=*) MEM="${1#*=}" ;;
	--resolution=*) RESOLUTION="${1#*=}" ;;
	--boot-menu) BOOT_MENU=1 ;;
	--accel=*) ACCEL_MODE="${1#*=}" ;;
	--no-kvm) ACCEL_MODE=tcg ;;
	--no-network) NETWORK=0 ;;
	--hostfwd=*) HOSTFWD="$HOSTFWD,hostfwd=${1#*=}" ;;
	--audio=*) AUDIO="${1#*=}" ;;
	--audio-wav=*) AUDIO=wav AUDIO_WAV="${1#*=}" ;;
	--no-audio) AUDIO=off ;;
	--add=*) EXTRA_BINS="$EXTRA_BINS ${1#*=}" ;;
	--put=*) PUT_FILES+=("${1#*=}") ;;
	--qemu-args=*) QEMU_EXTRA="${1#*=}" ;;
	--weight-cache-mb=*) WEIGHT_CACHE_MB="${1#*=}" ;;
	--model=*) MODEL_GGUF="$(realpath "${1#*=}")" ;;
	--weight-store=*) WEIGHT_STORE="$(realpath "${1#*=}")" ;;
	-h | --help)
		print_help
		exit 0
		;;
	*)
		echo "[x86_64]: unknown option $1 (see --help)" >&2
		exit 1
		;;
	esac
	shift
done

for tool in clang clang++ lld-link llvm-ar make mkfs.vfat mcopy mmd qemu-system-x86_64; do
	command -v "$tool" >/dev/null 2>&1 || {
		echo "[x86_64]: $tool not found" >&2
		exit 1
	}
done

# --- kernel profile: general purpose, or LLM with a weight cache ---
if [ -n "$MODEL_GGUF" ] && [ -n "$WEIGHT_STORE" ]; then
	echo "[x86_64]: --model and --weight-store both attach the weight store; pick one" >&2
	exit 1
fi
if [ -n "$MODEL_GGUF" ] && { [ ! -f "$MODEL_GGUF" ] || [ "$(head -c 4 "$MODEL_GGUF")" != "GGUF" ]; }; then
	echo "[x86_64]: --model: $MODEL_GGUF is not a GGUF file" >&2
	exit 1
fi
if [ -n "$WEIGHT_STORE" ] && [ ! -f "$WEIGHT_STORE" ]; then
	echo "[x86_64]: --weight-store: $WEIGHT_STORE not found" >&2
	exit 1
fi
# all three installer models (Qwen3 0.6B, Qwen2.5 0.5B, SmolLM2 135M) map whole in 504 MiB
[ -z "$WEIGHT_CACHE_MB" ] && { [ -n "$MODEL_GGUF" ] || [ -n "$WEIGHT_STORE" ]; } && WEIGHT_CACHE_MB=504
WEIGHT_CACHE_MB="${WEIGHT_CACHE_MB:-0}"
case "$WEIGHT_CACHE_MB" in
'' | *[!0-9]*)
	echo "[x86_64]: --weight-cache-mb takes a whole number of MiB" >&2
	exit 1
	;;
esac
WEIGHT_CACHE_MB=$((10#$WEIGHT_CACHE_MB))
if [ "$WEIGHT_CACHE_MB" -gt 0 ]; then
	echo "[+] Kernel profile: LLM (weight cache ${WEIGHT_CACHE_MB} MiB)"
	EXTRA_BINS="$EXTRA_BINS llmchat.exe nvme.dll"
else
	echo "[+] Kernel profile: general purpose"
fi

# the repository path may contain spaces: every make runs inside its
# directory (the Makefiles use relative paths only)
mk() {
	local dir="$1"
	shift
	echo "[+] make -C ${dir#$REPO_ROOT/} $*"
	(cd "$dir" && make "$@")
}

# programs and drivers of the default image (they build for both
# architectures); --all-apps tries the rest
CORE_LIBS="Libs/XEClib Libs/XECrt Libs/Chitralekha"
CORE_PROGS="Process/Init Process/XEShell Process/DeodhaiXR Process/Namdapha Process/XELnch Process/Terminal Process/DeodhaiAudio Process/AudioPlayer"
CORE_DRIVERS="Drivers/virtioblk Drivers/Net/virtionet Drivers/GPU/virtiogpu Drivers/Sound/virtiosnd Drivers/Sound/IntelHDA"
NET_PROGS="Process/NETMngr Process/ping Process/udpecho Process/route Process/iptables Process/nslook Process/dig Process/Ntpd"
[ "$NETWORK" -eq 1 ] && CORE_PROGS="$CORE_PROGS $NET_PROGS"

if [ "$SKIP_BUILD" -eq 0 ]; then
	JOBS="$(nproc 2>/dev/null || echo 4)"

	# the kernel Makefile does not track its flags: a profile change
	# needs a clean kernel build
	profile="wcache=${WEIGHT_CACHE_MB},frame=${WEIGHT_CACHE_FRAME_KB}"
	mkdir -p "$OUT"
	if [ "$(cat "$OUT/kernel-profile" 2>/dev/null)" != "$profile" ]; then
		echo "[+] kernel profile changed to $profile: clean kernel build"
		mk "$REPO_ROOT/KernelAA64" ARCH=x86_64 clean >/dev/null
	fi
	mk "$REPO_ROOT/KernelAA64" ARCH=x86_64 WEIGHT_CACHE_MB="$WEIGHT_CACHE_MB" WEIGHT_CACHE_FRAME_KB="$WEIGHT_CACHE_FRAME_KB" -j"$JOBS" all
	echo "$profile" >"$OUT/kernel-profile"
	mk "$REPO_ROOT/Boot" llvm

	if [ "$KERNEL_ONLY" -eq 0 ]; then
		for d in $CORE_LIBS; do
			mk "$REPO_ROOT/$d" ARCH=x86_64 -j"$JOBS" llvm
		done

		init_flags=""
		[ "$TERM_MODE" -eq 1 ] && init_flags="-D__XENEVA_TERM__"
		# init is the only program whose flavour (desktop / console) changes
		mk "$REPO_ROOT/Process/Init" ARCH=x86_64 clean
		mk "$REPO_ROOT/Process/Init" ARCH=x86_64 BLEED_FLAGS="$init_flags" llvm

		for d in $CORE_PROGS; do
			[ "$d" = "Process/Init" ] && continue
			mk "$REPO_ROOT/$d" ARCH=x86_64 -j"$JOBS" llvm
		done
		for d in $CORE_DRIVERS; do
			mk "$REPO_ROOT/$d" ARCH=x86_64 -j"$JOBS"
		done
		if [ "$WEIGHT_CACHE_MB" -gt 0 ]; then
			mk "$REPO_ROOT/Drivers/NVMe" ARCH=x86_64 -j"$JOBS"
			mk "$REPO_ROOT/Process/llmchat" ARCH=x86_64 -j"$JOBS"
		fi

		if [ "$ALL_APPS" -eq 1 ]; then
			failed=""
			for mf in "$REPO_ROOT"/Process/*/Makefile "$REPO_ROOT"/Drivers/*/Makefile "$REPO_ROOT"/Drivers/*/*/Makefile; do
				grep -q "Libs/arch.mk" "$mf" 2>/dev/null || continue
				d="$(dirname "$mf")"
				rel="${d#$REPO_ROOT/}"
				case " $CORE_PROGS $CORE_DRIVERS " in *" $rel "*) continue ;; esac
				target=llvm
				grep -qE '^llvm:' "$mf" || target=
				if ! (cd "$d" && make ARCH=x86_64 -j"$JOBS" $target >"$d/x86_64-build.log" 2>&1); then
					failed="$failed $rel"
				else
					rm -f "$d/x86_64-build.log"
				fi
			done
			[ -n "$failed" ] && echo "[!] did not build for x86_64 (see <dir>/x86_64-build.log):$failed"
		fi
	fi
fi

# --- the initrd: the architecture independent resources of the AArch64
# image (fonts, configuration, icons, pictures) plus every x86_64 binary ---
echo "[+] Staging $OUT/root"
rm -rf "$OUT/root"
mkdir -p "$OUT/root"
(
	cd "$REPO_ROOT/Resources/resources"
	for f in *; do
		case "$f" in
		EFI | *.exe | *.dll | *.mbk | *.elf | shell.cnf | cores.cnf) continue ;;
		esac
		cp -r "$f" "$OUT/root/"
	done
)
# the programs and drivers of the AArch64 image, built for x86_64
shopt -s nullglob
wanted="init.exe xesh.exe ihda.dll $EXTRA_BINS"
for f in "$REPO_ROOT"/Resources/resources/*.exe "$REPO_ROOT"/Resources/resources/*.dll; do
	wanted="$wanted $(basename "$f")"
done
# llmchat needs the LLM kernel: only that image carries it
if [ "$WEIGHT_CACHE_MB" -eq 0 ]; then
	case " $EXTRA_BINS " in
	*" llmchat.exe "*) ;;
	*) wanted="$(printf '%s\n' $wanted | grep -vx llmchat.exe)" ;;
	esac
fi
[ "$NETWORK" -eq 1 ] && wanted="$wanted netmngr.exe ping.exe udpecho.exe route.exe iptable.exe nslook.exe dig.exe ntpd.exe"
missing=""
# dcltest.exe (in the AArch64 image) runs the DRM KMS self-test, which
# ends by disabling the bochs-drm CRTC -- on x86_64 that is the screen.
# --add=dcltest.exe still puts it in.
case " $EXTRA_BINS " in
*" dcltest.exe "*) ;;
*) wanted="$(printf '%s\n' $wanted | grep -vx dcltest.exe)" ;;
esac
for name in $(printf '%s\n' $wanted | sort -u); do
	found=""
	for bin in "$REPO_ROOT"/Process/*/x86_64/"$name" "$REPO_ROOT"/Drivers/*/x86_64/"$name" "$REPO_ROOT"/Drivers/*/*/x86_64/"$name"; do
		found="$bin"
	done
	if [ -n "$found" ]; then
		cp -f "$found" "$OUT/root/"
	else
		missing="$missing $name"
	fi
done
shopt -u nullglob
[ -n "$missing" ] && echo "[!] no x86_64 build of:$missing"
if [ "$NETWORK" -eq 0 ]; then
	# init skips a missing network daemon
	rm -f "$OUT"/root/{netmngr,ping,udpecho,route,iptable,nslook,dig,ntpd,curl}.exe "$OUT/root/virtnet.dll"
fi
[ -f "$OUT/root/init.exe" ] || {
	echo "[x86_64]: no x86_64 init.exe, build first (without --skip-build)" >&2
	exit 1
}
for spec in "${PUT_FILES[@]}"; do
	src="${spec%%:*}"
	name="${spec#*:}"
	[ "$name" = "$spec" ] && name="$(basename "$src")"
	[ -f "$src" ] || {
		echo "[x86_64]: --put: $src not found" >&2
		exit 1
	}
	cp -f "$src" "$OUT/root/$name"
	echo "[+] put $src as /$name"
done
if [ "$TERM_MODE" -eq 1 ] && [ -n "$TERM_CMD" ]; then
	printf '%s\n' "$TERM_CMD" >"$OUT/root/shell.cnf"
fi

# launcher entries whose program is not in this image are dropped
if [ -f "$OUT/root/lncher.cnf" ]; then
	python3 - "$OUT/root" <<'PY'
import os, re, sys
root = sys.argv[1]
p = os.path.join(root, 'lncher.cnf')
s = open(p, newline='').read()
blocks = re.findall(r'\{.*?\}', s, flags=re.S)
keep = []
for b in blocks:
    m = re.search(r'\[App\]/?([^|\r\n]+)', b)
    if not m or os.path.exists(os.path.join(root, m.group(1).strip())):
        keep.append(b)
nl = '\r\n' if '\r\n' in s else '\n'
open(p, 'w', newline='').write((nl + nl).join(keep) + nl)
print('[+] lncher.cnf: %d of %d launcher entries have an x86_64 program' % (len(keep), len(blocks)))
PY
fi

size_mb=$(du -sm "$OUT/root" | cut -f1)
initrd_mb=$(((size_mb * 3 + 1) / 2))
[ "$initrd_mb" -lt 64 ] && initrd_mb=64
echo "[+] initrd2.img: ${initrd_mb} MB FAT32"
rm -f "$OUT/initrd2.img"
dd if=/dev/zero of="$OUT/initrd2.img" bs=1M count="$initrd_mb" status=none
mkfs.vfat -F 32 "$OUT/initrd2.img" >/dev/null
for f in "$OUT"/root/*; do
	mcopy -o -s -i "$OUT/initrd2.img" "$f" ::/
done

# --- the EFI system partition ---
LOADER="$REPO_ROOT/Boot/Build/EFI/BOOT/BOOTx64.efi"
KERNEL="$REPO_ROOT/KernelAA64/KernelX64.exe"
for f in "$LOADER" "$KERNEL"; do
	[ -f "$f" ] || {
		echo "[x86_64]: $f missing, build first" >&2
		exit 1
	}
done
esp_mb=$((initrd_mb + 32))
rm -f "$OUT/esp.img"
dd if=/dev/zero of="$OUT/esp.img" bs=1M count="$esp_mb" status=none
mkfs.vfat -F 32 "$OUT/esp.img" >/dev/null
mmd -i "$OUT/esp.img" ::/EFI ::/EFI/BOOT ::/EFI/XENEVA
mcopy -o -i "$OUT/esp.img" "$LOADER" ::/EFI/BOOT/BOOTX64.EFI
mcopy -o -i "$OUT/esp.img" "$KERNEL" ::/EFI/XENEVA/xnkrnl.exe
mcopy -o -i "$OUT/esp.img" "$OUT/initrd2.img" ::/initrd2.img
if [ "$BOOT_MENU" -eq 0 ] || [ "$HEADLESS" -eq 1 ]; then
	echo 1 >"$OUT/nomenu"
	mcopy -o -i "$OUT/esp.img" "$OUT/nomenu" ::/NOMENU
fi
if [ -n "$RESOLUTION" ]; then
	# the loader's RESMODE file holds its menu index (Boot/xnldr.cpp)
	case "$RESOLUTION" in
	640x480) mode=0 ;;
	1024x768) mode=1 ;;
	1280x1024) mode=2 ;;
	1920x1080) mode=3 ;;
	*)
		echo "[x86_64]: --resolution takes 640x480, 1024x768, 1280x1024 or 1920x1080" >&2
		exit 1
		;;
	esac
	printf '%s' "$mode" >"$OUT/resmode"
	mcopy -o -i "$OUT/esp.img" "$OUT/resmode" ::/RESMODE
fi

# --- firmware ---
OVMF_CODE=""
OVMF_VARS=""
for pair in \
	"/usr/share/edk2/x64/OVMF_CODE.4m.fd:/usr/share/edk2/x64/OVMF_VARS.4m.fd" \
	"/usr/share/edk2/x64/OVMF_CODE.fd:/usr/share/edk2/x64/OVMF_VARS.fd" \
	"/usr/share/OVMF/OVMF_CODE_4M.fd:/usr/share/OVMF/OVMF_VARS_4M.fd" \
	"/usr/share/OVMF/OVMF_CODE.fd:/usr/share/OVMF/OVMF_VARS.fd" \
	"/usr/share/edk2/ovmf/OVMF_CODE.fd:/usr/share/edk2/ovmf/OVMF_VARS.fd" \
	"/usr/share/qemu/ovmf-x86_64-code.bin:/usr/share/qemu/ovmf-x86_64-vars.bin"; do
	c="${pair%%:*}"
	v="${pair##*:}"
	if [ -f "$c" ] && [ -f "$v" ]; then
		OVMF_CODE="$c"
		OVMF_VARS="$v"
		break
	fi
done
[ -n "$OVMF_CODE" ] || {
	echo "[x86_64]: OVMF (edk2 x64 firmware) not found; install edk2-ovmf / ovmf" >&2
	exit 1
}
[ -f "$OUT/vars.fd" ] || cp "$OVMF_VARS" "$OUT/vars.fd"

kvm_usable=0
[ -r /dev/kvm ] && [ -w /dev/kvm ] && kvm_usable=1
case "$ACCEL_MODE" in
auto) [ "$kvm_usable" -eq 1 ] && ACCEL_MODE=kvm || ACCEL_MODE=tcg ;;
kvm)
	if [ "$kvm_usable" -eq 0 ]; then
		echo "[x86_64]: --accel=kvm: /dev/kvm is missing or not accessible (enable VT-x/AMD-V in the firmware, load kvm_intel/kvm_amd, add yourself to the kvm group) or use --accel=tcg" >&2
		exit 1
	fi
	;;
tcg) ;;
*)
	echo "[x86_64]: --accel takes kvm, tcg or auto" >&2
	exit 1
	;;
esac
if [ "$ACCEL_MODE" = kvm ]; then
	ACCEL=(-accel kvm -cpu host)
else
	# full emulation: -cpu max has the TSC, APIC and SSE features the kernel uses
	ACCEL=(-accel tcg,thread=multi -cpu max)
fi
echo "[+] accelerator: $ACCEL_MODE"

QEMU=(qemu-system-x86_64 -machine q35 "${ACCEL[@]}" -smp "$SMP" -m "$MEM"
	-drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE"
	-drive "if=pflash,format=raw,file=$OUT/vars.fd"
	-drive "file=$OUT/esp.img,format=raw,if=none,id=esp" -device virtio-blk-pci,drive=esp
	-device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0
	-vga std -no-reboot)
if [ "$AUDIO" != off ]; then
	if [ "$AUDIO" = auto ]; then
		AUDIO=none
		if command -v pw-cli >/dev/null 2>&1 && pw-cli info 0 >/dev/null 2>&1; then
			AUDIO=pipewire
		elif command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1; then
			AUDIO=pa
		fi
	fi
	if [ "$AUDIO" = wav ]; then
		audiodev="wav,id=snd0,path=$AUDIO_WAV"
	else
		audiodev="$AUDIO,id=snd0"
	fi
	echo "[+] audio: Intel HD Audio -> $AUDIO${AUDIO_WAV:+ ($AUDIO_WAV)}"
	# a recording has no input side: output only codec then
	codec=hda-duplex
	[ "$AUDIO" = wav ] && codec=hda-output
	QEMU+=(-audiodev "$audiodev" -device intel-hda,id=hda -device "$codec,audiodev=snd0")
fi
if [ "$NETWORK" -eq 1 ]; then
	# QEMU user networking, the addresses of the AArch64 script: guest
	# 10.0.2.15 (DHCP), gateway/host 10.0.2.2, DNS 10.0.2.3
	QEMU+=(-netdev "user,id=net0,ipv4=on,net=10.0.2.0/24,host=10.0.2.2,dhcpstart=10.0.2.15,dns=10.0.2.3$HOSTFWD"
		-device virtio-net-pci,netdev=net0,disable-legacy=on)
fi
# LLM weight store on an emulated NVMe controller (nvme.dll)
WSTORE_IMG="$WEIGHT_STORE"
if [ -n "$MODEL_GGUF" ]; then
	wstore_dir="$REPO_ROOT/Build/wstore"
	mkdir -p "$wstore_dir"
	(cd "$REPO_ROOT/Tools/wstore" && make -s OUT=../../Build/wstore ../../Build/wstore/mkwstore)
	WSTORE_IMG="$wstore_dir/$(basename "$MODEL_GGUF" .gguf)-${WEIGHT_CACHE_FRAME_KB}k.img"
	if [ ! -f "$WSTORE_IMG" ] || [ "$MODEL_GGUF" -nt "$WSTORE_IMG" ] || [ "$wstore_dir/mkwstore" -nt "$WSTORE_IMG" ]; then
		echo "[+] Converting $MODEL_GGUF into a weight store..."
		"$wstore_dir/mkwstore" -o "$WSTORE_IMG" -i "$MODEL_GGUF" -c "$WEIGHT_CACHE_FRAME_KB" -n "$(basename "$MODEL_GGUF" .gguf)"
	fi
fi
if [ -n "$WSTORE_IMG" ]; then
	QEMU+=(-drive "file=${WSTORE_IMG//,/,,},format=raw,if=none,id=wstore,readonly=on"
		-device nvme,serial=XENEVA-WSTORE,drive=wstore)
	echo "[+] Weight store on NVMe: $WSTORE_IMG (read-only)"
fi
# shellcheck disable=SC2206
[ -n "$QEMU_EXTRA" ] && QEMU+=($QEMU_EXTRA)

echo "[+] ${QEMU[*]}"
if [ "$HEADLESS" -eq 1 ]; then
	timeout "$TIMEOUT" "${QEMU[@]}" -display none -serial stdio | tee "$OUT/serial.log" || true
else
	"${QEMU[@]}" -serial "file:$OUT/serial.log"
	echo "[+] serial log: $OUT/serial.log"
fi
