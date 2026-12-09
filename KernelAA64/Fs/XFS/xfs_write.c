/**
* BSD 2-Clause License
*
* Copyright (c) 2022 - 2026, Manas Kamal Choudhury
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

/**
 * xfs_write.c -- first allocation/namespace write milestone.
 *
 * Scope: allocate one inode from AG0's inobt and one block from AG0's AGFL,
 * create an empty regular file in a shortform parent, and leave a one-block
 * written extent so XfsWrite can extend the file within that extent.  This is
 * deliberately synchronous and not yet transaction-logged; it never touches
 * the log.  Block/inode freeing and block-directory mutation remain future
 * work.
 */

#include <Fs/XFS/xfs.h>
#include <Mm/pmmngr.h>
#include <string.h>
#include <Drivers/uart.h>

#define XFS_AGFL_NULL 0xFFFFFFFFU

static void xfs_crc_set(uint8_t* p, uint32_t off, uint32_t len) {
	xfs_put_le32(p + off, 0);
	xfs_put_le32(p + off, ~XfsCrc32c(XfsCrc32cSeed(), p, len));
}

static int xfs_write_sectors(XfsMount* mp, uint64_t lba, uint32_t count,
							 void* data) {
	if (!mp || !mp->vdisk || !mp->vdisk->online || !data || !count ||
		(mp->vdisk->blockSize && mp->vdisk->blockSize != XFS_SECTOR_SIZE))
		return XFS_EIO;
	size_t got = AuVDiskWrite(mp->vdisk, lba, count, (uint64_t*)data);
	return got == (size_t)count * 512U ? XFS_OK : XFS_EIO;
}

static int xfs_update_sb_counters(XfsMount* mp, int used_inode,
								  int used_block) {
	uint64_t ag0 = xfs_agb_to_fsb(mp, 0, 0);
	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* page = (uint8_t*)P2V(phys);
	if (XfsReadSectors(mp, 0, 1, page) != XFS_OK) {
		AuPmmngrReleasePage(phys);
		return XFS_EIO;
	}
	uint8_t old_sb[XFS_SECTOR_SIZE];
	memcpy(old_sb, page, sizeof(old_sb));
	uint64_t v;
	if (used_inode) {
		v = xfs_be64(page + 136);
		if (v)
			xfs_put_be64(page + 136, v - 1);
	}
	if (used_block) {
		v = xfs_be64(page + 144);
		if (v)
			xfs_put_be64(page + 144, v - 1);
	}
	xfs_crc_set(page, 224, 512);
	int rc = xfs_write_sectors(mp, 0, 1, page);
	if (rc != XFS_OK) {
		memcpy(page, old_sb, sizeof(old_sb));
		if (xfs_write_sectors(mp, 0, 1, page) != XFS_OK)
			rc = XFS_ESTATE;
	}
	XfsBufInvalidate(mp, ag0);
	AuPmmngrReleasePage(phys);
	return rc;
}

static int xfs_agfl_candidate_valid(XfsMount* mp, const uint8_t* headers,
									 uint32_t bno) {
	const struct xfs_agf* agf = (const struct xfs_agf*)(headers + 512);
	const struct xfs_agi* agi = (const struct xfs_agi*)(headers + 1024);
	return bno != XFS_AGFL_NULL && bno < xfs_be32(&agf->agf_length) &&
		xfs_data_fsb_writable(mp, xfs_agb_to_fsb(mp, 0, bno), 1) &&
		bno != xfs_be32(&agf->agf_bno_root) &&
		bno != xfs_be32(&agf->agf_cnt_root) &&
		bno != xfs_be32(&agf->agf_rmap_root) &&
		bno != xfs_be32(&agf->agf_refcount_root) &&
		bno != xfs_be32(&agi->agi_root) &&
		bno != xfs_be32(&agi->agi_free_root);
}

static int xfs_agfl_ring_valid(uint32_t first, uint32_t last,
								uint32_t count, uint32_t entries) {
	return first < entries && last < entries && count <= entries &&
		(!count || last == (first + count - 1U) % entries);
}

