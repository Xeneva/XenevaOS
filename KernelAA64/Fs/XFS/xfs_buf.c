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
 * xfs_buf.c -- fixed-size metadata block cache and read-only cleanup.
 *
 * The virtio-blk read path converts one virtual buffer to a physical address
 * once, so every I/O buffer here is exactly one page.  The cache is small and
 * LRU; a buffer with a live reference is never evicted.
 */

#include <Fs/XFS/xfs.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <string.h>
#include <Drivers/uart.h>

int XfsReadSectors(XfsMount* mp, uint64_t lba, uint32_t count, void* data) {
	if (!mp || !mp->vdisk || !data || !count)
		return XFS_EINVAL;
	/* The driver's bounce buffers are sized in 512-byte sectors.  A
	 * replacement device with larger native sectors would overrun them
	 * before the returned length could be checked. */
	if (mp->vdisk->blockSize && mp->vdisk->blockSize != XFS_SECTOR_SIZE)
		return XFS_EINVAL;
	if (lba > (UINT64_MAX / 512ULL))
		return XFS_ERANGE;
	size_t got = AuVDiskRead(mp->vdisk, lba, count, (uint64_t*)data);
	if (got != (size_t)count * 512U)
		return XFS_EIO;
	return XFS_OK;
}

static XfsBuffer* xfs_buf_find_locked(XfsMount* mp, uint64_t fsblock) {
	for (uint32_t i = 0; i < XFS_BUF_CACHE_SIZE; i++) {
		XfsBuffer* b = &mp->buffers[i];
		if (b->valid && b->fsblock == fsblock) {
			b->ref++;
			b->last_use = ++mp->buf_clock;
			return b;
		}
	}
	return NULL;
}

static XfsBuffer* xfs_buf_slot_locked(XfsMount* mp) {
	XfsBuffer* best = NULL;
	for (uint32_t i = 0; i < XFS_BUF_CACHE_SIZE; i++) {
		XfsBuffer* b = &mp->buffers[i];
		if (!b->valid && b->ref == 0)
			return b;
		if (b->ref != 0)
			continue;
		if (!best || b->last_use < best->last_use)
			best = b;
	}
	return best;
}

XfsBuffer* XfsBufRead(XfsMount* mp, uint64_t fsblock) {
	if (!mp || !mp->buffers || !mp->buf_lock)
		return NULL;
	if (!xfs_fsb_valid(mp, fsblock, 1))
		return NULL;

	AuAcquireSpinlock(mp->buf_lock);

	XfsBuffer* hit = xfs_buf_find_locked(mp, fsblock);
	if (hit) {
		AuReleaseSpinlock(mp->buf_lock);
		return hit;
	}

	XfsBuffer* b = xfs_buf_slot_locked(mp);
	if (!b) {
		AuReleaseSpinlock(mp->buf_lock);
		return NULL;
	}

	if (b->data) {
		AuPmmngrReleasePage(b->phys);
		memset(b, 0, sizeof(*b));
	}

	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS) {
		AuReleaseSpinlock(mp->buf_lock);
		return NULL;
	}

	b->data = (uint8_t*)P2V(phys);
	b->phys = phys;
	b->fsblock = fsblock;
	b->ref = 1;
	b->valid = 0;
	b->stale = 0;
	b->last_use = ++mp->buf_clock;
	memset(b->data, 0, XFS_BLOCK_SIZE);
	uint32_t generation = mp->buf_generation;

	AuReleaseSpinlock(mp->buf_lock);

	int rc = XfsReadSectors(mp, xfs_fsb_to_lba(mp, fsblock), 8, b->data);
	AuAcquireSpinlock(mp->buf_lock);
	if (rc != XFS_OK || b->stale || generation != mp->buf_generation) {
		if (b->data)
			AuPmmngrReleasePage(b->phys);
		memset(b, 0, sizeof(*b));
		AuReleaseSpinlock(mp->buf_lock);
		return NULL;
	}
	/* A concurrent miss may have published the same block first. */
	for (uint32_t i = 0; i < XFS_BUF_CACHE_SIZE; i++) {
		XfsBuffer* other = &mp->buffers[i];
		if (other == b || !other->valid || other->fsblock != fsblock)
			continue;
		other->ref++;
		other->last_use = ++mp->buf_clock;
		if (b->data)
			AuPmmngrReleasePage(b->phys);
		memset(b, 0, sizeof(*b));
		AuReleaseSpinlock(mp->buf_lock);
		return other;
	}
	b->valid = 1;
	AuReleaseSpinlock(mp->buf_lock);
	return b;
}

