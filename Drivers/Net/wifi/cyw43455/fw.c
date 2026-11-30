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

#include "cyw43455.h"
#include <Fs/vfs.h>
#include <Mm/kmalloc.h>
#ifdef __TARGET_BOARD_RPI3__
#include <Board/RPI3bp/rpi3bp.h>
#else
#include <Board/Rpi5/rpi5.h>
#endif
#include <dtb.h>
#include <string.h>

/*
 * Milestone 3: firmware files, the NVRAM image, the download
 * (brcmfmac firmware.c brcmf_fw_nvram_strip; sdio.c
 * brcmf_sdio_download_firmware / _code_file / _nvram)
 */

/* ------------------------------------------------------------------
 * Files
 * ------------------------------------------------------------------ */

#define CYW_READ_SLACK (64 * 1024)	/* block reads store whole clusters */

int cyw_load_file(const char* path, CywBlob* out) {
	out->data = 0;
	out->len = 0;
	AuVFSNode* fsys = AuVFSFind((char*)path);
	AuVFSNode* file = AuVFSOpen((char*)path);
	if (!fsys || !file) {
		CYW_LOG("[cyw43455]: %s not found \r\n", path);
		return SDIO_ERR_NODEV;
	}
	uint32_t size = (uint32_t)file->size;
	if (size == 0 || size > 2 * 1024 * 1024) {
		CYW_LOG("[cyw43455]: %s has a bad size (%d) \r\n", path, (uint64_t)size);
		AuVFSNodeClose(fsys, file);
		return SDIO_ERR_INVAL;
	}
	uint32_t room = ((size + 4095) & ~4095u) + CYW_READ_SLACK;
	uint8_t* buf = (uint8_t*)kmalloc(room);
	if (!buf) {
		AuVFSNodeClose(fsys, file);
		return SDIO_ERR_INVAL;
	}
	uint32_t got = 0;
	while (file->eof != 1 && got + CYW_READ_SLACK <= room) {
		size_t n = AuVFSNodeReadBlock(fsys, file, (uint64_t*)(buf + got));
		if (n == 0)
			break;
		got += (uint32_t)n;
	}
	AuVFSNodeClose(fsys, file);
	if (got < size) {
		CYW_LOG("[cyw43455]: short read of %s (%d of %d) \r\n", path, (uint64_t)got, (uint64_t)size);
		kfree(buf);
		return SDIO_ERR_IO;
	}
	out->data = buf;
	out->len = size;
	CYW_LOG("[cyw43455]: %s loaded, %d bytes \r\n", path, (uint64_t)size);
	return SDIO_OK;
}

void cyw_free_blob(CywBlob* b) {
	if (b->data)
		kfree(b->data);
	b->data = 0;
	b->len = 0;
}

/* ------------------------------------------------------------------
 * MAC address
 * ------------------------------------------------------------------ */

/*
 * cyw_board_mac -- the WLAN MAC the Pi firmware put in the device tree
 * (wifi@1 local-mac-address, as Linux takes it), else a locally
 * administered one made from the board serial. The NVRAM file's macaddr
 * is the same on every Pi
 */
void cyw_board_mac(uint8_t mac[6]) {
	uint32_t* node = AuDeviceTreeGetNode("wifi@1");
	uint32_t* prop = node ? AuDeviceTreeFindProperty(node, "local-mac-address") : 0;
	if (prop && AuDTBSwap32(prop[0]) >= 6) {
		const uint8_t* p = (const uint8_t*)&prop[2];
		int nonzero = 0;
		for (int i = 0; i < 6; i++) {
			mac[i] = p[i];
			nonzero |= p[i];
		}
		if (nonzero && !(mac[0] & 1)) {
			CYW_LOG("[cyw43455]: MAC from the device tree \r\n");
			return;
		}
	}
	uint64_t serial = AuRPIGetBoardSerial();
	mac[0] = 0x02;
	mac[1] = 0x58;
	mac[2] = (uint8_t)(serial >> 24);
	mac[3] = (uint8_t)(serial >> 16);
	mac[4] = (uint8_t)(serial >> 8);
	mac[5] = (uint8_t)serial;
	CYW_LOG("[cyw43455]: no MAC in the device tree, using one from the board serial \r\n");
}

/* ------------------------------------------------------------------
 * NVRAM: "key=value" lines to NUL separated pairs, length token at the
 * end (brcmf_fw_nvram_strip)
 * ------------------------------------------------------------------ */

static int nv_char(char c) {
	return c != '#' && c >= 0x20 && c < 0x7F;
}

static void hex2(char* out, uint8_t v) {
	static const char hex[] = "0123456789abcdef";
	out[0] = hex[v >> 4];
	out[1] = hex[v & 15];
}

