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
 * xfs_inode.c -- inode number decode, on-disk core validation, copy-out
 * cache, and the inobt allocation check.
 */

#include <Fs/XFS/xfs.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <string.h>
#include <Drivers/uart.h>

uint32_t XfsInodeDataSize(const XfsInode* inode) {
	if (!inode)
		return 0;
	if (!inode->forkoff)
		return XFS_LITINO;
	return (uint32_t)inode->forkoff * 8U;
}

uint8_t* XfsInodeDataPtr(XfsInode* inode) {
	if (!inode)
		return NULL;
	return inode->raw + XFS_INODE_CORE_SIZE;
}

static void xfs_inode_parse(XfsInode* out) {
	struct xfs_dinode* d = (struct xfs_dinode*)out->raw;
	out->mode = xfs_be16(&d->di_mode);
	out->version = d->di_version;
	out->format = d->di_format;
	out->uid = xfs_be32(&d->di_uid);
	out->gid = xfs_be32(&d->di_gid);
	out->nlink = xfs_be32(&d->di_nlink);
	out->size = xfs_be64(&d->di_size);
	out->flags = xfs_be16(&d->di_flags);
	out->flags2 = xfs_be64(&d->di_flags2);
	out->forkoff = d->di_forkoff;
	if (out->flags2 & XFS_DIFLAG2_NREXT64) {
		out->nextents = xfs_be64(&d->di_big_nextents);
		out->anextents = xfs_be32(&d->di_nextents);
	} else {
		out->nextents = xfs_be32(&d->di_nextents);
		out->anextents = xfs_be16(&d->di_anextents);
	}
}

static int xfs_inode_validate(XfsMount* mp, uint64_t ino, const uint8_t* raw,
							  XfsInode* out) {
	const struct xfs_dinode* d = (const struct xfs_dinode*)raw;
	if (xfs_be16(&d->di_magic) != XFS_DINODE_MAGIC || d->di_version != 3) {
		if (ino == mp->rootino)
			UARTDebugOut("[xfs]: root inode magic/version mismatch\r\n");
		return XFS_EROOTCRC;
	}
	if (!XfsCrc32cVerify(raw, XFS_INODE_SIZE, 100, xfs_le32(&d->di_crc))) {
		if (ino == mp->rootino)
			UARTDebugOut("[xfs]: root inode CRC mismatch\r\n");
		return XFS_EROOTCRC;
	}
	if (xfs_be16(&d->di_metatype) != 0 ||
		xfs_be64(&d->di_ino) != ino ||
		memcmp(d->di_uuid, mp->meta_uuid, 16) != 0) {
		if (ino == mp->rootino)
			UARTDebugOut("[xfs]: root inode identity mismatch\r\n");
		return XFS_EROOTCRC;
	}
	if (d->di_format != XFS_DINODE_FMT_LOCAL &&
		d->di_format != XFS_DINODE_FMT_EXTENTS &&
		d->di_format != XFS_DINODE_FMT_BTREE) {
		if (ino == mp->rootino)
			UARTDebugOut("[xfs]: root inode format unsupported\r\n");
		return XFS_EROOTCRC;
	}
	if (xfs_be16(&d->di_flags) & XFS_DIFLAG_REALTIME)
		return XFS_EIO;
	if (xfs_be64(&d->di_flags2) & XFS_DIFLAG2_METADATA)
		return XFS_EIO;

	out->ino = ino;
	memcpy(out->raw, raw, XFS_INODE_SIZE);
	xfs_inode_parse(out);

	uint32_t fork = XfsInodeDataSize(out);
	if (fork > XFS_LITINO)
		return XFS_EIO;
	if (out->format == XFS_DINODE_FMT_LOCAL && out->size > fork)
		return XFS_EIO;
	if (out->format == XFS_DINODE_FMT_EXTENTS && out->nextents > fork / 16U)
		return XFS_EIO;
	if (out->format == XFS_DINODE_FMT_BTREE) {
		if (fork < 8)
			return XFS_EIO;
		const uint8_t* root = out->raw + XFS_INODE_CORE_SIZE;
		uint16_t level = xfs_be16(root);
		uint16_t numrecs = xfs_be16(root + 2);
		uint32_t maxrecs = (fork - 4U) / 16U;
		if (level == 0 || level > 5 || numrecs == 0 || numrecs > maxrecs)
			return XFS_EIO;
	}

	uint64_t agno64 = ino >> (mp->agblklog + mp->inopblog);
	if (agno64 >= mp->agcount)
		return XFS_EIO;
	uint32_t agno = (uint32_t)agno64;
	uint32_t agino = (uint32_t)(ino & (((uint64_t)1 << (mp->agblklog + mp->inopblog)) - 1));
	if (agno >= mp->agcount)
		return XFS_EIO;
	uint8_t allocated = 0, hole = 0;
	int rc = XfsInobtLookup(mp, agno, agino, &allocated, &hole);
	if (rc == XFS_ENOENT)
		return XFS_ENOENT;
	if (rc != XFS_OK || !allocated) {
		if (!mp->inobt_error_logged) {
			mp->inobt_error_logged = 1;
			UARTDebugOut("[xfs]: corrupt inobt block\r\n");
		}
		return XFS_EINOBT;
	}
	return XFS_OK;
}