void XfsBufInvalidate(XfsMount* mp, uint64_t fsblock) {
	if (!mp || !mp->buffers || !mp->buf_lock)
		return;
	AuAcquireSpinlock(mp->buf_lock);
	for (uint32_t i = 0; i < XFS_BUF_CACHE_SIZE; i++) {
		XfsBuffer* b = &mp->buffers[i];
		if (b->fsblock != fsblock)
			continue;
		if (!b->valid) {
			if (b->ref)
				b->stale = 1;
			continue;
		}
		if (b->ref == 0) {
			if (b->data)
				AuPmmngrReleasePage(b->phys);
			memset(b, 0, sizeof(*b));
		} else {
			b->valid = 0;
			b->stale = 1;
		}
	}
	AuReleaseSpinlock(mp->buf_lock);
}

void XfsBufRelease(XfsMount* mp, XfsBuffer* buf) {
	if (!mp || !buf || !mp->buf_lock)
		return;
	AuAcquireSpinlock(mp->buf_lock);
	if (buf->ref)
		buf->ref--;
	if (buf->ref == 0 && !buf->valid) {
		if (buf->data)
			AuPmmngrReleasePage(buf->phys);
		memset(buf, 0, sizeof(*buf));
	}
	AuReleaseSpinlock(mp->buf_lock);
}

/*
 * File-data page cache.  This is the read-side equivalent of the Linux page
 * cache: a direct-mapped 64 MiB window of 4 KiB data blocks.  It is deliberately
 * separate from the metadata cache so file reads cannot evict btree/dir
 * blocks.  A hit copies under the lock; a miss reads into a fresh page and
 * swaps it into the slot, freeing the old page after the lock is dropped.
 */
int XfsDataRead(XfsMount* mp, uint64_t fsblock, uint32_t off, void* dst,
				uint32_t len) {
	if (!mp || !mp->data_pages || !mp->data_lock || !dst ||
		off > XFS_BLOCK_SIZE || len > XFS_BLOCK_SIZE - off ||
		!xfs_fsb_valid(mp, fsblock, 1))
		return XFS_EINVAL;
	XfsDataPage* slot = &mp->data_pages[fsblock & (XFS_DATA_CACHE_PAGES - 1U)];

	AuAcquireSpinlock(mp->data_lock);
	if (slot->valid && slot->fsblock == fsblock) {
		memcpy(dst, slot->data + off, len);
		slot->last_use = ++mp->data_clock;
		AuReleaseSpinlock(mp->data_lock);
		return XFS_OK;
	}
	uint32_t generation = mp->data_generation;
	AuReleaseSpinlock(mp->data_lock);

	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* page = (uint8_t*)P2V(phys);
	if (XfsReadSectors(mp, xfs_fsb_to_lba(mp, fsblock), 8, page) != XFS_OK) {
		AuPmmngrReleasePage(phys);
		return XFS_EIO;
	}

	AuAcquireSpinlock(mp->data_lock);
	if (generation != mp->data_generation) {
		AuReleaseSpinlock(mp->data_lock);
		AuPmmngrReleasePage(phys);
		return XFS_EIO;
	}
	uint8_t* old = slot->data;
	uint64_t old_phys = old ? V2P((uint64_t)old) : 0;
	slot->fsblock = fsblock;
	slot->data = page;
	slot->last_use = ++mp->data_clock;
	slot->valid = 1;
	memcpy(dst, page + off, len);
	AuReleaseSpinlock(mp->data_lock);
	if (old)
		AuPmmngrReleasePage(old_phys);
	return XFS_OK;
}

/* Copy a cached prefix; the caller can batch the rest as one disk read.
 * Bound each lock hold even when the entire run is hot. */
