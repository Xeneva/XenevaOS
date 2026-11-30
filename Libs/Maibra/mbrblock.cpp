/**
 * mbrblock.cpp -- element block loader. See mbrblock.h.
 */
#include "mbrblock.h"
#include "maibra.h"
#include <string.h>
#include <sys/mman.h>
#include <_xeneva.h>

#define BLOG(...) _KePrint("[maibra-block] " __VA_ARGS__)

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t* p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64(const uint8_t* p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

#define PE_MACHINE_ARM64   0xAA64
#define PE_OPT_MAGIC64     0x20B
#define SCN_MEM_EXECUTE    0x20000000u
#define SCN_MEM_WRITE      0x80000000u
#define REL_ABSOLUTE       0
#define REL_DIR64          10
#define MBR_BLOCK_MAX      (2 * 1024 * 1024)

extern "C" int MbrBlockLoad(const uint8_t* img, uint32_t len, const MaibraHost* host, MbrBlock* out) {
	memset(out, 0, sizeof(*out));
	if (!img || len < 0x200 || img[0] != 'M' || img[1] != 'Z') {
		BLOG("block refused: not a PE image\r\n");
		return MBR_E_INVAL;
	}
	uint32_t nt = rd32(img + 0x3C);
	if (nt > len - 24 - 240 || rd32(img + nt) != 0x00004550) {
		BLOG("block refused: bad NT header\r\n");
		return MBR_E_INVAL;
	}
	const uint8_t* coff = img + nt + 4;
	const uint8_t* opt = coff + 20;
	uint16_t machine = rd16(coff);
	uint16_t nsec = rd16(coff + 2);
	uint16_t optsz = rd16(coff + 16);
	if (machine != PE_MACHINE_ARM64 || rd16(opt) != PE_OPT_MAGIC64 || optsz < 160) {
		BLOG("block refused: not an ARM64 PE32+ image\r\n");
		return MBR_E_INVAL;
	}
	uint32_t entry = rd32(opt + 16);
	uint64_t image_base = rd64(opt + 24);
	uint32_t sect_align = rd32(opt + 32);
	uint32_t size_image = rd32(opt + 56);
	uint32_t size_hdrs = rd32(opt + 60);
	uint32_t ndirs = rd32(opt + 108);
	uint32_t imp_rva = ndirs > 1 ? rd32(opt + 112 + 8) : 0;
	uint32_t imp_sz = ndirs > 1 ? rd32(opt + 112 + 12) : 0;
	uint32_t rel_rva = ndirs > 5 ? rd32(opt + 112 + 40) : 0;
	uint32_t rel_sz = ndirs > 5 ? rd32(opt + 112 + 44) : 0;
	const uint8_t* sec = opt + optsz;
	if (imp_rva && imp_sz) {
		BLOG("block refused: it has imports (a block must not link against anything)\r\n");
		return MBR_E_INVAL;
	}
	if (!size_image || size_image > MBR_BLOCK_MAX || size_hdrs > len || entry >= size_image ||
		(uint64_t)(sec - img) + (uint64_t)nsec * 40 > len) {
		BLOG("block refused: inconsistent sizes\r\n");
		return MBR_E_INVAL;
	}
	size_t map_sz = (size_image + 0xFFF) & ~(size_t)0xFFF;
	uint8_t* mem = (uint8_t*)_KeMemMap(NULL, map_sz, 0, 0, -1, 0);
	if (!mem || mem == (uint8_t*)-1) {
		BLOG("block refused: no memory\r\n");
		return MBR_E_INVAL;
	}
	memset(mem, 0, map_sz);
	memcpy(mem, (void*)img, size_hdrs);
	for (int i = 0; i < nsec; i++) {
		const uint8_t* s = sec + i * 40;
		uint32_t vsz = rd32(s + 8), va = rd32(s + 12), rsz = rd32(s + 16), rptr = rd32(s + 20);
		uint32_t n = rsz < vsz ? rsz : vsz;
		if (!vsz)
			vsz = rsz, n = rsz;
		if ((uint64_t)va + vsz > size_image || (uint64_t)rptr + n > len) {
			BLOG("block refused: section %d out of bounds\r\n", i);
			return MBR_E_INVAL;
		}
		memcpy(mem + va, (void*)(img + rptr), n);
	}
	/* base relocations: only DIR64 (data pointers); code is PC-relative */
	int64_t delta = (int64_t)((uint64_t)mem - image_base);
	if (delta && rel_rva && rel_sz) {
		if ((uint64_t)rel_rva + rel_sz > size_image) {
			BLOG("block refused: relocation table out of bounds\r\n");
			return MBR_E_INVAL;
		}
		uint32_t off = 0;
		while (off + 8 <= rel_sz) {
			uint32_t page = rd32(mem + rel_rva + off);
			uint32_t bsz = rd32(mem + rel_rva + off + 4);
			if (bsz < 8 || off + bsz > rel_sz)
				break;
			for (uint32_t k = 8; k + 2 <= bsz; k += 2) {
				uint16_t e = rd16(mem + rel_rva + off + k);
				uint16_t type = e >> 12;
				uint32_t at = page + (e & 0xFFF);
				if (type == REL_ABSOLUTE)
					continue;
				if (type != REL_DIR64 || (uint64_t)at + 8 > size_image) {
					BLOG("block refused: relocation type %d at %x\r\n", type, at);
					return MBR_E_INVAL;
				}
				*(uint64_t*)(mem + at) += (uint64_t)delta;
			}
			off += bsz;
		}
	} else if (delta && !rel_rva) {
		BLOG("block refused: not relocatable\r\n");
		return MBR_E_INVAL;
	}
	/* W^X: code read-execute, everything else no-execute */
	if (sect_align >= 0x1000) {
		_KeMemMapDirty(mem, (size_hdrs + 0xFFF) & ~0xFFFu, 0, PROTECTION_FLAG_READONLY | PROTECTION_FLAG_NO_EXEC);
		for (int i = 0; i < nsec; i++) {
			const uint8_t* s = sec + i * 40;
			uint32_t vsz = rd32(s + 8), va = rd32(s + 12), ch = rd32(s + 36);
			if (!vsz)
				continue;
			int prot = (ch & SCN_MEM_EXECUTE) ? PROTECTION_FLAG_READONLY
					 : (ch & SCN_MEM_WRITE)	  ? PROTECTION_FLAG_NO_EXEC
											  : (PROTECTION_FLAG_READONLY | PROTECTION_FLAG_NO_EXEC);
			_KeMemMapDirty(mem + va, (vsz + 0xFFF) & ~0xFFFu, 0, prot);
		}
	}
	MaibraCodePointerFn fn = (MaibraCodePointerFn)(mem + entry);
	const MaibraElement* el = fn(host);
	if (!el || el->abi != MAIBRA_ABI_VERSION || el->size < MAIBRA_EL_SIZE_V1) {
		BLOG("block refused by its own entry point (abi)\r\n");
		_KeMemUnmap(mem, map_sz);
		return MBR_E_INVAL;
	}
	out->image = mem;
	out->size = map_sz;
	out->el = el;
	out->flags = el->size >= sizeof(MaibraElement) ? el->flags : 0;
	return MBR_OK;
}

extern "C" void MbrBlockUnload(MbrBlock* b) {
	if (b && b->image)
		_KeMemUnmap(b->image, b->size);
	if (b)
		memset(b, 0, sizeof(*b));
}
