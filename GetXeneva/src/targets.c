/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
* All rights reserved.
*
* Redistribution and use in source and binary forms, with or without
* modification, are permitted provided that the following conditions are met:
*
* 1. Redistributions of source code must retain the above copyright notice, this
*    list of conditions and the following disclaimer.
*
* 2. Redistributions in binary form must reproduce the above copyright notice,
*    this list of conditions and the following disclaimer in the documentation
*    and/or other materials provided with the distribution.
*
* THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
* AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
* IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
* DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
* FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
* DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
* SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
* CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
* OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
* OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*
**/

/*
 * targets.c -- what can be installed, and where its files come from.
 *
 * Every target reads its files from images/<id>/ next to the installer
 * (package.sh fills that from the Build/ outputs). A drive target writes
 * files[0] raw to the chosen storage device; a QEMU target copies all
 * files to a folder and leaves a launch script there.
 */

#include "gx.h"
#include "../version.h"
#include <string.h>

const char* gx_arch_name[GX_ARCH_COUNT] = { "x86_64", "ARM64" };

const GxTarget gx_targets[] = {
	{ GX_ARCH_ARM64, "rpi3", "Raspberry Pi 3",
	  "Raspberry Pi 3 Model B / B+. Writes a bootable SD card (LittleBoot, kernel and the system partition).",
	  GX_KIND_DRIVE, { "xeneva-rpi3.img" }, "A microSD card of 1 GB or more" },
	{ GX_ARCH_ARM64, "rpi5", "Raspberry Pi 5",
	  "Raspberry Pi 5. Writes a bootable SD card with the Pi 5 kernel, USB (DWC3), SD and Wi-Fi drivers.",
	  GX_KIND_DRIVE, { "xeneva-rpi5.img" }, "A microSD card of 1 GB or more" },
	{ GX_ARCH_ARM64, "qemu-virt", "QEMU virt",
	  "The QEMU AArch64 \"virt\" machine with virtio GPU, input, network, sound and a persistent data disk.",
	  GX_KIND_QEMU, { "fat.img", "data.img", "QEMU_EFI.fd" }, "QEMU (qemu-system-aarch64)" },
	{ GX_ARCH_X86_64, "qemu-x86_64", "QEMU",
	  "A QEMU q35 PC with UEFI (OVMF), Intel HD Audio and virtio network. Uses KVM / WHPX when available.",
	  GX_KIND_QEMU, { "esp.img", "OVMF_CODE.fd", "OVMF_VARS.fd" }, "QEMU (qemu-system-x86_64)" },
};

const int gx_target_count = (int)(sizeof(gx_targets) / sizeof(gx_targets[0]));

const GxModel gx_models[] = {
	{ "Qwen_Qwen3-0.6B.wstore", "Qwen3 0.6B", "Q4_0",
	  "The best answers of the three. About 4 words a second on a Raspberry Pi 3, much faster on a Pi 5 or a PC." },
	{ "Qwen2.5-0.5B.wstore", "Qwen2.5 0.5B", "Q4_0",
	  "A little smaller and quicker than Qwen3, good for short questions." },
	{ "SmolLM2-135M-Instruct.wstore", "SmolLM2 135M Instruct", "Q8_0",
	  "Tiny and fast. Simple answers; good for trying llmchat out on any board." },
};

const int gx_model_count = (int)(sizeof(gx_models) / sizeof(gx_models[0]));

#define MIB (1024ull * 1024ull)

/*
 * gx_store_layout -- the same layout Scripts/Linux/build_rpi*.sh --model
 * writes: the store starts on the first 4 MiB boundary after the system
 * image and its partition spans whole 4 MiB units.
 */
void gx_store_layout(uint64_t img_size, uint64_t store_size, uint64_t* store_off, uint64_t* store_span) {
	*store_off = (img_size + 4 * MIB - 1) / (4 * MIB) * (4 * MIB);
	*store_span = (store_size + 4 * MIB - 1) / (4 * MIB) * (4 * MIB);
}

static void _le32(uint8_t* p, uint32_t v) {
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}

/*
 * gx_mbr_add_store -- MBR partition slot 2 (bytes 462..477) for the store.
 * The kernel finds a weight store by its header on any partition; 0xda
 * ("non-filesystem data") keeps other systems from offering to format it.
 */
int gx_mbr_add_store(uint8_t* s, uint64_t store_off, uint64_t store_span) {
	if (s[510] != 0x55 || s[511] != 0xAA)
		return -1;
	uint8_t* e = s + 446 + 16;
	for (int i = 0; i < 16; i++)
		if (e[i])
			return -1;
	uint64_t lba = store_off / 512, sectors = store_span / 512;
	if (lba + sectors > 0xFFFFFFFFull)
		return -1;
	e[0] = 0x00;							   /* not bootable */
	e[1] = 0xFE; e[2] = 0xFF; e[3] = 0xFF;	   /* CHS: use the LBA fields */
	e[4] = 0xDA;
	e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;
	_le32(e + 8, (uint32_t)lba);
	_le32(e + 12, (uint32_t)sectors);
	return 0;
}

/* append to a bounded buffer */
static void _cat(char* out, size_t n, const char* s) {
	size_t l = strlen(out), k = strlen(s);
	if (l + k >= n)
		k = n - 1 - l;
	memcpy(out + l, s, k);
	out[l + k] = 0;
}