static int xfs_inode_get(XfsMount* mp, uint64_t ino, XfsInode* out,
						 unsigned retries) {
	if (!mp || !out || !ino || !mp->inodes || !mp->ino_lock)
		return XFS_EINVAL;

	AuAcquireSpinlock(mp->ino_lock);
	for (uint32_t i = 0; i < XFS_INODE_CACHE_SIZE; i++) {
		XfsInodeCacheEntry* e = &mp->inodes[i];
		if (e->valid && e->ino == ino) {
			XfsInode parsed;
			memset(&parsed, 0, sizeof(parsed));
			parsed.ino = ino;
			memcpy(parsed.raw, e->raw, XFS_INODE_SIZE);
			e->last_use = ++mp->ino_clock;
			AuReleaseSpinlock(mp->ino_lock);
			xfs_inode_parse(&parsed);
			*out = parsed;
			return XFS_OK;
		}
	}
	uint32_t generation = mp->ino_generation;
	AuReleaseSpinlock(mp->ino_lock);

	uint64_t shift = mp->agblklog + mp->inopblog;
	uint64_t agno64 = ino >> shift;
	if (agno64 >= mp->agcount)
		return XFS_EIO;
	uint32_t agno = (uint32_t)agno64;
	uint32_t agino = (uint32_t)(ino & (((uint64_t)1 << shift) - 1));
	uint32_t agbno = agino >> mp->inopblog;
	uint32_t off = agino & (XFS_INODES_PER_BLOCK - 1);
	if (agno >= mp->agcount || agbno >= mp->agblocks ||
		off >= XFS_INODES_PER_BLOCK)
		return XFS_EIO;
	uint64_t fsblock = xfs_agb_to_fsb(mp, agno, agbno);

	XfsBuffer* b = XfsBufRead(mp, fsblock);
	if (!b)
		return XFS_EIO;
	uint8_t raw[XFS_INODE_SIZE];
	memcpy(raw, b->data + off * XFS_INODE_SIZE, XFS_INODE_SIZE);
	XfsBufRelease(mp, b);

	XfsInode parsed;
	memset(&parsed, 0, sizeof(parsed));
	int rc = xfs_inode_validate(mp, ino, raw, &parsed);
	if (rc != XFS_OK)
		return rc;

	AuAcquireSpinlock(mp->ino_lock);
	if (generation != mp->ino_generation) {
		AuReleaseSpinlock(mp->ino_lock);
		/* A writer invalidated the cache while this read was in flight.
		 * Re-read instead of reporting a transient EOF to the caller. */
		if (retries)
			return xfs_inode_get(mp, ino, out, retries - 1);
		return XFS_EIO;
	}
	/* Another thread may have filled this inode while the disk read ran. */
	for (uint32_t i = 0; i < XFS_INODE_CACHE_SIZE; i++) {
		XfsInodeCacheEntry* e = &mp->inodes[i];
		if (e->valid && e->ino == ino) {
			memcpy(parsed.raw, e->raw, XFS_INODE_SIZE);
			e->last_use = ++mp->ino_clock;
			AuReleaseSpinlock(mp->ino_lock);
			xfs_inode_parse(&parsed);
			*out = parsed;
			return XFS_OK;
		}
	}
	XfsInodeCacheEntry* slot = NULL;
	XfsInodeCacheEntry* lru = NULL;
	for (uint32_t i = 0; i < XFS_INODE_CACHE_SIZE; i++) {
		XfsInodeCacheEntry* e = &mp->inodes[i];
		if (!e->valid) {
			slot = e;
			break;
		}
		if (!lru || e->last_use < lru->last_use)
			lru = e;
	}
	if (!slot)
		slot = lru;
	if (slot) {
		slot->ino = ino;
		memcpy(slot->raw, raw, XFS_INODE_SIZE);
		slot->last_use = ++mp->ino_clock;
		slot->valid = 1;
	}
	AuReleaseSpinlock(mp->ino_lock);
	*out = parsed;
	return XFS_OK;
}

