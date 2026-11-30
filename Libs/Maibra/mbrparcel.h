/**
 * mbrparcel.h -- the Maibra parcel container (Docs/Development/Maibra.md §6).
 *
 * A parcel is the byte buffer the kernel moves: a fixed header, a section
 * table, then the section data. The kernel never looks inside; this code
 * builds it on the sending side and checks it on the receiving side. All
 * fields are little-endian (both AArch64 and x86_64 targets are).
 *
 *   MbrParcelHeader | MbrParcelSection[count] | data ...
 *
 * crc32 covers everything after the header, so a parcel that was cut short
 * or damaged on the way (network) is refused before any section is used.
 */
#ifndef __MBR_PARCEL_H__
#define __MBR_PARCEL_H__

#include <stdint.h>

#define MBR_PARCEL_MAGIC        0x4152424Du   /* "MBRA" */
#define MBR_PARCEL_VERSION      1
#define MBR_PARCEL_MAX_SECTIONS 16

#define MBR_SEC_MANIFEST        1   /* MbrManifest                                  */
#define MBR_SEC_WIDGET          2   /* property list                                */
#define MBR_SEC_BLOCK           3   /* element block, one per architecture          */
#define MBR_SEC_STATE           4   /* bytes from MaibraSave                        */
#define MBR_SEC_ASSET           5   /* icons, images                                */
#define MBR_SEC_SIGNATURE       6   /* reserved                                     */

#define MBR_PF_LINK_ONLY        (1u << 0)
#define MBR_PF_MOVE             (1u << 1)

typedef struct {
	uint32_t magic;
	uint16_t version;
	uint16_t flags;                 /* MBR_PF_*                                    */
	uint32_t total_len;             /* header + table + data                       */
	uint16_t section_count;
	uint16_t header_len;            /* sizeof(MbrParcelHeader), for growth         */
	uint32_t crc32;                 /* of bytes [header_len, total_len)            */
	uint32_t reserved;
} MbrParcelHeader;

typedef struct {
	uint16_t type;                  /* MBR_SEC_*                                   */
	uint16_t arch;                  /* BLOCK: MBR_ARCH_*; 0 elsewhere              */
	uint32_t offset;                /* from the start of the parcel                */
	uint32_t length;
	uint32_t reserved;
} MbrParcelSection;

/* MBR_SEC_MANIFEST payload */
typedef struct {
	char origin_app[32];
	char element[32];               /* e.g. "calc.equals"                          */
	uint32_t element_version;
	uint32_t origin_arch;           /* MBR_ARCH_*                                  */
	uint64_t created_ms;
} MbrManifest;

/* builder: add sections, then finish into one malloc'd buffer */
typedef struct {
	uint16_t count;
	uint16_t flags;
	struct {
		uint16_t type, arch;
		const void* data;
		uint32_t len;
	} sec[MBR_PARCEL_MAX_SECTIONS];
} MbrParcelBuilder;

/* a checked view over a received buffer (points into it, owns nothing) */
typedef struct {
	const uint8_t* base;
	uint32_t len;
	const MbrParcelHeader* hdr;
	const MbrParcelSection* sec;
} MbrParcelView;

#ifdef __cplusplus
extern "C" {
#endif

void MbrParcelInit(MbrParcelBuilder* b, uint16_t flags);
/* the data is copied at finish time, it must stay valid until then */
int MbrParcelAdd(MbrParcelBuilder* b, uint16_t type, uint16_t arch, const void* data, uint32_t len);
/* malloc's the parcel (free() it); MBR_E_INVAL if too big or empty */
int MbrParcelFinish(MbrParcelBuilder* b, void** out, uint32_t* out_len);

/* checks magic, version, sizes, every section's bounds and the CRC */
int MbrParcelOpen(MbrParcelView* v, const void* buf, uint32_t len);
/* first section of type (and arch, unless arch is 0); MBR_E_NOENT if absent */
int MbrParcelFind(const MbrParcelView* v, uint16_t type, uint16_t arch, const void** data, uint32_t* len);

uint32_t MbrCrc32(uint32_t crc, const void* data, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif
