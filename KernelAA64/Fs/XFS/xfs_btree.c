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
 * xfs_btree.c -- short inode-allocation btree and long bmap btree readers.
 *
 * Every block is validated before its records are indexed.  The buffer cache
 * reference is dropped as soon as the child pointer/record has been copied;
 * a traversal therefore holds at most two metadata blocks at a time.
 */

#include <Fs/XFS/xfs.h>
#include <Mm/pmmngr.h>
#include <string.h>
#include <Drivers/uart.h>

static int xfs_uuid_eq(const uint8_t* a, const uint8_t* b) {
	return memcmp(a, b, 16) == 0;
}

static uint32_t xfs_ag_len(XfsMount* mp, uint32_t agno) {
	uint64_t start = (uint64_t)agno * mp->agblocks;
	if (start >= mp->dblocks)
		return 0;
	uint64_t left = mp->dblocks - start;
	return left < mp->agblocks ? (uint32_t)left : mp->agblocks;
}

int XfsValidateShortBtree(XfsMount* mp, XfsBuffer* buf, uint64_t fsblock,
						  uint32_t expected_magic, uint32_t owner, uint16_t* level,
						  uint16_t* numrecs, uint16_t* maxrecs) {
	if (!mp || !buf || !buf->data)
		return XFS_EIO;
	uint8_t* p = buf->data;
	if (xfs_be32(p) != expected_magic)
		return XFS_EIO;
	uint16_t lv = xfs_be16(p + 4);
	uint16_t nr = xfs_be16(p + 6);
	/* Leaf records are 16 bytes; internal nodes are key/pointer pairs. */
	uint16_t capacity = lv == 0 ? (uint16_t)((XFS_BLOCK_SIZE - 56U) / 16U)
								: (uint16_t)((XFS_BLOCK_SIZE - 56U) / 8U);
	if (lv > 5 || nr > capacity)
		return XFS_EIO;
	if (xfs_be64(p + 16) != xfs_fsb_to_lba(mp, fsblock))
		return XFS_EIO;
	if (!xfs_uuid_eq(p + 32, mp->meta_uuid))
		return XFS_EIO;
	if (xfs_be32(p + 48) != owner)
		return XFS_EIO;
	uint32_t crc = xfs_le32(p + 52);
	if (!XfsCrc32cVerify(p, XFS_BLOCK_SIZE, 52, crc))
		return XFS_EIO;
	if (level)
		*level = lv;
	if (numrecs)
		*numrecs = nr;
	if (maxrecs)
		*maxrecs = capacity;
	return XFS_OK;
}

int XfsValidateLongBtree(XfsMount* mp, XfsBuffer* buf, uint64_t fsblock,
						 uint64_t expected_owner, uint16_t* level, uint16_t* numrecs,
						 uint16_t* maxrecs) {
	if (!mp || !buf || !buf->data)
		return XFS_EIO;
	uint8_t* p = buf->data;
	if (xfs_be32(p) != XFS_BMAP_CRC_MAGIC) {
		UARTDebugOut("[xfs]: long btree %d magic %x\r\n", (int)fsblock, (unsigned)xfs_be32(p));
		return XFS_EIO;
	}
	uint16_t lv = xfs_be16(p + 4);
	uint16_t nr = xfs_be16(p + 6);
	if (lv > 5 || nr > 251) {
		UARTDebugOut("[xfs]: long btree %d level %d nr %d\r\n", (int)fsblock, (int)lv, (int)nr);
		return XFS_EIO;
	}
	if (xfs_be64(p + 24) != xfs_fsb_to_lba(mp, fsblock)) {
		UARTDebugOut("[xfs]: long btree %d blkno %x\r\n", (int)fsblock,
					 (unsigned)(uint64_t)xfs_be64(p + 24));
		return XFS_EIO;
	}
	if (!xfs_uuid_eq(p + 40, mp->meta_uuid)) {
		UARTDebugOut("[xfs]: long btree %d uuid mismatch\r\n", (int)fsblock);
		return XFS_EIO;
	}
	if (xfs_be64(p + 56) != expected_owner) {
		UARTDebugOut("[xfs]: long btree %d owner %d want %d\r\n", (int)fsblock,
					 (int)xfs_be64(p + 56), (int)expected_owner);
		return XFS_EIO;
	}
	uint32_t crc = xfs_le32(p + 64);
	if (!XfsCrc32cVerify(p, XFS_BLOCK_SIZE, 64, crc)) {
		UARTDebugOut("[xfs]: long btree %d crc mismatch %x\r\n", (int)fsblock, crc);
		return XFS_EIO;
	}
	if (level)
		*level = lv;
	if (numrecs)
		*numrecs = nr;
	if (maxrecs)
		*maxrecs = 251;
	return XFS_OK;
}