/* Allocate the first free block in AG0's AGFL. */
static int xfs_alloc_agfl_block(XfsMount* mp, uint32_t* out_agbno) {
	uint64_t ag0 = xfs_agb_to_fsb(mp, 0, 0);
	XfsBuffer* b = XfsBufRead(mp, ag0);
	if (!b)
		return XFS_EIO;
	uint8_t* p = b->data;
	struct xfs_agf* agf = (struct xfs_agf*)(p + 512);
	struct xfs_agfl* agfl = (struct xfs_agfl*)(p + 1536);
	uint32_t flfirst = xfs_be32(&agf->agf_flfirst);
	uint32_t flcount = xfs_be32(&agf->agf_flcount);
	uint32_t agfl_entries = (mp->sector_size - 36U) / 4U;

	uint32_t fllast = xfs_be32(&agf->agf_fllast);
	if (!xfs_agfl_ring_valid(flfirst, fllast, flcount, agfl_entries)) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	if (!flcount) {
		XfsBufRelease(mp, b);
		return XFS_ENOSPC;
	}
	uint32_t bno = xfs_be32(&agfl->agfl_bno[flfirst]);
	if (!xfs_agfl_candidate_valid(mp, p, bno)) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	for (uint32_t i = 1; i < flcount; i++) {
		if (xfs_be32(&agfl->agfl_bno[(flfirst + i) % agfl_entries]) == bno) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
	}

	uint64_t work_phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (work_phys == PMM_INVALID_PHYS) {
		XfsBufRelease(mp, b);
		return XFS_ENOMEM;
	}
	uint8_t* work = (uint8_t*)P2V(work_phys);
	memcpy(work, p, XFS_BLOCK_SIZE);
	p = work;
	agf = (struct xfs_agf*)(p + 512);
	agfl = (struct xfs_agfl*)(p + 1536);
	xfs_put_be32(&agfl->agfl_bno[flfirst], XFS_AGFL_NULL);
	xfs_put_be32(&agf->agf_flfirst, (flfirst + 1U) % agfl_entries);
	xfs_put_be32(&agf->agf_flcount, flcount - 1U);
	/* Popping the last item leaves first at the next insertion slot. */
	/* AGFL entries are free-space reserves, not counted in agf_freeblks. */
	xfs_crc_set(p + 1536, 32, 512);
	xfs_crc_set(p + 512, 216, 512);
	int rc = xfs_write_sectors(mp, ag0 * 8ULL, 8, p);
	if (rc != XFS_OK) {
		memcpy(p, b->data, XFS_BLOCK_SIZE);
		if (xfs_write_sectors(mp, ag0 * 8ULL, 8, p) != XFS_OK)
			rc = XFS_ESTATE;
	}
	XfsBufInvalidate(mp, ag0);
	AuPmmngrReleasePage(work_phys);
	XfsBufRelease(mp, b);
	if (rc != XFS_OK)
		return rc;
	*out_agbno = bno;
	return XFS_OK;
}

/* Read AG0's inobt root geometry. */
static int xfs_inobt_root(XfsMount* mp, uint64_t* fsb, uint32_t* level,
						  uint32_t* aglen) {
	uint64_t ag0 = xfs_agb_to_fsb(mp, 0, 0);
	XfsBuffer* hdr = XfsBufRead(mp, ag0);
	if (!hdr)
		return XFS_EIO;
	uint8_t* hp = hdr->data;
	struct xfs_agi* agi = (struct xfs_agi*)(hp + 1024);
	uint32_t len = xfs_ag_length(mp, 0);
	uint32_t agbno = xfs_be32(&agi->agi_root);
	uint32_t lv = xfs_be32(&agi->agi_level);
	int rc = XFS_OK;
	if (!len || agbno >= len || lv == 0 || lv > 5) {
		rc = XFS_EIO;
	} else {
		*fsb = xfs_agb_to_fsb(mp, 0, agbno);
		*level = lv - 1;
		*aglen = len;
	}
	XfsBufRelease(mp, hdr);
	return rc;
}