uint32_t XfsDataReadCached(XfsMount* mp, uint64_t fsblock, uint32_t count, void* dst) {
	if (!mp || !mp->data_pages || !mp->data_lock)
		return 0;
	uint8_t* out = dst;
	uint32_t done = 0;
	while (done < count) {
		uint32_t limit = count - done > 16 ? done + 16 : count;
		AuAcquireSpinlock(mp->data_lock);
		while (done < limit) {
			uint64_t block = fsblock + done;
			XfsDataPage* slot = &mp->data_pages[block & (XFS_DATA_CACHE_PAGES - 1U)];
			if (!slot->valid || slot->fsblock != block)
				break;
			memcpy(out + (size_t)done * XFS_BLOCK_SIZE, slot->data, XFS_BLOCK_SIZE);
			slot->last_use = ++mp->data_clock;
			done++;
		}
		AuReleaseSpinlock(mp->data_lock);
		if (done < limit)
			break;
	}
	return done;
}

void XfsDataInvalidate(XfsMount* mp, uint64_t fsblock, uint32_t count) {
	if (!mp || !mp->data_pages || !mp->data_lock)
		return;
	/* Hold the cache lock only while detaching slots. Release their pages
	 * outside the lock and bound both the batch and stack use. */
	while (count) {
		uint8_t* old[32];
		uint32_t n = count < 32 ? count : 32;
		uint32_t detached = 0;
		AuAcquireSpinlock(mp->data_lock);
		mp->data_generation++;
		for (uint32_t i = 0; i < n; i++, fsblock++) {
			XfsDataPage* slot = &mp->data_pages[fsblock & (XFS_DATA_CACHE_PAGES - 1U)];
			if (slot->valid && slot->fsblock == fsblock) {
				old[detached++] = slot->data;
				memset(slot, 0, sizeof(*slot));
			}
		}
		AuReleaseSpinlock(mp->data_lock);
		for (uint32_t i = 0; i < detached; i++) {
			if (old[i])
				AuPmmngrReleasePage(V2P((uint64_t)old[i]));
		}
		count -= n;
	}
}

void XfsDataCacheClear(XfsMount* mp) {
	if (!mp || !mp->data_pages || !mp->data_lock)
		return;
	AuAcquireSpinlock(mp->data_lock);
	mp->data_generation++;
	for (uint32_t i = 0; i < XFS_DATA_CACHE_PAGES; i++) {
		XfsDataPage* p = &mp->data_pages[i];
		if (p->data)
			AuPmmngrReleasePage(V2P((uint64_t)p->data));
		memset(p, 0, sizeof(*p));
	}
	mp->data_clock = 0;
	AuReleaseSpinlock(mp->data_lock);
}

void XfsDataCacheDestroy(XfsMount* mp) {
	if (!mp || !mp->data_pages)
		return;
	XfsDataCacheClear(mp);
	kfree(mp->data_pages);
	mp->data_pages = NULL;
}

int XfsCloseFS(AuVFSNode* fsys, AuVFSNode* unused) {
	(void)unused;
	if (!fsys || !fsys->device)
		return 0;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!mp)
		return 0;

	if (mp->ino_lock && mp->inodes) {
		AuAcquireSpinlock(mp->ino_lock);
		mp->ino_generation++;
		memset(mp->inodes, 0, XFS_INODE_CACHE_SIZE * sizeof(XfsInodeCacheEntry));
		mp->ino_clock = 0;
		AuReleaseSpinlock(mp->ino_lock);
	}

	if (mp->buf_lock && mp->buffers) {
		AuAcquireSpinlock(mp->buf_lock);
		mp->buf_generation++;
		for (uint32_t i = 0; i < XFS_BUF_CACHE_SIZE; i++) {
			XfsBuffer* b = &mp->buffers[i];
			if (b->ref == 0) {
				if (b->data)
					AuPmmngrReleasePage(b->phys);
				memset(b, 0, sizeof(*b));
			} else {
				b->valid = 0;
			}
		}
		mp->buf_clock = 0;
		AuReleaseSpinlock(mp->buf_lock);
	}
	XfsDataCacheClear(mp);
	return 0;
}