int XfsInodeGet(XfsMount* mp, uint64_t ino, XfsInode* out) {
	return xfs_inode_get(mp, ino, out, 3);
}

int XfsInodeReadRaw(XfsMount* mp, uint64_t ino, uint8_t* raw) {
	if (!mp || !raw || !ino)
		return XFS_EINVAL;
	uint32_t shift = mp->agblklog + mp->inopblog;
	uint64_t agno64 = ino >> shift;
	if (agno64 >= mp->agcount)
		return XFS_EIO;
	uint32_t agno = (uint32_t)agno64;
	uint32_t agino = (uint32_t)(ino & (((uint64_t)1 << shift) - 1));
	uint32_t agbno = agino >> mp->inopblog;
	uint32_t off = agino & (XFS_INODES_PER_BLOCK - 1);
	if (agno >= mp->agcount || agbno >= mp->agblocks)
		return XFS_EIO;
	uint64_t fsblock = xfs_agb_to_fsb(mp, agno, agbno);
	if (!xfs_fsb_valid(mp, fsblock, 1))
		return XFS_EIO;
	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* page = (uint8_t*)P2V(phys);
	int rc = XfsReadSectors(mp, xfs_fsb_to_lba(mp, fsblock) + off, 1, page);
	if (rc == XFS_OK)
		memcpy(raw, page, XFS_INODE_SIZE);
	AuPmmngrReleasePage(phys);
	return rc;
}

int XfsInodeWriteRaw(XfsMount* mp, uint64_t ino, const uint8_t* raw) {
	if (!mp || !raw || !ino)
		return XFS_EINVAL;
	uint32_t shift = mp->agblklog + mp->inopblog;
	uint64_t agno64 = ino >> shift;
	if (agno64 >= mp->agcount)
		return XFS_EIO;
	uint32_t agno = (uint32_t)agno64;
	uint32_t agino = (uint32_t)(ino & (((uint64_t)1 << shift) - 1));
	uint32_t agbno = agino >> mp->inopblog;
	uint32_t off = agino & (XFS_INODES_PER_BLOCK - 1);
	if (agno >= mp->agcount || agbno >= mp->agblocks)
		return XFS_EIO;
	uint64_t fsblock = xfs_agb_to_fsb(mp, agno, agbno);
	if (!xfs_fsb_valid(mp, fsblock, 1))
		return XFS_EIO;

	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* page = (uint8_t*)P2V(phys);
	memset(page, 0, XFS_BLOCK_SIZE);
	memcpy(page, raw, XFS_INODE_SIZE);
	xfs_put_le32(page + 100, 0);
	uint32_t crc = ~XfsCrc32c(XfsCrc32cSeed(), page, XFS_INODE_SIZE);
	xfs_put_le32(page + 100, crc);

	AuAcquireSpinlock(mp->ino_lock);
	mp->ino_generation++;
	for (uint32_t i = 0; i < XFS_INODE_CACHE_SIZE; i++) {
		if (mp->inodes[i].valid && mp->inodes[i].ino == ino)
			memset(&mp->inodes[i], 0, sizeof(mp->inodes[i]));
	}
	AuReleaseSpinlock(mp->ino_lock);

	size_t got = AuVDiskWrite(mp->vdisk,
							  xfs_fsb_to_lba(mp, fsblock) + off, 1,
							  (uint64_t*)page);

	/* Discard the old block before readers can sample the new generation. */
	XfsBufInvalidate(mp, fsblock);

	/* Drop an entry a concurrent reader may have refilled while the disk
	 * write was in flight. */
	AuAcquireSpinlock(mp->ino_lock);
	mp->ino_generation++;
	for (uint32_t i = 0; i < XFS_INODE_CACHE_SIZE; i++) {
		if (mp->inodes[i].valid && mp->inodes[i].ino == ino)
			memset(&mp->inodes[i], 0, sizeof(mp->inodes[i]));
	}
	AuReleaseSpinlock(mp->ino_lock);
	AuPmmngrReleasePage(phys);
	return got == XFS_SECTOR_SIZE ? XFS_OK : XFS_EIO;
}

int XfsInodeReadBlock(XfsMount* mp, uint64_t fsblock, uint8_t* page) {
	if (!mp || !page || !xfs_fsb_valid(mp, fsblock, 1))
		return XFS_EIO;
	return XfsReadSectors(mp, xfs_fsb_to_lba(mp, fsblock), 8, page);
}
