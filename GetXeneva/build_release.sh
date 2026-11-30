#!/usr/bin/env bash
# build_release.sh -- build every image Get Xeneva installs, twice: the
# normal system, and its AI build (the LLM kernel with a weight cache of
# GX_LLM_CACHE_MB, plus llmchat.exe). Also converts the models the
# installer offers into weight stores. Everything lands in
# ../Build/release/, where package.sh picks it up:
#
#   rpi3/xeneva-rpi3.img          rpi3/llm/xeneva-rpi3.img
#   rpi5/xeneva-rpi5.img          rpi5/llm/xeneva-rpi5.img
#   qemu-virt/fat.img             qemu-virt/llm/fat.img
#   qemu-x86_64/esp.img           qemu-x86_64/llm/esp.img
#   models/Qwen_Qwen3-0.6B.wstore, Qwen2.5-0.5B.wstore,
#          SmolLM2-135M-Instruct.wstore
#
# The models come from ../Build/models (GGUF files). The QEMU builds run
# last and the normal profile last, so the tree is left as a normal QEMU
# development build.
#
#   ./build_release.sh [--only=rpi3,rpi5,qemu-virt,qemu-x86_64,models]

set -euo pipefail
cd "$(dirname "$0")"
GX="$PWD"
REPO="$(cd .. && pwd)"
REL="$REPO/Build/release"
CACHE_MB="$(sed -n 's/^#define GX_LLM_CACHE_MB[[:space:]]*\([0-9]*\).*/\1/p' src/gx.h)"
ONLY="rpi3,rpi5,qemu-virt,qemu-x86_64,models"
for a in "$@"; do
	case "$a" in
	--only=*) ONLY="${a#*=}" ;;
	-h | --help) sed -n '2,22p' "$0"; exit 0 ;;
	*) echo "build_release.sh: unknown option $a" >&2; exit 2 ;;
	esac
done
want() { case ",$ONLY," in *",$1,"*) return 0 ;; esac; return 1; }
info() { printf '\033[1m[release]: %s\033[0m\n' "$*"; }
LOG="$REL/logs"
mkdir -p "$LOG"
# copy a build output only when that build just wrote it
fresh() { # fresh FILE SINCE LOG
	if [ ! -f "$1" ] || [ "$(stat -c %Y "$1")" -lt "$2" ]; then
		echo "[release]: $1 was not rebuilt; see $3" >&2
		exit 1
	fi
}

# models: GGUF in Build/models -> weight store (256 KiB chunks, the
# kernel's frame size)
declare -A MODELS=(
	[Qwen_Qwen3-0.6B.wstore]="Qwen_Qwen3-0.6B-Q4_0.gguf"
	[Qwen2.5-0.5B.wstore]="Qwen2.5-0.5B-Instruct-Q4_0.gguf"
	[SmolLM2-135M-Instruct.wstore]="SmolLM2-135M-Instruct-Q8_0.gguf"
)
if want models; then
	mkdir -p "$REL/models" "$REPO/Build/wstore"
	(cd "$REPO/Tools/wstore" && make -s OUT=../../Build/wstore ../../Build/wstore/mkwstore)
	for out in "${!MODELS[@]}"; do
		src="$REPO/Build/models/${MODELS[$out]}"
		[ -f "$src" ] || { echo "missing $src" >&2; exit 1; }
		if [ ! -f "$REL/models/$out" ] || [ "$src" -nt "$REL/models/$out" ]; then
			info "model $out <- ${MODELS[$out]}"
			"$REPO/Build/wstore/mkwstore" -o "$REL/models/$out" -i "$src" -c 256 -n "${out%.wstore}" >"$LOG/model-$out.log"
		fi
	done
fi

# The QEMU builds below run --headless, which drops NOMENU (and maybe
# RESMODE) on the ESP so the loader skips its resolution menu. A release
# image must show the menu, or ARM boots the smallest mode: strip them.
menu_on() { # menu_on ESP
	mdel -i "$1" ::/NOMENU ::/RESMODE >/dev/null 2>&1 || true
	if mdir -i "$1" ::/NOMENU >/dev/null 2>&1; then
		echo "[release]: could not remove NOMENU from $1" >&2
		exit 1
	fi
}

