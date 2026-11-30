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
#include <string.h>

/*
 * BCDC dongle commands over the SDPCM control channel (brcmfmac bcdc.c,
 * fwil.c). A command is a 16 byte header { cmd, len, flags, status }
 * plus its buffer; the dongle answers with the same header (request id
 * in flags 31:16, BCDC_DCMD_ERROR and a status on failure) and, for a
 * get, the data. Iovars are WLC_GET_VAR / WLC_SET_VAR with "name\0" and
 * the value in the buffer.
 */

#define DCMD_HDR 16
#define DCMD_TIMEOUT_MS 2500

static uint8_t msg[DCMD_HDR + CYW_DCMD_MAXLEN] __attribute__((aligned(8)));
static uint8_t iov[CYW_DCMD_MAXLEN] __attribute__((aligned(8)));

/*
 * cyw_dcmd -- send one command and wait for its answer. Returns a bus
 * error (< 0) or 0; *fwerr gets the firmware's status (0 = success)
 */
int cyw_dcmd(Cyw43455* dev, uint32_t cmd, void* buf, uint32_t len, int set, int32_t* fwerr) {
	*fwerr = 0;
	if (len > CYW_DCMD_MAXLEN)
		return SDIO_ERR_INVAL;
	uint16_t id = ++dev->reqid;
	memset(msg, 0, DCMD_HDR);
	cyw_put_le32(msg, cmd);
	cyw_put_le32(msg + 4, len);
	cyw_put_le32(msg + 8, ((uint32_t)id << BCDC_DCMD_ID_SHIFT) | (set ? BCDC_DCMD_SET : 0));
	if (buf && len)
		memcpy(msg + DCMD_HDR, buf, len);
	uint32_t txlen = DCMD_HDR + len;
	if (txlen > CYW_TX_IOCTL_MAX)
		txlen = CYW_TX_IOCTL_MAX;

	dev->ctl_ready = 0;
	int r = cyw_send_ctrl(dev, msg, txlen);
	if (r)
		return r;

	uint64_t start = cyw_now_ms();
	uint8_t* resp = cyw_ctl_buffer();
	for (;;) {
		cyw_poll(dev);
		if (dev->ctl_ready) {
			dev->ctl_ready = 0;
			if (dev->ctl_len >= DCMD_HDR) {
				uint32_t flags = cyw_le32(resp + 8);
				if ((uint16_t)(flags >> BCDC_DCMD_ID_SHIFT) == id) {
					if (flags & BCDC_DCMD_ERROR)
						*fwerr = (int32_t)cyw_le32(resp + 12);
					if (!set && buf && len) {
						uint32_t n = dev->ctl_len - DCMD_HDR;
						memcpy(buf, resp + DCMD_HDR, n < len ? n : len);
					}
					return SDIO_OK;
				}
			}
			/* an answer to an older request: keep waiting */
		}
		uint64_t now = cyw_now_ms();
		if (now - start > DCMD_TIMEOUT_MS) {
			CYW_LOG("[cyw43455]: command %d timed out (request %d) \r\n", (uint64_t)cmd, (uint64_t)id);
			return SDIO_ERR_TIMEOUT;
		}
		/* answers usually come within a millisecond: spin first */
		if (now - start > 20)
			cyw_sleep_ms(1);
	}
}

static int iovar(Cyw43455* dev, const char* name, void* data, uint32_t len, int set) {
	uint32_t nlen = (uint32_t)strlen(name) + 1;
	if (nlen + len > sizeof(iov))
		return SDIO_ERR_INVAL;
	memcpy(iov, name, nlen);
	if (len)
		memcpy(iov + nlen, data, len);
	int32_t fwerr = 0;
	int r = cyw_dcmd(dev, set ? BRCMF_C_SET_VAR : BRCMF_C_GET_VAR, iov, nlen + len, set, &fwerr);
	if (r)
		return r;
	if (fwerr) {
		CYW_LOG("[cyw43455]: iovar %s %s: firmware error %d \r\n", set ? "set" : "get", name, (int64_t)fwerr);
		return SDIO_ERR_IO;
	}
	if (!set && len)
		memcpy(data, iov, len);
	return SDIO_OK;
}

int cyw_iovar_get(Cyw43455* dev, const char* name, void* data, uint32_t len) {
	return iovar(dev, name, data, len, 0);
}

int cyw_iovar_set(Cyw43455* dev, const char* name, const void* data, uint32_t len) {
	return iovar(dev, name, (void*)data, len, 1);
}

int cyw_iovar_set_int(Cyw43455* dev, const char* name, uint32_t value) {
	uint8_t v[4];
	cyw_put_le32(v, value);
	return cyw_iovar_set(dev, name, v, 4);
}

int cyw_iovar_get_int(Cyw43455* dev, const char* name, uint32_t* value) {
	uint8_t v[4] = { 0, 0, 0, 0 };
	int r = cyw_iovar_get(dev, name, v, 4);
	if (!r)
		*value = cyw_le32(v);
	return r;
}

int cyw_cmd_set_int(Cyw43455* dev, uint32_t cmd, uint32_t value) {
	uint8_t v[4];
	cyw_put_le32(v, value);
	int32_t fwerr = 0;
	int r = cyw_dcmd(dev, cmd, v, 4, 1, &fwerr);
	if (r)
		return r;
	if (fwerr) {
		CYW_LOG("[cyw43455]: command %d: firmware error %d \r\n", (uint64_t)cmd, (int64_t)fwerr);
		return SDIO_ERR_IO;
	}
	return SDIO_OK;
}