static int xfs_read_agi(XfsMount* mp, uint32_t agno, struct xfs_agi* out,
						uint32_t* aglen) {
	if (agno >= mp->agcount)
		return XFS_EIO;
	uint32_t len = xfs_ag_len(mp, agno);
	if (!len)
		return XFS_EIO;
	XfsBuffer* b = XfsBufRead(mp, xfs_agb_to_fsb(mp, agno, 0));
	if (!b)
		return XFS_EIO;
	uint8_t* p = b->data + 1024;
	struct xfs_agi* agi = (struct xfs_agi*)p;
	int rc = XFS_OK;
	if (xfs_be32(&agi->agi_magicnum) != XFS_AGI_MAGIC ||
		xfs_be32(&agi->agi_versionnum) != 1 ||
		xfs_be32(&agi->agi_seqno) != agno ||
		xfs_be32(&agi->agi_length) != len ||
		!XfsCrc32cVerify(p, 512, 312, xfs_le32(&agi->agi_crc)) ||
		!xfs_uuid_eq(agi->agi_uuid, mp->meta_uuid) ||
		xfs_be32(&agi->agi_root) >= len ||
		xfs_be32(&agi->agi_level) > 5) {
		rc = XFS_EIO;
		goto out;
	}
	memcpy(out, agi, sizeof(*out));
	*aglen = len;
out:
	XfsBufRelease(mp, b);
	return rc;
}

int XfsInobtLookup(XfsMount* mp, uint32_t agno, uint32_t agino,
				   uint8_t* allocated, uint8_t* hole) {
	if (!mp || !allocated || !hole)
		return XFS_EINVAL;
	*allocated = 0;
	*hole = 1;

	struct xfs_agi agi;
	uint32_t aglen = 0;
	if (xfs_read_agi(mp, agno, &agi, &aglen) != XFS_OK)
		return XFS_EIO;
	if ((uint64_t)agino >= (uint64_t)aglen * XFS_INODES_PER_BLOCK)
		return XFS_ENOENT;

	uint32_t agbno = xfs_be32(&agi.agi_root);
	uint32_t agi_level = xfs_be32(&agi.agi_level);
	if (agbno >= aglen || agi_level == 0 || agi_level > 5)
		return XFS_EIO;
	/* agi_level counts the root; bb_level is 0 for a leaf root. */
	uint32_t level = agi_level - 1;
	uint64_t fsblock = xfs_agb_to_fsb(mp, agno, agbno);

	for (uint32_t depth = 0; depth <= 5; depth++) {
		XfsBuffer* b = XfsBufRead(mp, fsblock);
		if (!b)
			return XFS_EIO;
		uint16_t hlevel = 0, numrecs = 0, maxrecs = 0;
		int rc = XfsValidateShortBtree(mp, b, fsblock, XFS_IBT_CRC_MAGIC,
									   agno, &hlevel, &numrecs, &maxrecs);
		if (rc != XFS_OK) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		if (hlevel != level) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		if (numrecs == 0) {
			/* An empty inobt root is valid on a freshly formatted or
			 * fully free allocation group; it just has no allocation. */
			XfsBufRelease(mp, b);
			return XFS_ENOENT;
		}

		uint8_t* p = b->data;
		if (level == 0) {
			uint8_t found = 0;
			for (uint16_t i = 0; i < numrecs; i++) {
				uint64_t roff = 56ULL + (uint64_t)i * 16ULL;
				uint8_t* rp = p + roff;
				uint32_t start = xfs_be32(rp);
				if (start > agino)
					break;
				/* Chunks contain 64 inodes but may start at any
				 * inode-block boundary inside the AG. */
				if (start % XFS_INODES_PER_BLOCK) {
					XfsBufRelease(mp, b);
					return XFS_EIO;
				}
				if ((uint64_t)start + XFS_INODES_PER_CHUNK >
					(uint64_t)aglen * XFS_INODES_PER_BLOCK)
					break;
				if (agino >= start &&
					agino < (uint64_t)start + XFS_INODES_PER_CHUNK) {
					uint16_t hm = 0;
					if (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_SPINODES)
						hm = xfs_be16(rp + 4);
					uint32_t idx = agino - start;
					uint64_t freemask = xfs_be64(rp + 8);
					uint8_t h = (uint8_t)((hm >> (idx / 4)) & 1U);
					uint8_t f = (uint8_t)((freemask >> idx) & 1U);
					*hole = h;
					*allocated = (uint8_t)(!h && !f);
					found = 1;
					break;
				}
			}
			XfsBufRelease(mp, b);
			return found ? XFS_OK : XFS_ENOENT;
		}

		uint32_t key_off = 56;
		uint32_t ptr_off = key_off + (uint32_t)maxrecs * 4U;
		uint16_t idx = 0;
		if (agino < xfs_be32(p + key_off))
			idx = 0;
		else {
			for (uint16_t i = 0; i < numrecs; i++) {
				if (xfs_be32(p + key_off + (uint32_t)i * 4U) <= agino)
					idx = i;
				else
					break;
			}
		}
		uint32_t child = xfs_be32(p + ptr_off + (uint32_t)idx * 4U);
		if (child >= aglen) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		XfsBufRelease(mp, b);
		fsblock = xfs_agb_to_fsb(mp, agno, child);
		level--;
	}
	return XFS_EIO;
}