for b in rpi3 rpi5; do
	want "$b" || continue
	info "$b: normal build"
	"$REPO/Scripts/Linux/build_$b.sh" --force-user-apps --weight-cache-mb=0 --out="$REL/$b" >"$LOG/$b.log" 2>&1
	sfdisk -d "$REL/$b/xeneva-$b.img" | grep -q 'type=da' && { echo "[release]: $b normal build has a model partition" >&2; exit 1; }
	info "$b: AI build (weight cache $CACHE_MB MiB)"
	"$REPO/Scripts/Linux/build_$b.sh" --force-user-apps --weight-cache-mb="$CACHE_MB" --out="$REL/$b-llm.build" >"$LOG/$b-llm.log" 2>&1
	sfdisk -d "$REL/$b-llm.build/xeneva-$b.img" | grep -q 'type=da' && { echo "[release]: $b AI build has a model partition" >&2; exit 1; }
	mkdir -p "$REL/$b/llm"
	mv -f "$REL/$b-llm.build/xeneva-$b.img" "$REL/$b/llm/xeneva-$b.img"
	rm -rf "$REL/$b-llm.build"
done

if want qemu-x86_64; then
	X86_APPS="Control Files Calculator monitor Piano"
	for app in $X86_APPS; do
		(cd "$REPO/Process/$app" && make ARCH=x86_64 clean >/dev/null 2>&1 && make ARCH=x86_64 llvm >"$LOG/x86-$app.log" 2>&1)
	done
	ADD=(--add=ctrl.exe --add=file.exe --add=calc.exe --add=monitor.exe --add=piano.exe)
	info "qemu-x86_64: AI build (weight cache $CACHE_MB MiB)"
	t0=$(date +%s)
	"$REPO/Scripts/Linux/build_and_run_qemu_x86_64.sh" "${ADD[@]}" --weight-cache-mb="$CACHE_MB" --headless --timeout=1 \
		>"$LOG/x86-llm.log" 2>&1
	fresh "$REPO/Build/x86_64/esp.img" "$t0" "$LOG/x86-llm.log"
	mkdir -p "$REL/qemu-x86_64/llm"
	cp -f "$REPO/Build/x86_64/esp.img" "$REL/qemu-x86_64/llm/esp.img"
	menu_on "$REL/qemu-x86_64/llm/esp.img"
	info "qemu-x86_64: normal build"
	t0=$(date +%s)
	"$REPO/Scripts/Linux/build_and_run_qemu_x86_64.sh" "${ADD[@]}" --weight-cache-mb=0 --headless --timeout=1 \
		>"$LOG/x86.log" 2>&1
	fresh "$REPO/Build/x86_64/esp.img" "$t0" "$LOG/x86.log"
	cp -f "$REPO/Build/x86_64/esp.img" "$REL/qemu-x86_64/esp.img"
	menu_on "$REL/qemu-x86_64/esp.img"
fi

if want qemu-virt; then
	rm -f "$REPO/Resources/resources/mbrdemo.cnf"
	info "qemu-virt: AI build (weight cache $CACHE_MB MiB)"
	t0=$(date +%s)
	QEMU_TIMEOUT=1 "$REPO/Scripts/Linux/build_and_run_qemu.sh" --llvm --force-user-apps --weight-cache-mb="$CACHE_MB" \
		--headless >"$LOG/virt-llm.log" 2>&1 || true
	fresh "$REPO/fat.img" "$t0" "$LOG/virt-llm.log"
	mkdir -p "$REL/qemu-virt/llm"
	cp -f "$REPO/fat.img" "$REL/qemu-virt/llm/fat.img"
	menu_on "$REL/qemu-virt/llm/fat.img"
	info "qemu-virt: normal build"
	t0=$(date +%s)
	QEMU_TIMEOUT=1 "$REPO/Scripts/Linux/build_and_run_qemu.sh" --llvm --force-user-apps --weight-cache-mb=0 \
		--headless >"$LOG/virt.log" 2>&1 || true
	fresh "$REPO/fat.img" "$t0" "$LOG/virt.log"
	cp -f "$REPO/fat.img" "$REL/qemu-virt/fat.img"
	menu_on "$REL/qemu-virt/fat.img"
fi

info "done: $REL (logs in $LOG)"
(cd "$REL" && find . -name '*.img' -o -name '*.wstore' | sort | while read -r f; do
	printf '[release]:   %-36s %s\n' "$f" "$(du -h "$f" | cut -f1)"
done)
