#!/usr/bin/env bash
# package.sh -- build Get Xeneva for Linux and Windows and put it, with the
# Xeneva images from ../Build, in dist/GetXeneva-<version>/:
#
#   getxeneva              Linux installer (X11)
#   GetXeneva.exe          Windows installer (asks for administrator rights)
#   images/rpi3/           xeneva-rpi3.img        <- Build/rpi3   (Scripts/Linux/build_rpi3.sh)
#   images/rpi5/           xeneva-rpi5.img        <- Build/rpi5   (Scripts/Linux/build_rpi5.sh)
#   images/qemu-virt/      fat.img, data.img, QEMU_EFI.fd
#                                                 <- fat.img      (Scripts/Linux/build_and_run_qemu.sh)
#   images/qemu-x86_64/    esp.img, OVMF_CODE.fd, OVMF_VARS.fd
#                                                 <- Build/x86_64 (Scripts/Linux/build_and_run_qemu_x86_64.sh)
#   images/<id>/llm/       the AI build of that target's system image
#   images/models/         the language models (weight stores)
#
# When ../Build/release exists (./build_release.sh) every system image,
# its AI build and the models come from there; otherwise the images come
# from the last development builds listed above, without AI builds.
#
# A target whose image is missing is skipped with a warning; the installer
# then shows it as not in the package.
#
#   ./package.sh [--no-images] [--no-windows] [--zip] [--split] [--out=DIR]
#
# --zip    one archive of the whole package (can be larger than the 2 GiB a
#          GitHub release file may be)
# --split  one archive per target for a GitHub release:
#          GetXeneva-<ver>-<target>.zip = both installers + that target's
#          images (normal and AI build) + the models, plus SHA256SUMS

set -euo pipefail
cd "$(dirname "$0")"
GX="$PWD"
REPO="$(cd .. && pwd)"

IMAGES=1 WINDOWS=1 ZIP=0 SPLIT=0 OUT=""
for a in "$@"; do
	case "$a" in
	--no-images) IMAGES=0 ;;
	--no-windows) WINDOWS=0 ;;
	--zip) ZIP=1 ;;
	--split) SPLIT=1 ;;
	--out=*) OUT="${a#*=}" ;;
	-h | --help) sed -n '2,20p' "$0"; exit 0 ;;
	*) echo "package.sh: unknown option $a" >&2; exit 2 ;;
	esac
done

VERSION="$(sed -n 's/^#define XENEVA_VERSION[[:space:]]*"\(.*\)"/\1/p' version.h)"
NAME="GetXeneva-${VERSION:-dev}"
OUT="${OUT:-$GX/dist}"
PKG="$OUT/$NAME"

# zip OUT FILE|DIR... (python3's zipfile when zip is not installed)
mkzip() {
	if command -v zip >/dev/null 2>&1; then
		zip -qr "$@"
	else
		python3 - "$@" <<'PY'
import os, sys, zipfile
out, paths = sys.argv[1], sys.argv[2:]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=6) as z:
    for p in paths:
        if os.path.isdir(p):
            for root, _, files in os.walk(p):
                for f in sorted(files):
                    full = os.path.join(root, f)
                    z.write(full, full)
        else:
            z.write(p, p)
PY
	fi
}

warn() { printf '\033[33m[package]: %s\033[0m\n' "$*" >&2; }
info() { printf '[package]: %s\n' "$*"; }

make -s linux
[ "$WINDOWS" -eq 1 ] && make -s windows

rm -rf "$PKG"
mkdir -p "$PKG"
cp build/linux/getxeneva "$PKG/"
[ "$WINDOWS" -eq 1 ] && cp build/windows/GetXeneva.exe "$PKG/"

put() { # put TARGET SRC [NAME]
	local dst="$PKG/images/$1/${3:-$(basename "$2")}"
	mkdir -p "$(dirname "$dst")"
	cp --reflink=auto "$2" "$dst"
}

first() { for f in "$@"; do [ -f "$f" ] && { echo "$f"; return 0; }; done; return 1; }