static int xfs_extent_valid(XfsMount* mp, const XfsExtent* e) {
	if (e->blockcount == 0)
		return 0;
	if (e->startoff > XFS_MAX_FILEOFF || e->startoff + e->blockcount < e->startoff)
		return 0;
	if (!xfs_isnullstartblock(e->startblock) &&
		!xfs_fsb_valid(mp, e->startblock, e->blockcount))
		return 0;
	return 1;
}

int XfsBmbtLookup(XfsMount* mp, const XfsInode* inode, uint64_t fileoff,
				  XfsExtent* out) {
	if (!mp || !inode || !out)
		return XFS_EINVAL;
	if (fileoff > (UINT64_MAX / XFS_BLOCK_SIZE))
		return XFS_ERANGE;
	uint64_t lblk = fileoff / XFS_BLOCK_SIZE;

	if (inode->format == XFS_DINODE_FMT_EXTENTS) {
		uint32_t data_size = XfsInodeDataSize(inode);
		if (inode->nextents > data_size / 16U)
			return XFS_EIO;
		const uint8_t* p = (const uint8_t*)inode->raw + XFS_INODE_CORE_SIZE;
		uint64_t prev_end = 0;
		for (uint64_t i = 0; i < inode->nextents; i++) {
			XfsExtent e;
			xfs_bmbt_decode((const struct xfs_bmbt_rec*)(p + i * 16U), &e);
			if (!xfs_extent_valid(mp, &e) || e.startoff < prev_end)
				return XFS_EIO;
			prev_end = e.startoff + e.blockcount;
			if (lblk >= e.startoff && lblk < e.startoff + e.blockcount) {
				if (xfs_isnullstartblock(e.startblock))
					return 1;
				*out = e;
				return 0;
			}
			if (e.startoff > lblk)
				return 1;
		}
		return 1;
	}

	if (inode->format != XFS_DINODE_FMT_BTREE)
		return XFS_EIO;

	uint32_t data_size = XfsInodeDataSize(inode);
	if (data_size < 8 || inode->nextents == 0)
		return XFS_EIO;
	const uint8_t* root = (const uint8_t*)inode->raw + XFS_INODE_CORE_SIZE;
	uint16_t level = xfs_be16(root);
	uint16_t numrecs = xfs_be16(root + 2);
	uint32_t maxrecs = (data_size - 4U) / 16U;
	if (level == 0 || numrecs == 0 || numrecs > maxrecs || level > 5)
		return XFS_EIO;

	const uint8_t* keys = root + 4;
	const uint8_t* ptrs = keys + (uint64_t)maxrecs * 8ULL;
	uint16_t idx = 0;
	if (lblk < xfs_be64(keys))
		idx = 0;
	else {
		for (uint16_t i = 0; i < numrecs; i++) {
			if (xfs_be64(keys + (uint64_t)i * 8ULL) <= lblk)
				idx = i;
			else
				break;
		}
	}
	uint64_t fsblock = xfs_be64(ptrs + (uint64_t)idx * 8ULL);
	if (!xfs_fsb_valid(mp, fsblock, 1))
		return XFS_EIO;
	uint32_t expected = level - 1;
	for (uint32_t depth = 0; depth <= 5; depth++) {
		XfsBuffer* b = XfsBufRead(mp, fsblock);
		if (!b)
			return XFS_EIO;
		uint16_t hlevel = 0, hnum = 0, hmax = 0;
		int rc = XfsValidateLongBtree(mp, b, fsblock, inode->ino,
									  &hlevel, &hnum, &hmax);
		if (rc != XFS_OK || hlevel != expected || hnum == 0) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		if (hlevel == 0) {
			uint8_t* p = b->data;
			uint64_t prev_end = 0;
			for (uint16_t i = 0; i < hnum; i++) {
				XfsExtent e;
				xfs_bmbt_decode((struct xfs_bmbt_rec*)(p + 72ULL + (uint64_t)i * 16ULL), &e);
				if (!xfs_extent_valid(mp, &e) || e.startoff < prev_end) {
					XfsBufRelease(mp, b);
					return XFS_EIO;
				}
				prev_end = e.startoff + e.blockcount;
				if (lblk >= e.startoff && lblk < e.startoff + e.blockcount) {
					if (xfs_isnullstartblock(e.startblock)) {
						XfsBufRelease(mp, b);
						return 1;
					}
					*out = e;
					XfsBufRelease(mp, b);
					return 0;
				}
			}
			XfsBufRelease(mp, b);
			return 1;
		}
		uint16_t nidx = 0;
		if (lblk < xfs_be64(b->data + 72)) {
			nidx = 0;
		} else {
			for (uint16_t i = 0; i < hnum; i++) {
				if (xfs_be64(b->data + 72ULL + (uint64_t)i * 8ULL) <= lblk)
					nidx = i;
				else
					break;
			}
		}
		uint32_t ptr_off = 72U + (uint32_t)hmax * 8U;
		uint64_t child = xfs_be64(b->data + ptr_off + (uint64_t)nidx * 8ULL);
		XfsBufRelease(mp, b);
		if (!xfs_fsb_valid(mp, child, 1))
			return XFS_EIO;
		fsblock = child;
		expected--;
	}
	return XFS_EIO;
}

