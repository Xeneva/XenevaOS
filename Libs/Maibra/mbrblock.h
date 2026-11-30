/**
 * mbrblock.h -- load a Maibra element block (a PE DLL with no imports) into
 * this process: map it, copy the sections, apply its DIR64 relocations,
 * make code read-execute and the rest no-execute, call MaibraCodePointer.
 * Used by the app MaibraCapsule (Libs/Chitralekha/maibra) and by the
 * compositor, which hosts elements on the desktop (Process/DeodhaiXR).
 */
#ifndef __MBR_BLOCK_H__
#define __MBR_BLOCK_H__

#include <stdint.h>
#include <stddef.h>
#include "maibra_block.h"

typedef struct {
	uint8_t* image;                 /* the mapped copy, MbrBlockUnload frees it */
	size_t size;
	const MaibraElement* el;
	uint32_t flags;                 /* MAIBRA_EL_*, 0 for blocks older than the field */
} MbrBlock;

#ifdef __cplusplus
extern "C" {
#endif

/* each call is a separate copy: its own .data/.bss (one per placed element) */
int MbrBlockLoad(const uint8_t* img, uint32_t len, const MaibraHost* host, MbrBlock* out);
void MbrBlockUnload(MbrBlock* b);

#ifdef __cplusplus
}
#endif

#endif