static int xfs_agi_freecount_delta(XfsMount* mp, int delta) {
	uint64_t ag0 = xfs_agb_to_fsb(mp, 0, 0);
	XfsBuffer* hb = XfsBufRead(mp, ag0);
	if (!hb)
		return XFS_EIO;
	/* Mutate a private sector; readers holding the cached block keep a
	 * consistent old image until the invalidation below. */
	uint8_t agi_buf[512];
	memcpy(agi_buf, hb->data + 1024, sizeof(agi_buf));
	uint8_t old_agi[512];
	memcpy(old_agi, agi_buf, sizeof(old_agi));
	uint8_t* ap = agi_buf;
	struct xfs_agi* a = (struct xfs_agi*)ap;
	uint32_t fcount = xfs_be32(&a->agi_freecount);
	if (delta < 0) {
		if (fcount < (uint32_t)(-delta)) {
			XfsBufRelease(mp, hb);
			return XFS_EIO;
		}
		fcount -= (uint32_t)(-delta);
	} else {
		fcount += (uint32_t)delta;
	}
	xfs_put_be32(&a->agi_freecount, fcount);
	xfs_crc_set(ap, 312, 512);
	int rc = xfs_write_sectors(mp, ag0 * 8ULL + 2, 1, ap);
	if (rc != XFS_OK) {
		/* The write may have reached disk despite the error.  Put the
		 * original AGI sector back before callers revert the leaf. */
		memcpy(ap, old_agi, sizeof(old_agi));
		if (xfs_write_sectors(mp, ag0 * 8ULL + 2, 1, ap) != XFS_OK)
			rc = XFS_ESTATE;
	}
	XfsBufInvalidate(mp, ag0);
	XfsBufRelease(mp, hb);
	return rc;
}