/* returns the image length, 0 on failure; out must hold len + 64 */
static uint32_t cyw_nvram_image(const uint8_t* in, uint32_t len, const uint8_t mac[6], uint8_t* out) {
	uint32_t n = 0, pos = 0;
	int have_boardrev = 0;
	while (pos < len) {
		/* skip blank space, stop at a comment or line end */
		while (pos < len && (in[pos] == ' ' || in[pos] == '\t' || in[pos] == '\r' || in[pos] == 0))
			pos++;
		if (pos >= len)
			break;
		if (!nv_char((char)in[pos])) {
			while (pos < len && in[pos] != '\n')
				pos++;
			pos++;
			continue;
		}
		uint32_t key = pos;
		while (pos < len && nv_char((char)in[pos]) && in[pos] != '=' && in[pos] != ' ')
			pos++;
		if (pos >= len || in[pos] != '=') {
			while (pos < len && in[pos] != '\n')
				pos++;
			pos++;
			continue;
		}
		uint32_t keylen = pos - key;
		pos++;
		while (pos < len && nv_char((char)in[pos]))
			pos++;
		uint32_t end = pos;
		int skip = (keylen == 4 && !memcmp(in + key, "RAW1", 4)) ||
				   (keylen == 7 && !memcmp(in + key, "macaddr", 7));
		if (keylen == 8 && !memcmp(in + key, "boardrev", 8))
			have_boardrev = 1;
		if (!skip) {
			memcpy(out + n, in + key, end - key);
			n += end - key;
			out[n++] = 0;
		}
		while (pos < len && in[pos] != '\n')
			pos++;
		pos++;
	}
	if (!n)
		return 0;
	if (!have_boardrev) {
		memcpy(out + n, "boardrev=0xff", 13);
		n += 13;
		out[n++] = 0;
	}
	/* macaddr=xx:xx:xx:xx:xx:xx */
	memcpy(out + n, "macaddr=", 8);
	n += 8;
	for (int i = 0; i < 6; i++) {
		hex2((char*)out + n, mac[i]);
		n += 2;
		if (i < 5)
			out[n++] = ':';
	}
	out[n++] = 0;
	/* final NUL, round to words, then the length token */
	uint32_t padded = (n + 1 + 3) & ~3u;
	while (n < padded)
		out[n++] = 0;
	uint32_t token = padded / 4;
	token = (~token << 16) | (token & 0xFFFF);
	cyw_put_le32(out + n, token);
	return n + 4;
}

/* ------------------------------------------------------------------
 * Download
 * ------------------------------------------------------------------ */

static int cyw_verify(Cyw43455* dev, uint32_t addr, const uint8_t* want, uint32_t len) {
	uint8_t tmp[256];
	while (len) {
		uint32_t n = len < sizeof(tmp) ? len : sizeof(tmp);
		int r = cyw_bp_rw(dev, 0, addr, tmp, n);
		if (r)
			return r;
		if (memcmp(tmp, want, n)) {
			CYW_LOG("[cyw43455]: RAM verify failed near %x \r\n", (uint64_t)addr);
			return SDIO_ERR_IO;
		}
		addr += n;
		want += n;
		len -= n;
	}
	return SDIO_OK;
}

/*
 * cyw_download -- ARM halted (set_passive ran), ALP clock: firmware at the
 * RAM base, NVRAM at the top of RAM, reset vector to address 0, ARM out
 * of reset. Then the clock request is dropped, as Linux does
 */
int cyw_download(Cyw43455* dev) {
	if (!dev->fw.data || dev->fw.len < 4 || !dev->nvram_text.data)
		return SDIO_ERR_INVAL;
	if (dev->fw.len > dev->ramsize) {
		CYW_LOG("[cyw43455]: firmware (%d bytes) larger than RAM \r\n", (uint64_t)dev->fw.len);
		return SDIO_ERR_INVAL;
	}
	uint8_t* nv = (uint8_t*)kmalloc(dev->nvram_text.len + 64);
	if (!nv)
		return SDIO_ERR_INVAL;
	uint32_t nvlen = cyw_nvram_image(dev->nvram_text.data, dev->nvram_text.len, dev->mac, nv);
	if (!nvlen) {
		CYW_LOG("[cyw43455]: NVRAM file has no settings \r\n");
		kfree(nv);
		return SDIO_ERR_INVAL;
	}

	int r = cyw_clk_request(dev, 1);
	uint32_t rstvec = cyw_le32(dev->fw.data);
	uint64_t t0 = cyw_now_ms();
	if (!r)
		r = cyw_bp_rw(dev, 1, dev->rambase, dev->fw.data, dev->fw.len);
	uint64_t t1 = cyw_now_ms();
	/* spot checks: the start and end of the image */
	if (!r)
		r = cyw_verify(dev, dev->rambase, dev->fw.data, 1024);
	if (!r)
		r = cyw_verify(dev, dev->rambase + dev->fw.len - 1024, dev->fw.data + dev->fw.len - 1024, 1024);
	if (r) {
		CYW_LOG("[cyw43455]: firmware download failed (%d) \r\n", (int64_t)r);
		kfree(nv);
		return r;
	}
	CYW_LOG("[cyw43455]: firmware written: %d bytes at %x in %d ms \r\n", (uint64_t)dev->fw.len,
		(uint64_t)dev->rambase, (uint64_t)(t1 - t0));

	uint32_t nvaddr = dev->rambase + dev->ramsize - nvlen;
	r = cyw_bp_rw(dev, 1, nvaddr, nv, nvlen);
	if (!r)
		r = cyw_verify(dev, nvaddr, nv, nvlen);
	kfree(nv);
	if (r) {
		CYW_LOG("[cyw43455]: NVRAM download failed (%d) \r\n", (int64_t)r);
		return r;
	}
	CYW_LOG("[cyw43455]: NVRAM written: %d bytes at %x, reset vector %x \r\n", (uint64_t)nvlen, (uint64_t)nvaddr,
		(uint64_t)rstvec);

	r = cyw_chip_set_active(dev, rstvec);
	cyw_clk_release(dev);
	if (r)
		CYW_LOG("[cyw43455]: ARM did not leave reset (%d) \r\n", (int64_t)r);
	return r;
}