/*
 * gx_qemu_script -- the launcher left next to the copied images, with
 * paths relative to the script, so the folder can be moved. Same machine
 * as Scripts/Linux/build_and_run_qemu*.sh, without the developer options.
 */
void gx_qemu_script(const GxTarget* t, int windows, int with_model, char* out, size_t n) {
	int x86 = t->arch == GX_ARCH_X86_64;
	const char* nl = windows ? "\r\n" : "\n";
	const char* cont = windows ? " ^" : " \\";
	const char* dir = windows ? "%~dp0" : "$DIR/";
	char line[512];
	out[0] = 0;

#define L(...)                                  \
	do {                                        \
		gx_fmt(line, sizeof(line), __VA_ARGS__); \
		_cat(out, n, line);                     \
		_cat(out, n, nl);                       \
	} while (0)

	if (windows) {
		L("@echo off");
		L("rem %s %s (%s) -- written by %s %s", XENEVA_NAME, XENEVA_VERSION, t->name, GETXENEVA_NAME, GETXENEVA_VERSION);
		L("rem Needs QEMU for Windows (https://qemu.weilnetz.de) on PATH or in \"C:\\Program Files\\qemu\".");
		L("set QEMU=qemu-system-%s.exe", x86 ? "x86_64" : "aarch64");
		L("where %%QEMU%% >nul 2>nul || set QEMU=\"C:\\Program Files\\qemu\\qemu-system-%s.exe\"", x86 ? "x86_64" : "aarch64");
		L("%%QEMU%%%s", cont);
	} else {
		L("#!/bin/sh");
		L("# %s %s (%s) -- written by %s %s", XENEVA_NAME, XENEVA_VERSION, t->name, GETXENEVA_NAME, GETXENEVA_VERSION);
		L("DIR=\"$(cd \"$(dirname \"$0\")\" && pwd)\"");
		if (x86) {
			L("ACCEL=\"-accel tcg,thread=multi -cpu max\"");
			L("[ -r /dev/kvm ] && [ -w /dev/kvm ] && ACCEL=\"-accel kvm -cpu host\"");
		}
		L("AUDIO=none");
		L("if command -v pw-cli >/dev/null 2>&1 && pw-cli info 0 >/dev/null 2>&1; then AUDIO=pipewire");
		L("elif command -v pactl >/dev/null 2>&1 && pactl info >/dev/null 2>&1; then AUDIO=pa; fi");
		L("exec qemu-system-%s%s", x86 ? "x86_64" : "aarch64", cont);
	}

	if (x86) {
		L("  -machine q35 %s -smp 4 -m 2048%s", windows ? "-accel whpx,kernel-irqchip=off -accel tcg,thread=multi -cpu max" : "$ACCEL", cont);
		L("  -drive \"if=pflash,format=raw,readonly=on,file=%sOVMF_CODE.fd\"%s", dir, cont);
		L("  -drive \"if=pflash,format=raw,file=%sOVMF_VARS.fd\"%s", dir, cont);
		L("  -drive \"file=%sesp.img,format=raw,if=none,id=esp\" -device virtio-blk-pci,drive=esp%s", dir, cont);
		L("  -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0%s", cont);
		L("  -vga std%s", cont);
		L("  -audiodev %s,id=snd0 -device intel-hda,id=hda -device hda-duplex,audiodev=snd0%s", windows ? "dsound" : "$AUDIO", cont);
		L("  -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-legacy=on%s", cont);
		if (with_model)
			L("  -drive \"file=%s%s,format=raw,if=none,id=wstore,readonly=on\" -device nvme,serial=XENEVA-WSTORE,drive=wstore%s",
			  dir, GX_MODEL_STORE, cont);
		L("  -serial \"file:%sserial.log\" %s", dir, windows ? "%*" : "\"$@\"");
	} else {
		L("  -machine virt,gic-version=2,highmem=off,acpi=off -cpu cortex-a72 -smp 4 -m 2048M%s", cont);
		L("  -bios \"%sQEMU_EFI.fd\"%s", dir, cont);
		L("  -drive \"file=%sfat.img,format=raw,if=none,id=blk0\" -device virtio-blk-pci,drive=blk0,disable-legacy=on%s", dir, cont);
		L("  -drive \"file=%sdata.img,format=raw,if=none,id=blk1,cache=writethrough\" -device virtio-blk-pci,drive=blk1,disable-legacy=on%s", dir, cont);
		L("  -netdev user,id=net0 -device virtio-net-pci,netdev=net0,disable-legacy=on%s", cont);
		L("  -device virtio-gpu-pci,disable-legacy=on,id=gpu0 -device ramfb%s", cont);
		L("  -device virtio-keyboard-pci -device virtio-tablet-pci%s", cont);
		L("  -device qemu-xhci,id=xhci0 -device usb-kbd -device usb-tablet%s", cont);
		L("  -audiodev %s,id=snd0 -device virtio-sound-pci,audiodev=snd0,disable-legacy=on%s", windows ? "dsound" : "$AUDIO", cont);
		if (with_model)
			L("  -drive \"file=%s%s,format=raw,if=none,id=wstore,readonly=on\" -device nvme,serial=XENEVA-WSTORE,drive=wstore%s",
			  dir, GX_MODEL_STORE, cont);
		/* the kernel expects the virt machine's second PL011 (QEMU adds it for a second -serial) */
		L("  -serial \"file:%sserial.log\" -serial null %s", dir, windows ? "%*" : "\"$@\"");
	}
#undef L
}