int XfsBmapLastOffset(XfsMount* mp, const XfsInode* inode, uint64_t* eof) {
	if (!mp || !inode || !eof)
		return XFS_EINVAL;
	*eof = 0;
	if (inode->nextents == 0)
		return XFS_OK;

	if (inode->format == XFS_DINODE_FMT_EXTENTS) {
		uint32_t data_size = XfsInodeDataSize(inode);
		if (inode->nextents > data_size / 16U)
			return XFS_EIO;
		const uint8_t* p = (const uint8_t*)inode->raw + XFS_INODE_CORE_SIZE;
		const struct xfs_bmbt_rec* r =
			(const struct xfs_bmbt_rec*)(p + (inode->nextents - 1U) * 16U);
		XfsExtent e;
		xfs_bmbt_decode(r, &e);
		if (!xfs_extent_valid(mp, &e))
			return XFS_EIO;
		*eof = e.startoff + e.blockcount;
		return XFS_OK;
	}

	if (inode->format != XFS_DINODE_FMT_BTREE)
		return XFS_EIO;

	uint32_t data_size = XfsInodeDataSize(inode);
	if (data_size < 8)
		return XFS_EIO;
	const uint8_t* root = (const uint8_t*)inode->raw + XFS_INODE_CORE_SIZE;
	uint16_t level = xfs_be16(root);
	uint16_t numrecs = xfs_be16(root + 2);
	uint32_t maxrecs = (data_size - 4U) / 16U;
	if (level == 0 || numrecs == 0 || numrecs > maxrecs || level > 5)
		return XFS_EIO;
	const uint8_t* ptrs = root + 4 + (uint64_t)maxrecs * 8ULL;
	uint64_t fsblock = xfs_be64(ptrs + (uint64_t)(numrecs - 1U) * 8ULL);
	if (!xfs_fsb_valid(mp, fsblock, 1))
		return XFS_EIO;

	uint32_t expected = level - 1;
	for (uint32_t depth = 0; depth <= 5; depth++) {
		XfsBuffer* b = XfsBufRead(mp, fsblock);
		if (!b)
			return XFS_EIO;
		uint16_t hlevel = 0, hnum = 0, hmax = 0;
		int rc = XfsValidateLongBtree(mp, b, fsblock, inode->ino,
									  &hlevel, &hnum, &hmax);
		if (rc != XFS_OK || hlevel != expected || hnum == 0) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		if (hlevel == 0) {
			XfsExtent e;
			xfs_bmbt_decode((struct xfs_bmbt_rec*)(b->data + 72ULL +
												 (uint64_t)(hnum - 1U) * 16ULL), &e);
			XfsBufRelease(mp, b);
			if (!xfs_extent_valid(mp, &e))
				return XFS_EIO;
			*eof = e.startoff + e.blockcount;
			return XFS_OK;
		}
		uint32_t ptr_off = 72U + (uint32_t)hmax * 8U;
		uint64_t child = xfs_be64(b->data + ptr_off + (uint64_t)(hnum - 1U) * 8ULL);
		XfsBufRelease(mp, b);
		if (!xfs_fsb_valid(mp, child, 1))
			return XFS_EIO;
		fsblock = child;
		expected--;
	}
	return XFS_EIO;
}
