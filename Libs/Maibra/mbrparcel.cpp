/**
 * mbrparcel.cpp -- build and check Maibra parcels. See mbrparcel.h.
 */
#include "mbrparcel.h"
#include <aumaibra.h>
#include <stdlib.h>
#include <string.h>

static uint32_t g_crc_table[256];
static int g_crc_ready;

static void crc_init(void) {
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i;
		for (int k = 0; k < 8; k++)
			c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
		g_crc_table[i] = c;
	}
	g_crc_ready = 1;
}

extern "C" uint32_t MbrCrc32(uint32_t crc, const void* data, uint32_t len) {
	if (!g_crc_ready)
		crc_init();
	const uint8_t* p = (const uint8_t*)data;
	crc = ~crc;
	while (len--)
		crc = g_crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return ~crc;
}

extern "C" void MbrParcelInit(MbrParcelBuilder* b, uint16_t flags) {
	memset(b, 0, sizeof(*b));
	b->flags = flags;
}

extern "C" int MbrParcelAdd(MbrParcelBuilder* b, uint16_t type, uint16_t arch, const void* data, uint32_t len) {
	if (b->count >= MBR_PARCEL_MAX_SECTIONS || (len && !data))
		return MBR_E_INVAL;
	b->sec[b->count].type = type;
	b->sec[b->count].arch = arch;
	b->sec[b->count].data = data;
	b->sec[b->count].len = len;
	b->count++;
	return MBR_OK;
}

extern "C" int MbrParcelFinish(MbrParcelBuilder* b, void** out, uint32_t* out_len) {
	*out = NULL;
	*out_len = 0;
	uint64_t total = sizeof(MbrParcelHeader) + (uint64_t)b->count * sizeof(MbrParcelSection);
	for (int i = 0; i < b->count; i++)
		total += (b->sec[i].len + 7u) & ~7u;           /* 8-byte aligned sections */
	if (!b->count || total > MBR_MAX_XFER_BYTES)
		return MBR_E_INVAL;
	uint8_t* buf = (uint8_t*)malloc((size_t)total);
	if (!buf)
		return MBR_E_NOMEM;
	memset(buf, 0, (size_t)total);
	MbrParcelHeader* h = (MbrParcelHeader*)buf;
	MbrParcelSection* s = (MbrParcelSection*)(buf + sizeof(MbrParcelHeader));
	uint32_t off = sizeof(MbrParcelHeader) + b->count * sizeof(MbrParcelSection);
	for (int i = 0; i < b->count; i++) {
		s[i].type = b->sec[i].type;
		s[i].arch = b->sec[i].arch;
		s[i].offset = off;
		s[i].length = b->sec[i].len;
		if (b->sec[i].len)
			memcpy(buf + off, (void*)b->sec[i].data, b->sec[i].len);
		off += (b->sec[i].len + 7u) & ~7u;
	}
	h->magic = MBR_PARCEL_MAGIC;
	h->version = MBR_PARCEL_VERSION;
	h->flags = b->flags;
	h->total_len = (uint32_t)total;
	h->section_count = b->count;
	h->header_len = sizeof(MbrParcelHeader);
	h->crc32 = MbrCrc32(0, buf + sizeof(MbrParcelHeader), (uint32_t)total - sizeof(MbrParcelHeader));
	*out = buf;
	*out_len = (uint32_t)total;
	return MBR_OK;
}

extern "C" int MbrParcelOpen(MbrParcelView* v, const void* buf, uint32_t len) {
	memset(v, 0, sizeof(*v));
	if (!buf || len < sizeof(MbrParcelHeader))
		return MBR_E_INVAL;
	const MbrParcelHeader* h = (const MbrParcelHeader*)buf;
	if (h->magic != MBR_PARCEL_MAGIC || h->version != MBR_PARCEL_VERSION)
		return MBR_E_INVAL;
	if (h->header_len < sizeof(MbrParcelHeader) || h->header_len > len || h->total_len != len)
		return MBR_E_INVAL;
	if (h->section_count == 0 || h->section_count > MBR_PARCEL_MAX_SECTIONS)
		return MBR_E_INVAL;
	uint64_t table_end = (uint64_t)h->header_len + (uint64_t)h->section_count * sizeof(MbrParcelSection);
	if (table_end > len)
		return MBR_E_INVAL;
	if (MbrCrc32(0, (const uint8_t*)buf + h->header_len, len - h->header_len) != h->crc32)
		return MBR_E_INVAL;
	const MbrParcelSection* s = (const MbrParcelSection*)((const uint8_t*)buf + h->header_len);
	for (int i = 0; i < h->section_count; i++) {
		if (s[i].offset < table_end || (uint64_t)s[i].offset + s[i].length > len)
			return MBR_E_INVAL;
	}
	v->base = (const uint8_t*)buf;
	v->len = len;
	v->hdr = h;
	v->sec = s;
	return MBR_OK;
}

extern "C" int MbrParcelFind(const MbrParcelView* v, uint16_t type, uint16_t arch, const void** data, uint32_t* len) {
	if (!v->hdr)
		return MBR_E_INVAL;
	for (int i = 0; i < v->hdr->section_count; i++) {
		if (v->sec[i].type != type || (arch && v->sec[i].arch != arch))
			continue;
		*data = v->base + v->sec[i].offset;
		*len = v->sec[i].length;
		return MBR_OK;
	}
	return MBR_E_NOENT;
}