static int xfs_inobt_update_leaf(XfsMount* mp, XfsBuffer* original,
								 uint64_t fsb, uint32_t rec_off,
								 uint64_t free_mask, uint32_t freecount, int delta) {
	uint64_t work_phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (work_phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* work = (uint8_t*)P2V(work_phys);
	memcpy(work, original->data, XFS_BLOCK_SIZE);
	uint8_t* rp = work + rec_off;
	xfs_put_be64(rp + 8, free_mask);
	if (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_SPINODES)
		rp[7] = (uint8_t)freecount;
	else
		xfs_put_be32(rp + 4, freecount);
	xfs_crc_set(work, 52, XFS_BLOCK_SIZE);

	uint64_t lba = xfs_fsb_to_lba(mp, fsb);
	int rc = xfs_write_sectors(mp, lba, 8, work);
	if (rc == XFS_OK)
		rc = xfs_agi_freecount_delta(mp, delta);
	if (rc != XFS_OK && rc != XFS_ESTATE) {
		/* A failed write may have reached disk. Keep the cached original
		 * immutable and use the same private I/O page for restoration. */
		memcpy(work, original->data, XFS_BLOCK_SIZE);
		if (xfs_write_sectors(mp, lba, 8, work) != XFS_OK)
			rc = XFS_ESTATE;
	}
	XfsBufInvalidate(mp, fsb);
	AuPmmngrReleasePage(work_phys);
	return rc;
}

/* Walk the whole inobt so a free inode in a later leaf is not missed. */
static int xfs_inobt_alloc_walk(XfsMount* mp, uint64_t fsb, uint32_t level,
								uint32_t aglen, uint32_t depth,
								uint32_t* budget, uint64_t* out_ino, uint8_t* old_raw) {
	if (depth > 5 || !budget || !*budget)
		return XFS_EIO;
	(*budget)--;
	XfsBuffer* b = XfsBufRead(mp, fsb);
	if (!b)
		return XFS_EIO;
	uint16_t hlevel = 0, nr = 0, maxrecs = 0;
	if (XfsValidateShortBtree(mp, b, fsb, XFS_IBT_CRC_MAGIC, 0,
							  &hlevel, &nr, &maxrecs) != XFS_OK ||
		hlevel != level || !nr) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	const uint8_t* p = b->data;
	if (level == 0) {
		for (uint16_t i = 0; i < nr; i++) {
			const uint8_t* rp = p + 56U + (uint32_t)i * 16U;
			uint32_t start = xfs_be32(rp);
			uint64_t free = xfs_be64(rp + 8);
			uint16_t holemask = 0;
			if (!free)
				continue;
			if (start % XFS_INODES_PER_BLOCK ||
				(uint64_t)start + XFS_INODES_PER_CHUNK >
					(uint64_t)aglen * XFS_INODES_PER_BLOCK) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			if (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_SPINODES)
				holemask = xfs_be16(rp + 4);
			for (uint32_t bit = 0; bit < 64; bit++) {
				if (!(free & (1ULL << bit)))
					continue;
				if (holemask && (holemask & (1U << (bit / 4U))))
					continue;
				if (start > UINT32_MAX - bit) {
					XfsBufRelease(mp, b);
					return XFS_ERANGE;
				}
				uint32_t fc = (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_SPINODES) ?
					rp[7] : xfs_be32(rp + 4);
				uint64_t ino = start + bit;
				if (!fc || fc > XFS_INODES_PER_CHUNK) {
					XfsBufRelease(mp, b);
					return XFS_EIO;
				}
				int rc = XfsInodeReadRaw(mp, ino, old_raw);
				if (rc != XFS_OK) {
					XfsBufRelease(mp, b);
					return rc;
				}
				const struct xfs_dinode* d = (const struct xfs_dinode*)old_raw;
				if (xfs_be16(&d->di_magic) != XFS_DINODE_MAGIC ||
					d->di_version != 3 || xfs_be16(&d->di_mode) != 0 ||
					xfs_be16(&d->di_metatype) != 0 || xfs_be64(&d->di_ino) != ino ||
					memcmp(d->di_uuid, mp->meta_uuid, 16) != 0 ||
					!XfsCrc32cVerify(old_raw, XFS_INODE_SIZE, 100, xfs_le32(&d->di_crc))) {
					XfsBufRelease(mp, b);
					return XFS_EIO;
				}
				rc = xfs_inobt_update_leaf(mp, b, fsb, (uint32_t)(rp - p),
										   free & ~(1ULL << bit), fc - 1U, -1);
				XfsBufRelease(mp, b);
				if (rc == XFS_OK)
					*out_ino = ino;
				return rc;
			}
		}
		XfsBufRelease(mp, b);
		return XFS_ENOSPC;
	}

	uint32_t ptr_off = 56U + (uint32_t)maxrecs * 4U;
	for (uint16_t i = 0; i < nr; i++) {
		uint32_t child = xfs_be32(p + ptr_off + (uint32_t)i * 4U);
		if (child >= aglen) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		int rc = xfs_inobt_alloc_walk(mp, xfs_agb_to_fsb(mp, 0, child),
									  level - 1, aglen, depth + 1, budget,
									  out_ino, old_raw);
		if (rc == XFS_OK || rc != XFS_ENOSPC) {
			XfsBufRelease(mp, b);
			return rc;
		}
	}
	XfsBufRelease(mp, b);
	return XFS_ENOSPC;
}

static int xfs_inobt_free_walk(XfsMount* mp, uint64_t fsb, uint32_t level,
							   uint32_t aglen, uint32_t depth,
							   uint32_t* budget, uint64_t ino) {
	if (depth > 5 || !budget || !*budget)
		return XFS_EIO;
	(*budget)--;
	XfsBuffer* b = XfsBufRead(mp, fsb);
	if (!b)
		return XFS_EIO;
	uint16_t hlevel = 0, nr = 0, maxrecs = 0;
	if (XfsValidateShortBtree(mp, b, fsb, XFS_IBT_CRC_MAGIC, 0,
							  &hlevel, &nr, &maxrecs) != XFS_OK ||
		hlevel != level || !nr) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	const uint8_t* p = b->data;
	if (level == 0) {
		for (uint16_t i = 0; i < nr; i++) {
			const uint8_t* rp = p + 56U + (uint32_t)i * 16U;
			uint32_t start = xfs_be32(rp);
			if (ino < start || ino >= (uint64_t)start + XFS_INODES_PER_CHUNK)
				continue;
			uint32_t bit = (uint32_t)(ino - start);
			if (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_SPINODES) {
				uint16_t hm = xfs_be16(rp + 4);
				if (hm & (1U << (bit / 4U))) {
					XfsBufRelease(mp, b);
					return XFS_EIO;
				}
			}
			uint64_t free = xfs_be64(rp + 8);
			if (free & (1ULL << bit)) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			uint32_t fc = (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_SPINODES) ?
				rp[7] : xfs_be32(rp + 4);
			if (fc >= XFS_INODES_PER_CHUNK) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			int rc = xfs_inobt_update_leaf(mp, b, fsb, (uint32_t)(rp - p),
										   free | (1ULL << bit), fc + 1U, 1);
			XfsBufRelease(mp, b);
			return rc;
		}
		XfsBufRelease(mp, b);
		return XFS_ENOENT;
	}

	uint32_t ptr_off = 56U + (uint32_t)maxrecs * 4U;
	for (uint16_t i = 0; i < nr; i++) {
		uint32_t child = xfs_be32(p + ptr_off + (uint32_t)i * 4U);
		if (child >= aglen) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		int rc = xfs_inobt_free_walk(mp, xfs_agb_to_fsb(mp, 0, child),
									 level - 1, aglen, depth + 1, budget, ino);
		if (rc == XFS_OK || (rc != XFS_ENOENT && rc != XFS_ENOSPC)) {
			XfsBufRelease(mp, b);
			return rc;
		}
	}
	XfsBufRelease(mp, b);
	return XFS_ENOENT;
}

static int xfs_alloc_inode(XfsMount* mp, uint64_t* out_ino, uint8_t* old_raw) {
	uint64_t fsb = 0;
	uint32_t level = 0, aglen = 0;
	int rc = xfs_inobt_root(mp, &fsb, &level, &aglen);
	if (rc != XFS_OK)
		return rc;
	uint32_t budget = 4096;
	return xfs_inobt_alloc_walk(mp, fsb, level, aglen, 0, &budget,
								out_ino, old_raw);
}

static int xfs_free_inode(XfsMount* mp, uint64_t ino) {
	uint64_t fsb = 0;
	uint32_t level = 0, aglen = 0;
	int rc = xfs_inobt_root(mp, &fsb, &level, &aglen);
	if (rc != XFS_OK)
		return rc;
	uint32_t budget = 4096;
	return xfs_inobt_free_walk(mp, fsb, level, aglen, 0, &budget, ino);
}

/* Return a data block to AG0's AGFL after a failed create. */
static int xfs_release_agfl_block(XfsMount* mp, uint32_t bno) {
	uint64_t ag0 = xfs_agb_to_fsb(mp, 0, 0);
	XfsBuffer* b = XfsBufRead(mp, ag0);
	if (!b)
		return XFS_EIO;
	uint8_t* p = b->data;
	struct xfs_agf* agf = (struct xfs_agf*)(p + 512);
	struct xfs_agfl* agfl = (struct xfs_agfl*)(p + 1536);
	uint32_t entries = (mp->sector_size - 36U) / 4U;
	uint32_t flfirst = xfs_be32(&agf->agf_flfirst);
	uint32_t fllast = xfs_be32(&agf->agf_fllast);
	uint32_t flcount = xfs_be32(&agf->agf_flcount);
	if (!xfs_agfl_ring_valid(flfirst, fllast, flcount, entries) ||
		!xfs_agfl_candidate_valid(mp, p, bno)) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	if (flcount == entries) {
		XfsBufRelease(mp, b);
		return XFS_ENOSPC;
	}
	for (uint32_t i = 0; i < flcount; i++) {
		if (xfs_be32(&agfl->agfl_bno[(flfirst + i) % entries]) == bno) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
	}
	uint32_t slot = (fllast + 1U) % entries;
	if (!flcount)
		flfirst = slot;
	uint64_t work_phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (work_phys == PMM_INVALID_PHYS) {
		XfsBufRelease(mp, b);
		return XFS_ENOMEM;
	}
	uint8_t* work = (uint8_t*)P2V(work_phys);
	memcpy(work, p, XFS_BLOCK_SIZE);
	p = work;
	agf = (struct xfs_agf*)(p + 512);
	agfl = (struct xfs_agfl*)(p + 1536);
	xfs_put_be32(&agfl->agfl_bno[slot], bno);
	xfs_put_be32(&agf->agf_flfirst, flfirst);
	xfs_put_be32(&agf->agf_fllast, slot);
	xfs_put_be32(&agf->agf_flcount, flcount + 1U);
	xfs_crc_set(p + 1536, 32, 512);
	xfs_crc_set(p + 512, 216, 512);
	int rc = xfs_write_sectors(mp, ag0 * 8ULL, 8, p);
	if (rc != XFS_OK) {
		memcpy(p, b->data, XFS_BLOCK_SIZE);
		if (xfs_write_sectors(mp, ag0 * 8ULL, 8, p) != XFS_OK) {
			XfsBufInvalidate(mp, ag0);
			rc = XFS_ESTATE;
		}
	}
	XfsBufInvalidate(mp, ag0);
	AuPmmngrReleasePage(work_phys);
	XfsBufRelease(mp, b);
	return rc;
}

static int xfs_alloc_zero_block(XfsMount* mp, uint64_t fsb) {
	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* page = (uint8_t*)P2V(phys);
	memset(page, 0, XFS_BLOCK_SIZE);
	int rc = xfs_write_sectors(mp, xfs_fsb_to_lba(mp, fsb), 8, page);
	AuPmmngrReleasePage(phys);
	return rc;
}

static int xfs_init_inode(XfsMount* mp, uint64_t ino, uint64_t data_fsb) {
	uint8_t raw[XFS_INODE_SIZE];
	memset(raw, 0, sizeof(raw));
	xfs_put_be16(raw + 0, XFS_DINODE_MAGIC);
	xfs_put_be16(raw + 2, 0100644);
	raw[4] = 3;
	raw[5] = XFS_DINODE_FMT_EXTENTS;
	xfs_put_be32(raw + 8, 1000);
	xfs_put_be32(raw + 12, 1000);
	xfs_put_be32(raw + 16, 1);
	xfs_put_be64(raw + 56, 0);
	xfs_put_be64(raw + 64, 1);
	xfs_put_be32(raw + 76, 1);
	raw[83] = XFS_DINODE_FMT_EXTENTS; /* aformat: no attribute fork */
	xfs_put_be32(raw + 96, 0xFFFFFFFFU); /* di_next_unlinked */
	uint64_t l0 = (0ULL << 9) | ((data_fsb >> 43) & 0x1FFULL);
	uint64_t l1 = ((data_fsb & 0x7FFFFFFFFFFULL) << 21) | 1ULL;
	uint8_t* ext = raw + XFS_INODE_CORE_SIZE;
	xfs_put_be64(ext, l0);
	xfs_put_be64(ext + 8, l1);
	xfs_put_be64(raw + 152, ino);
	memcpy(raw + 160, mp->meta_uuid, 16);
	return XfsInodeWriteRaw(mp, ino, raw);
}

static int xfs_create_rollback(XfsMount* mp, uint64_t inode,
							   uint32_t data_agbno, int have_block,
							   const uint8_t* old_raw, int restore_inode) {
	if (restore_inode) {
		if (!old_raw || XfsInodeWriteRaw(mp, inode, old_raw) != XFS_OK) {
			UARTDebugOut("[xfs]: create rollback: inode restore failed\r\n");
			return XFS_ESTATE;
		}
	}
	if (have_block && xfs_release_agfl_block(mp, data_agbno) != XFS_OK) {
		UARTDebugOut("[xfs]: create rollback: AGFL release failed\r\n");
		return XFS_ESTATE;
	}
	if (xfs_free_inode(mp, inode) != XFS_OK) {
		UARTDebugOut("[xfs]: create rollback: inode free failed\r\n");
		return XFS_ESTATE;
	}
	return XFS_OK;
}

int XfsCreateInSf(XfsMount* mp, uint64_t parent_ino, const XfsInode* parent,
				  const char* name, int namelen, uint64_t* new_ino) {
	if (!mp || !parent || !name || namelen <= 0 || namelen > 255 || !new_ino)
		return XFS_EINVAL;
	/* This milestone does not update finobt, rmapbt, refcount, or inobt
	 * block counts, so namespace/block allocation is only safe on a
	 * filesystem without those optional btrees. */
	if (mp->features_ro_compat &
		(XFS_SB_FEAT_RO_COMPAT_FINOBT | XFS_SB_FEAT_RO_COMPAT_RMAPBT |
		 XFS_SB_FEAT_RO_COMPAT_REFLINK | XFS_SB_FEAT_RO_COMPAT_INOBTCNT))
		return XFS_EINVAL;
	/* User/group/project quota accounting requires dquot updates this
	 * milestone does not implement. */
	if (mp->qflags & 0x0049U)
		return XFS_EINVAL;
	if (parent->format != XFS_DINODE_FMT_LOCAL)
		return XFS_EINVAL;
	uint32_t fork = XfsInodeDataSize(parent);
	const uint8_t* d = parent->raw + XFS_INODE_CORE_SIZE;
	uint32_t count = d[0];
	uint8_t i8 = d[1];
	if (count == 0xFFU)
		return XFS_ENOSPC;
	uint32_t hdr = i8 ? 10U : 6U;
	uint32_t ftype = (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_FTYPE) ? 1U : 0U;
	uint32_t need = 3U + (uint32_t)namelen + ftype + (i8 ? 8U : 4U);
	uint32_t pos = hdr;
	uint32_t next_off = 0x60;
	for (uint32_t i = 0; i < count; i++) {
		if (pos + 3U > fork)
			return XFS_EIO;
		uint8_t nl = d[pos];
		uint32_t esize = 3U + nl + ftype + (i8 ? 8U : 4U);
		if (!nl || esize > fork - pos)
			return XFS_EIO;
		if ((int)nl == namelen && memcmp(d + pos + 3, name, (uint32_t)namelen) == 0)
			return XFS_EIO;
		/* Offsets are block-format positions, so use the expanded
		 * directory-data entry size rather than the packed SF size. */
		uint32_t dsize = xfs_round_up8(11U + nl + ftype);
		next_off = (uint32_t)xfs_be16(d + pos + 1) + dsize;
		if (next_off > 0xFFFFU)
			return XFS_ERANGE;
		pos += esize;
	}
	if (pos + need > fork)
		return XFS_ENOSPC;

	/* The packed SF may fit while its expanded block representation does
	 * not.  Keep enough room for all leaf entries plus the block tail. */
	uint64_t expanded_end = (uint64_t)next_off +
							xfs_round_up8(11U + (uint32_t)namelen + ftype);
	uint64_t leaf_bytes = ((uint64_t)count + 3ULL) * 8ULL + 8ULL;
	if (expanded_end + leaf_bytes > XFS_BLOCK_SIZE)
		return XFS_ENOSPC;

	uint64_t inode = 0;
	uint8_t old_raw[XFS_INODE_SIZE];
	int rc = xfs_alloc_inode(mp, &inode, old_raw);
	if (rc != XFS_OK)
		return rc;
	uint32_t data_agbno = 0;
	rc = xfs_alloc_agfl_block(mp, &data_agbno);
	if (rc != XFS_OK) {
		if (rc != XFS_ESTATE &&
			xfs_create_rollback(mp, inode, 0, 0, old_raw, 0) != XFS_OK)
			return XFS_ESTATE;
		return rc;
	}
	uint64_t data_fsb = xfs_agb_to_fsb(mp, 0, data_agbno);
	rc = xfs_alloc_zero_block(mp, data_fsb);
	if (rc != XFS_OK) {
		if (xfs_create_rollback(mp, inode, data_agbno, 1, old_raw, 0) != XFS_OK)
			return XFS_ESTATE;
		return rc;
	}
	rc = xfs_init_inode(mp, inode, data_fsb);
	if (rc != XFS_OK) {
		if (xfs_create_rollback(mp, inode, data_agbno, 1, old_raw, 1) != XFS_OK)
			return XFS_ESTATE;
		return rc;
	}

	uint8_t raw[XFS_INODE_SIZE];
	memcpy(raw, parent->raw, XFS_INODE_SIZE);
	uint8_t* w = raw + XFS_INODE_CORE_SIZE;
	w[0] = (uint8_t)(count + 1U);
	w[pos] = (uint8_t)namelen;
	xfs_put_be16(w + pos + 1, next_off);
	memcpy(w + pos + 3, name, (uint32_t)namelen);
	uint32_t ip = pos + 3 + (uint32_t)namelen;
	if (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_FTYPE) {
		w[ip++] = XFS_DIR3_FT_REG_FILE;
	}
	if (i8) {
		/* i8count counts entries whose inode needs eight bytes.  Once
		 * non-zero every entry is stored at 8 bytes, but adding a small
		 * inode must not increment the count. */
		if (inode > UINT32_MAX) {
			if (i8 == 0xFF) {
				if (xfs_create_rollback(mp, inode, data_agbno, 1,
										old_raw, 1) != XFS_OK)
					return XFS_ESTATE;
				return XFS_ENOSPC;
			}
			w[1] = (uint8_t)(i8 + 1U);
		}
		xfs_put_be64(w + ip, inode);
	} else {
		if (inode > UINT32_MAX) {
			if (xfs_create_rollback(mp, inode, data_agbno, 1, old_raw, 1) != XFS_OK)
				return XFS_ESTATE;
			return XFS_ERANGE;
		}
		xfs_put_be32(w + ip, (uint32_t)inode);
	}
	xfs_put_be64(raw + 56, pos + need);
	rc = XfsInodeWriteRaw(mp, parent_ino, raw);
	if (rc != XFS_OK) {
		/* The failed write may still have landed.  Restore the parent
		 * before freeing anything the namespace might reference. */
		if (XfsInodeWriteRaw(mp, parent_ino, parent->raw) != XFS_OK) {
			UARTDebugOut("[xfs]: create rollback: parent restore failed\r\n");
			return XFS_ESTATE;
		}
		if (xfs_create_rollback(mp, inode, data_agbno, 1, old_raw, 1) != XFS_OK)
			return XFS_ESTATE;
		return rc;
	}
	rc = xfs_update_sb_counters(mp, 1, 1);
	if (rc == XFS_OK) {
		*new_ino = inode;
		return XFS_OK;
	}
	if (rc == XFS_ESTATE) {
		/* Counter state is uncertain and the parent entry is already
		 * durable.  Report the committed namespace and fence further
		 * mutations instead of claiming the create failed. */
		UARTDebugOut("[xfs]: create: counter state uncertain; freezing writes\r\n");
		mp->write_frozen = 1;
		*new_ino = inode;
		return XFS_OK;
	}
	/* The parent entry is already durable; restore it before freeing the
	 * allocations so a failed create leaves the namespace unchanged. */
	if (XfsInodeWriteRaw(mp, parent_ino, parent->raw) != XFS_OK) {
		UARTDebugOut("[xfs]: create rollback: parent restore failed\r\n");
		return XFS_ESTATE;
	}
	if (xfs_create_rollback(mp, inode, data_agbno, 1, old_raw, 1) != XFS_OK)
		return XFS_ESTATE;
	return rc;
}