REL="$REPO/Build/release"
rel() { [ -d "$REL" ]; }
if [ "$IMAGES" -eq 1 ]; then
	for b in rpi3 rpi5; do
		if rel && [ -f "$REL/$b/xeneva-$b.img" ]; then
			put "$b" "$REL/$b/xeneva-$b.img"
		elif [ -f "$REPO/Build/$b/xeneva-$b.img" ]; then
			if sfdisk -d "$REPO/Build/$b/xeneva-$b.img" 2>/dev/null | grep -q 'type=da'; then
				warn "Build/$b/xeneva-$b.img carries a model partition; rebuild it without --model ($b skipped)"
				continue
			fi
			put "$b" "$REPO/Build/$b/xeneva-$b.img"
		else
			warn "no Build/$b/xeneva-$b.img; run Scripts/Linux/build_$b.sh first ($b skipped)"
		fi
	done

	fw="$(first /usr/share/edk2/aarch64/QEMU_EFI.fd /usr/share/qemu-efi-aarch64/QEMU_EFI.fd /usr/share/AAVMF/AAVMF_CODE.fd || true)"
	virt_fat="$REPO/fat.img"
	rel && [ -f "$REL/qemu-virt/fat.img" ] && virt_fat="$REL/qemu-virt/fat.img"
	if [ ! -f "$virt_fat" ]; then
		warn "no fat.img; run Scripts/Linux/build_and_run_qemu.sh first (QEMU virt skipped)"
	elif [ -z "$fw" ]; then
		warn "no AArch64 UEFI firmware (QEMU_EFI.fd); install edk2-aarch64 / qemu-efi-aarch64 (QEMU virt skipped)"
	else
		put qemu-virt "$virt_fat"
		put qemu-virt "$fw" QEMU_EFI.fd
		# a fresh data disk, not the developer's
		data="$PKG/images/qemu-virt/data.img"
		dd if=/dev/zero of="$data" bs=1M count=256 status=none
		mkfs.vfat -F 32 -n XENEVADATA "$data" >/dev/null
	fi

	ovmf=""
	for pair in /usr/share/edk2/x64/OVMF_CODE.4m.fd:/usr/share/edk2/x64/OVMF_VARS.4m.fd \
		/usr/share/edk2/x64/OVMF_CODE.fd:/usr/share/edk2/x64/OVMF_VARS.fd \
		/usr/share/OVMF/OVMF_CODE_4M.fd:/usr/share/OVMF/OVMF_VARS_4M.fd \
		/usr/share/OVMF/OVMF_CODE.fd:/usr/share/OVMF/OVMF_VARS.fd \
		/usr/share/edk2/ovmf/OVMF_CODE.fd:/usr/share/edk2/ovmf/OVMF_VARS.fd; do
		[ -f "${pair%%:*}" ] && [ -f "${pair##*:}" ] && { ovmf="$pair"; break; }
	done
	x86_esp="$REPO/Build/x86_64/esp.img"
	rel && [ -f "$REL/qemu-x86_64/esp.img" ] && x86_esp="$REL/qemu-x86_64/esp.img"
	if [ ! -f "$x86_esp" ]; then
		warn "no Build/x86_64/esp.img; run Scripts/Linux/build_and_run_qemu_x86_64.sh first (QEMU x86_64 skipped)"
	elif [ -z "$ovmf" ]; then
		warn "no OVMF firmware; install edk2-ovmf / ovmf (QEMU x86_64 skipped)"
	else
		put qemu-x86_64 "$x86_esp"
		put qemu-x86_64 "${ovmf%%:*}" OVMF_CODE.fd
		put qemu-x86_64 "${ovmf##*:}" OVMF_VARS.fd
	fi

	# the AI assistant: each target's AI build and the models
	if rel; then
		for pair in rpi3:xeneva-rpi3.img rpi5:xeneva-rpi5.img qemu-virt:fat.img qemu-x86_64:esp.img; do
			id="${pair%%:*}" f="${pair#*:}"
			if [ -d "$PKG/images/$id" ] && [ -f "$REL/$id/llm/$f" ]; then
				put "$id/llm" "$REL/$id/llm/$f"
			elif [ -d "$PKG/images/$id" ]; then
				warn "no AI build of $id in Build/release; its install offers no llmchat"
			fi
		done
		for m in "$REL"/models/*.wstore; do
			[ -f "$m" ] && put models "$m"
		done
	else
		warn "no Build/release (./build_release.sh): the package has no AI builds or models"
	fi
fi

# every QEMU ESP must show the loader's resolution menu: drop the NOMENU /
# RESMODE markers headless dev builds leave behind
for esp in "$PKG"/images/qemu-virt/fat.img "$PKG"/images/qemu-virt/llm/fat.img \
	"$PKG"/images/qemu-x86_64/esp.img "$PKG"/images/qemu-x86_64/llm/esp.img; do
	[ -f "$esp" ] || continue
	mdel -i "$esp" ::/NOMENU ::/RESMODE >/dev/null 2>&1 || true
	mdir -i "$esp" ::/NOMENU >/dev/null 2>&1 && { echo "[package]: NOMENU left in $esp" >&2; exit 1; }
done

cat >"$PKG/README.txt" <<EOF
Get Xeneva -- installer for Xeneva $VERSION

Linux:    ./getxeneva
          (writing an SD card asks for your password through pkexec;
           or run it with sudo)
Windows:  GetXeneva.exe  (asks for administrator rights)

Keep the images/ folder next to the installer.

The AI assistant (llmchat with a language model running on the device)
is chosen on the installer's "AI assistant" page; its files are
images/<target>/llm/ and images/models/.
EOF

info "$(du -sh "$PKG" | cut -f1)  $PKG"
(cd "$PKG" && find images -type f 2>/dev/null | sort | sed 's/^/[package]:   /') || true

if [ "$ZIP" -eq 1 ]; then
	(cd "$OUT" && rm -f "$NAME.zip" && mkzip "$NAME.zip" "$NAME")
	info "$OUT/$NAME.zip"
fi

if [ "$SPLIT" -eq 1 ]; then
	(
		cd "$OUT"
		rm -f "$NAME"-*.zip SHA256SUMS
		for dir in "$NAME"/images/*/; do
			id="$(basename "$dir")"
			[ "$id" = models ] && continue
			files=("$NAME/getxeneva" "$NAME/README.txt" "$NAME/images/$id")
			[ -f "$NAME/GetXeneva.exe" ] && files+=("$NAME/GetXeneva.exe")
			[ -d "$NAME/images/models" ] && [ -d "$NAME/images/$id/llm" ] && files+=("$NAME/images/models")
			mkzip "$NAME-$id.zip" "${files[@]}"
			size=$(stat -c %s "$NAME-$id.zip")
			[ "$size" -ge 2147483648 ] && warn "$NAME-$id.zip is $((size >> 20)) MiB: over GitHub's 2 GiB per file"
			info "$OUT/$NAME-$id.zip  ($((size >> 20)) MiB)"
		done
		sha256sum "$NAME"-*.zip >SHA256SUMS
		info "$OUT/SHA256SUMS"
	)
fi
