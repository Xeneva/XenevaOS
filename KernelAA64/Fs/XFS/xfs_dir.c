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
 * xfs_dir.c -- XFS v5 directory format detection, lookup, readdir.
 *
 * All four v2 directory layouts are handled: shortform in the inode literal
 * area, one-block directories with an embedded leaf, single-leaf directories,
 * and node/leaf btrees.  Directory data addresses are byte offsets divided by
 * eight, so a leaf address translates to db/off before the inode bmap maps db
 * to a filesystem block.
 */

#include <Fs/XFS/xfs.h>
#include <string.h>
#include <Drivers/uart.h>

static int xfs_uuid_eq(const uint8_t* a, const uint8_t* b) {
	return memcmp(a, b, 16) == 0;
}

static uint32_t xfs_has_ftype(XfsMount* mp) {
	return (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_FTYPE) != 0;
}

static void xfs_dir_log_error(XfsMount* mp) {
	if (!mp->dir_error_logged) {
		mp->dir_error_logged = 1;
		UARTDebugOut("[xfs]: corrupt directory block\r\n");
	}
}

static int xfs_dir_read_data(XfsMount* mp, const XfsInode* dir, uint64_t fsblock,
							 uint32_t magic, XfsBuffer** out) {
	XfsBuffer* b = XfsBufRead(mp, fsblock);
	if (!b)
		return XFS_EIO;
	struct xfs_dir3_blk_hdr* h = (struct xfs_dir3_blk_hdr*)b->data;
	if (xfs_be32(&h->magic) != magic ||
		xfs_be64(&h->blkno) != xfs_fsb_to_lba(mp, fsblock) ||
		xfs_be64(&h->owner) != dir->ino ||
		!xfs_uuid_eq(h->uuid, mp->meta_uuid) ||
		!XfsCrc32cVerify(b->data, XFS_BLOCK_SIZE, 4, xfs_le32(&h->crc))) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	*out = b;
	return XFS_OK;
}

static int xfs_dir_read_leaf(XfsMount* mp, const XfsInode* dir, uint64_t fsblock,
							 XfsBuffer** out) {
	XfsBuffer* b = XfsBufRead(mp, fsblock);
	if (!b)
		return XFS_EIO;
	uint8_t* p = b->data;
	uint16_t magic = xfs_be16(p + 8);
	if (magic != XFS_DIR3_LEAF1_MAGIC && magic != XFS_DIR3_LEAFN_MAGIC) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	if (xfs_be64(p + 16) != xfs_fsb_to_lba(mp, fsblock) ||
		xfs_be64(p + 48) != dir->ino ||
		!xfs_uuid_eq(p + 32, mp->meta_uuid) ||
		!XfsCrc32cVerify(p, XFS_BLOCK_SIZE, 12, xfs_le32(p + 12))) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	*out = b;
	return XFS_OK;
}

static int xfs_dir_read_node(XfsMount* mp, const XfsInode* dir, uint64_t fsblock,
							 XfsBuffer** out, uint16_t* level, uint16_t* count) {
	XfsBuffer* b = XfsBufRead(mp, fsblock);
	if (!b)
		return XFS_EIO;
	uint8_t* p = b->data;
	if (xfs_be16(p + 8) != XFS_DA3_NODE_MAGIC ||
		xfs_be64(p + 16) != xfs_fsb_to_lba(mp, fsblock) ||
		xfs_be64(p + 48) != dir->ino ||
		!xfs_uuid_eq(p + 32, mp->meta_uuid) ||
		!XfsCrc32cVerify(p, XFS_BLOCK_SIZE, 12, xfs_le32(p + 12))) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	uint16_t lv = xfs_be16(p + 58);
	uint16_t nr = xfs_be16(p + 56);
	if (lv == 0 || lv > 5 || nr == 0 || nr > (4096U - 64U) / 8U) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	*out = b;
	*level = lv;
	*count = nr;
	return XFS_OK;
}

static int xfs_dir_map(XfsMount* mp, const XfsInode* dir, uint64_t fileoff,
					   uint64_t* fsblock) {
	XfsExtent e;
	int rc = XfsBmbtLookup(mp, dir, fileoff, &e);
	if (rc != 0)
		return rc < 0 ? XFS_EIO : XFS_ENOENT;
	if (e.unwritten)
		return XFS_EIO;
	uint64_t lblk = fileoff / XFS_BLOCK_SIZE;
	if (lblk < e.startoff || lblk - e.startoff >= e.blockcount)
		return XFS_ENOENT;
	*fsblock = e.startblock + (lblk - e.startoff);
	return XFS_OK;
}

static int xfs_dir_data_entry_at(XfsMount* mp, const XfsInode* dir, uint64_t db,
								 uint32_t off, const char* name, int namelen,
								 uint64_t* ino, uint8_t* ftype) {
	if (db >= XFS_DIR2_LEAF_BLOCK || off < XFS_DIR3_DATA_HDR_SIZE ||
		off + 10U > XFS_BLOCK_SIZE)
		return XFS_EIO;
	uint64_t fsblock;
	int rc = xfs_dir_map(mp, dir, db * XFS_BLOCK_SIZE, &fsblock);
	if (rc != XFS_OK)
		return rc;
	XfsBuffer* b = NULL;
	rc = xfs_dir_read_data(mp, dir, fsblock, XFS_DIR3_DATA_MAGIC, &b);
	if (rc != XFS_OK)
		return rc;
	uint8_t* p = b->data;
	uint8_t nl = p[off + 8];
	uint32_t esize = xfs_round_up8(9U + nl + (xfs_has_ftype(mp) ? 1U : 0U) + 2U);
	if (nl == 0 || off + esize > XFS_BLOCK_SIZE ||
		xfs_be16(p + off + esize - 2U) != off) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	if ((int)nl != namelen || memcmp(p + off + 9U, name, (uint32_t)namelen) != 0) {
		XfsBufRelease(mp, b);
		return XFS_ENOENT;
	}
	*ino = xfs_be64(p + off);
	*ftype = xfs_has_ftype(mp) ? p[off + 9U + nl] : 0;
	XfsBufRelease(mp, b);
	return XFS_OK;
}

static int xfs_dir_leaf_lookup_at(XfsMount* mp, const XfsInode* dir,
								  uint64_t leaf_dablk, uint32_t hash,
								  const char* name, int namelen,
								  uint64_t* ino, uint8_t* ftype) {
	uint64_t fsblock;
	int rc = xfs_dir_map(mp, dir, leaf_dablk * XFS_BLOCK_SIZE, &fsblock);
	if (rc != XFS_OK)
		return rc;
	XfsBuffer* b = NULL;
	rc = xfs_dir_read_leaf(mp, dir, fsblock, &b);
	if (rc != XFS_OK)
		return rc;
	uint8_t* p = b->data;
	uint16_t count = xfs_be16(p + 56);
	uint32_t entries_end = XFS_BLOCK_SIZE;
	if (xfs_be16(p + 8) == XFS_DIR3_LEAF1_MAGIC) {
		uint32_t bestcount = xfs_be32(p + XFS_BLOCK_SIZE - 4U);
		/* Leaf best-free entries are __be16, not data-free records. */
		if (bestcount > (XFS_BLOCK_SIZE - 64U - 4U) / 2U) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		entries_end -= 4U + bestcount * 2U;
	}
	if (count > (entries_end - 64U) / 8U) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	uint32_t lo = 0, hi = count;
	while (lo < hi) {
		uint32_t mid = (lo + hi) / 2;
		uint32_t h = xfs_be32(p + 64U + mid * 8U);
		if (h < hash)
			lo = mid + 1;
		else
			hi = mid;
	}
	XfsBufRelease(mp, b);

	for (uint32_t i = lo; i < count; i++) {
		/* re-read the leaf entry from the cached block */
		b = NULL;
		rc = xfs_dir_read_leaf(mp, dir, fsblock, &b);
		if (rc != XFS_OK)
			return rc;
		uint32_t h = xfs_be32(b->data + 64U + i * 8U);
		if (h != hash) {
			XfsBufRelease(mp, b);
			break;
		}
		uint32_t addr = xfs_be32(b->data + 64U + i * 8U + 4U);
		XfsBufRelease(mp, b);
		if (!addr)
			continue;
		uint64_t byte = (uint64_t)addr << 3;
		uint32_t db = (uint32_t)(byte >> 12);
		uint32_t off = (uint32_t)(byte & 0xFFF);
		rc = xfs_dir_data_entry_at(mp, dir, db, off, name, namelen, ino, ftype);
		if (rc == XFS_OK)
			return XFS_OK;
		if (rc == XFS_EIO)
			return rc;
	}
	return XFS_ENOENT;
}

static int xfs_dir_sf_lookup(XfsMount* mp, const XfsInode* dir, const char* name,
							 int namelen, uint64_t* ino, uint8_t* ftype) {
	uint32_t fork = XfsInodeDataSize(dir);
	if (fork < 6 || dir->size > fork)
		return XFS_EIO;
	uint32_t limit = dir->size < fork ? (uint32_t)dir->size : fork;
	const uint8_t* d = dir->raw + XFS_INODE_CORE_SIZE;
	uint8_t count = d[0];
	uint8_t i8 = d[1];
	uint32_t hdr = i8 ? 10U : 6U;
	uint32_t pos = hdr;
	if (hdr > limit)
		return XFS_EIO;
	for (uint32_t i = 0; i < count; i++) {
		if (pos + 3U > limit)
			return XFS_EIO;
		uint8_t nl = d[pos];
		uint32_t need = 3U + nl + (xfs_has_ftype(mp) ? 1U : 0U) + (i8 ? 8U : 4U);
		if (nl == 0 || need > limit - pos)
			return XFS_EIO;
		const uint8_t* e = d + pos;
		if ((int)nl == namelen && memcmp(e + 3, name, (uint32_t)namelen) == 0) {
			const uint8_t* ip = e + 3 + nl + (xfs_has_ftype(mp) ? 1U : 0U);
			*ino = i8 ? xfs_be64(ip) : xfs_be32(ip);
			*ftype = xfs_has_ftype(mp) ? e[3 + nl] : 0;
			return XFS_OK;
		}
		pos += need;
	}
	return XFS_ENOENT;
}

static int xfs_dir_block_lookup(XfsMount* mp, const XfsInode* dir, const char* name,
								int namelen, uint64_t* ino, uint8_t* ftype) {
	uint64_t fsblock;
	int rc = xfs_dir_map(mp, dir, 0, &fsblock);
	if (rc != XFS_OK)
		return rc;
	XfsBuffer* b = NULL;
	rc = xfs_dir_read_data(mp, dir, fsblock, XFS_DIR3_BLOCK_MAGIC, &b);
	if (rc != XFS_OK)
		return rc;
	uint8_t* p = b->data;
	uint32_t count = xfs_be32(p + 4088);
	if (count > (4088U - 64U) / 8U) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	uint32_t data_end = 4088U - count * 8U;
	uint32_t pos = 64;
	while (pos + 6U <= data_end) {
		uint16_t tag = xfs_be16(p + pos);
		if (tag == XFS_DIR2_DATA_FREE_TAG) {
			uint16_t len = xfs_be16(p + pos + 2);
			if (len < 8U || pos + len > data_end) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			pos += xfs_round_up8(len);
			continue;
		}
		if (pos + 9U > data_end) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		uint8_t nl = p[pos + 8];
		uint32_t esize = xfs_round_up8(9U + nl + (xfs_has_ftype(mp) ? 1U : 0U) + 2U);
		if (nl == 0 || pos + esize > data_end ||
			xfs_be16(p + pos + esize - 2U) != pos) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
		if ((int)nl == namelen && memcmp(p + pos + 9U, name, (uint32_t)namelen) == 0) {
			*ino = xfs_be64(p + pos);
			*ftype = xfs_has_ftype(mp) ? p[pos + 9U + nl] : 0;
			XfsBufRelease(mp, b);
			return XFS_OK;
		}
		pos += esize;
	}
	XfsBufRelease(mp, b);
	return XFS_ENOENT;
}

static int xfs_dir_linear_lookup(XfsMount* mp, const XfsInode* dir,
								 const char* name, int namelen,
								 uint64_t* ino, uint8_t* ftype) {
	uint64_t max_blocks = (dir->size + XFS_BLOCK_SIZE - 1U) / XFS_BLOCK_SIZE;
	if (max_blocks > XFS_DIR2_LEAF_BLOCK)
		max_blocks = XFS_DIR2_LEAF_BLOCK;
	for (uint32_t db = 0; db < max_blocks; db++) {
		uint64_t fsblock;
		int rc = xfs_dir_map(mp, dir, (uint64_t)db * XFS_BLOCK_SIZE, &fsblock);
		if (rc == XFS_ENOENT)
			break;
		if (rc != XFS_OK)
			return rc;
		XfsBuffer* b = NULL;
		rc = xfs_dir_read_data(mp, dir, fsblock, XFS_DIR3_DATA_MAGIC, &b);
		if (rc != XFS_OK)
			return rc;
		uint8_t* p = b->data;
		uint32_t pos = 64;
		while (pos + 6U <= XFS_BLOCK_SIZE) {
			uint16_t tag = xfs_be16(p + pos);
			if (tag == XFS_DIR2_DATA_FREE_TAG) {
				uint16_t len = xfs_be16(p + pos + 2);
				if (len < 8U || pos + len > XFS_BLOCK_SIZE) {
					XfsBufRelease(mp, b);
					return XFS_EIO;
				}
				pos += xfs_round_up8(len);
				continue;
			}
			if (pos + 9U > XFS_BLOCK_SIZE) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			uint8_t nl = p[pos + 8];
			uint32_t esize = xfs_round_up8(9U + nl + (xfs_has_ftype(mp) ? 1U : 0U) + 2U);
			if (nl == 0 || pos + esize > XFS_BLOCK_SIZE ||
				xfs_be16(p + pos + esize - 2U) != pos) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			if ((int)nl == namelen && memcmp(p + pos + 9U, name, (uint32_t)namelen) == 0) {
				*ino = xfs_be64(p + pos);
				*ftype = xfs_has_ftype(mp) ? p[pos + 9U + nl] : 0;
				XfsBufRelease(mp, b);
				return XFS_OK;
			}
			pos += esize;
		}
		XfsBufRelease(mp, b);
	}
	return XFS_ENOENT;
}

int XfsDirFormatGet(XfsMount* mp, const XfsInode* inode, XfsDirFormat* fmt) {
	if (!mp || !inode || !fmt)
		return XFS_EINVAL;
	if (inode->format == XFS_DINODE_FMT_LOCAL) {
		*fmt = XFS_DIR_FMT_SF;
		return XFS_OK;
	}
	uint64_t eof = 0;
	int rc = XfsBmapLastOffset(mp, inode, &eof);
	if (rc != XFS_OK)
		return rc;
	if (eof == 1) {
		if (inode->size != XFS_BLOCK_SIZE)
			return XFS_EIO;
		*fmt = XFS_DIR_FMT_BLOCK;
	} else if (eof == (uint64_t)XFS_DIR2_LEAF_BLOCK + 1U) {
		*fmt = XFS_DIR_FMT_LEAF;
	} else {
		*fmt = XFS_DIR_FMT_NODE;
	}
	return XFS_OK;
}

static int xfs_dir_lookup_raw(XfsMount* mp, const XfsInode* dir,
							  const char* name, int namelen,
							  uint64_t* ino, uint8_t* ftype) {
	XfsDirFormat fmt;
	int rc = XfsDirFormatGet(mp, dir, &fmt);
	if (rc != XFS_OK)
		return rc;
	if (fmt == XFS_DIR_FMT_SF)
		return xfs_dir_sf_lookup(mp, dir, name, namelen, ino, ftype);
	if (fmt == XFS_DIR_FMT_BLOCK)
		return xfs_dir_block_lookup(mp, dir, name, namelen, ino, ftype);

	uint32_t hash = xfs_dir_hash(name, namelen);
	if (fmt == XFS_DIR_FMT_LEAF) {
		rc = xfs_dir_leaf_lookup_at(mp, dir, XFS_DIR2_LEAF_BLOCK, hash,
									name, namelen, ino, ftype);
	} else {
		uint64_t dablk = XFS_DIR2_LEAF_BLOCK;
		uint32_t expected = 0;
		uint8_t have_expected = 0;
		int resolved = 0;
		rc = XFS_ENOENT;
		for (uint32_t depth = 0; depth <= 5; depth++) {
			uint64_t fsblock;
			rc = xfs_dir_map(mp, dir, dablk * XFS_BLOCK_SIZE, &fsblock);
			if (rc != XFS_OK)
				return rc;
			XfsBuffer* b = XfsBufRead(mp, fsblock);
			if (!b)
				return XFS_EIO;
			uint16_t magic = xfs_be16(b->data + 8);
			if (magic == XFS_DIR3_LEAF1_MAGIC || magic == XFS_DIR3_LEAFN_MAGIC) {
				XfsBufRelease(mp, b);
				if (have_expected && expected != 0)
					return XFS_EIO;
				rc = xfs_dir_leaf_lookup_at(mp, dir, dablk, hash, name,
											namelen, ino, ftype);
				resolved = 1;
				break;
			}
			if (magic != XFS_DA3_NODE_MAGIC) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			uint16_t level = 0, count = 0;
			XfsBufRelease(mp, b);
			rc = xfs_dir_read_node(mp, dir, fsblock, &b, &level, &count);
			if (rc != XFS_OK)
				return rc;
			if (have_expected && level != expected) {
				XfsBufRelease(mp, b);
				return XFS_EIO;
			}
			uint16_t idx = count ? (uint16_t)(count - 1U) : 0;
			for (uint16_t i = 0; i < count; i++) {
				if (xfs_be32(b->data + 64U + i * 8U) >= hash) {
					idx = i;
					break;
				}
			}
			uint32_t child = xfs_be32(b->data + 64U + idx * 8U + 4U);
			uint16_t next_level = xfs_be16(b->data + 58);
			XfsBufRelease(mp, b);
			expected = (uint16_t)(next_level - 1U);
			have_expected = 1;
			dablk = child;
			if (next_level == 1) {
				rc = xfs_dir_leaf_lookup_at(mp, dir, dablk, hash, name,
											namelen, ino, ftype);
				resolved = 1;
				break;
			}
		}
		if (!resolved && rc == XFS_OK)
			rc = XFS_EIO;
	}
	if (rc == XFS_ENOENT)
		rc = xfs_dir_linear_lookup(mp, dir, name, namelen, ino, ftype);
	return rc;
}

int XfsDirLookup(XfsMount* mp, const XfsInode* dir, const char* name, int namelen,
				 uint64_t* ino, uint8_t* ftype) {
	if (!mp || !dir || !name || namelen <= 0 || namelen > 255 || !ino || !ftype)
		return XFS_EINVAL;
	if (namelen == 1 && name[0] == '.') {
		*ino = dir->ino;
		*ftype = XFS_DIR3_FT_DIR;
		return XFS_OK;
	}
	if (namelen == 2 && name[0] == '.' && name[1] == '.') {
		int rc = XfsDirParent(mp, dir, ino);
		if (rc == XFS_OK)
			*ftype = XFS_DIR3_FT_DIR;
		return rc;
	}
	return xfs_dir_lookup_raw(mp, dir, name, namelen, ino, ftype);
}

int XfsDirParent(XfsMount* mp, const XfsInode* dir, uint64_t* parent) {
	if (!mp || !dir || !parent)
		return XFS_EINVAL;
	if (dir->ino == mp->rootino) {
		*parent = mp->rootino;
		return XFS_OK;
	}
	if (dir->format == XFS_DINODE_FMT_LOCAL) {
		const uint8_t* d = dir->raw + XFS_INODE_CORE_SIZE;
		uint32_t fork = XfsInodeDataSize(dir);
		if (fork < 2)
			return XFS_EIO;
		uint8_t i8 = d[1];
		uint32_t hdr = i8 ? 10U : 6U;
		if (fork < hdr || dir->size < hdr || dir->size > fork)
			return XFS_EIO;
		*parent = i8 ? xfs_be64(d + 2) : xfs_be32(d + 2);
		if (!*parent)
			return XFS_EIO;
		return XFS_OK;
	}
	uint8_t ftype = 0;
	int rc = xfs_dir_lookup_raw(mp, dir, "..", 2, parent, &ftype);
	if (rc == XFS_ENOENT) {
		xfs_dir_log_error(mp);
		return XFS_EIO;
	}
	return rc;
}

int XfsDirEntryType(XfsMount* mp, uint8_t ftype, uint64_t ino, uint16_t* mode) {
	if (!mp || !mode)
		return XFS_EINVAL;
	switch (ftype) {
	case XFS_DIR3_FT_REG_FILE: *mode = XFS_S_IFREG; return XFS_OK;
	case XFS_DIR3_FT_DIR:      *mode = XFS_S_IFDIR; return XFS_OK;
	case XFS_DIR3_FT_SYMLINK:  *mode = XFS_S_IFLNK; return XFS_OK;
	case XFS_DIR3_FT_CHRDEV:   *mode = 0020000; return XFS_OK;
	case XFS_DIR3_FT_BLKDEV:   *mode = 0060000; return XFS_OK;
	case XFS_DIR3_FT_FIFO:     *mode = 0010000; return XFS_OK;
	case XFS_DIR3_FT_SOCK:     *mode = 0140000; return XFS_OK;
	case XFS_DIR3_FT_WHT:      *mode = 0; return XFS_OK;
	case XFS_DIR3_FT_UNKNOWN:
		break;
	default:
		return XFS_EIO;
	}
	XfsInode inode;
	int rc = XfsInodeGet(mp, ino, &inode);
	if (rc != XFS_OK)
		return rc;
	*mode = inode.mode & XFS_S_IFMT;
	return XFS_OK;
}

static void xfs_dir_entry_name(AuDirectoryEntry* entry, const char* name, int len,
							   uint64_t ino, uint16_t mode, uint64_t size) {
	memset(entry->filename, 0, sizeof(entry->filename));
	int n = len > 31 ? 31 : len;
	memcpy(entry->filename, name, (uint32_t)n);
	entry->filename[n] = 0;
	if ((mode & XFS_S_IFMT) == XFS_S_IFDIR)
		entry->flags = FS_FLAG_DIRECTORY;
	else
		entry->flags = FS_FLAG_GENERAL;
	entry->size = (int)(size > 0x7FFFFFFFULL ? 0x7FFFFFFFULL : size);
	entry->date = 0;
	entry->time = 0;
}

static void xfs_dir_fill_child(XfsMount* mp, AuDirectoryEntry* entry,
							   const char* name, int len, uint64_t ino) {
	XfsInode child;
	uint16_t mode = 0;
	uint64_t size = 0;
	if (XfsInodeGet(mp, ino, &child) == XFS_OK) {
		mode = child.mode;
		if ((mode & XFS_S_IFMT) == XFS_S_IFREG || (mode & XFS_S_IFMT) == XFS_S_IFLNK)
			size = child.size;
	} else {
		mode = 0;
	}
	xfs_dir_entry_name(entry, name, len, ino, mode, size);
}

static int xfs_dir_sf_readdir(XfsMount* mp, const XfsInode* dir,
							  AuDirectoryEntry* entry) {
	uint32_t fork = XfsInodeDataSize(dir);
	if (fork < 2)
		goto corrupt;
	const uint8_t* d = dir->raw + XFS_INODE_CORE_SIZE;
	uint8_t count = d[0];
	uint8_t i8 = d[1];
	uint32_t hdr = i8 ? 10U : 6U;
	if (fork < hdr || dir->size < hdr || dir->size > fork)
		goto corrupt;
	uint32_t limit = (uint32_t)dir->size;
	uint32_t cursor = (uint32_t)entry->index;
	if (cursor > (uint32_t)count + 1U) {
		entry->index = -1;
		return -1;
	}
	if (cursor == 0) {
		xfs_dir_entry_name(entry, ".", 1, dir->ino, XFS_S_IFDIR, 0);
		entry->index = 1;
		return 0;
	}
	if (cursor == 1) {
		uint64_t parent = i8 ? xfs_be64(d + 2) : xfs_be32(d + 2);
		xfs_dir_entry_name(entry, "..", 2, parent, XFS_S_IFDIR, 0);
		entry->index = 2;
		return 0;
	}
	uint32_t pos = hdr;
	for (uint32_t i = 2; i <= cursor; i++) {
		if (pos + 3U > limit)
			goto corrupt;
		uint8_t nl = d[pos];
		uint32_t need = 3U + nl + (xfs_has_ftype(mp) ? 1U : 0U) + (i8 ? 8U : 4U);
		if (nl == 0 || need > limit - pos)
			goto corrupt;
		if (i == cursor) {
			const uint8_t* ip = d + pos + 3 + nl + (xfs_has_ftype(mp) ? 1U : 0U);
			uint64_t ino = i8 ? xfs_be64(ip) : xfs_be32(ip);
			xfs_dir_fill_child(mp, entry, (const char*)d + pos + 3, nl, ino);
			entry->index = (int)cursor + 1;
			return 0;
		}
		pos += need;
	}
corrupt:
	xfs_dir_log_error(mp);
	entry->index = -1;
	return -1;
}

static int xfs_dir_data_readdir(XfsMount* mp, const XfsInode* dir,
								AuVFSNode* dirnode, AuDirectoryEntry* entry) {
	if (dir->format == XFS_DINODE_FMT_LOCAL)
		return xfs_dir_sf_readdir(mp, dir, entry);

	XfsDirFormat fmt;
	if (XfsDirFormatGet(mp, dir, &fmt) != XFS_OK)
		goto corrupt;

	if (fmt == XFS_DIR_FMT_BLOCK) {
		uint32_t pos = (uint32_t)dirnode->pos;
		if (!pos)
			pos = 64;
		uint64_t fsblock;
		if (xfs_dir_map(mp, dir, 0, &fsblock) != XFS_OK)
			goto corrupt;
		XfsBuffer* b = NULL;
		if (xfs_dir_read_data(mp, dir, fsblock, XFS_DIR3_BLOCK_MAGIC, &b) != XFS_OK)
			goto corrupt;
		uint32_t count = xfs_be32(b->data + 4088);
		if (count > (4088U - 64U) / 8U) {
			XfsBufRelease(mp, b);
			goto corrupt;
		}
		if (pos & 7U) {
			XfsBufRelease(mp, b);
			goto corrupt;
		}
		uint32_t data_end = 4088U - count * 8U;
		while (pos + 2U <= data_end) {
			uint16_t tag = xfs_be16(b->data + pos);
			if (tag == XFS_DIR2_DATA_FREE_TAG) {
				uint16_t len = xfs_be16(b->data + pos + 2);
				if (len < 8U || pos + len > data_end) {
					XfsBufRelease(mp, b);
					goto corrupt;
				}
				pos += xfs_round_up8(len);
				continue;
			}
			if (pos + 9U > data_end) {
				XfsBufRelease(mp, b);
				goto corrupt;
			}
			uint8_t nl = b->data[pos + 8];
			uint32_t esize = xfs_round_up8(9U + nl + (xfs_has_ftype(mp) ? 1U : 0U) + 2U);
			if (nl == 0 || pos + esize > data_end ||
				xfs_be16(b->data + pos + esize - 2U) != pos) {
				XfsBufRelease(mp, b);
				goto corrupt;
			}
			uint64_t ino = xfs_be64(b->data + pos);
			xfs_dir_fill_child(mp, entry, (const char*)b->data + pos + 9, nl, ino);
			dirnode->pos = pos + esize;
			dirnode->current = 0;
			entry->index++;
			XfsBufRelease(mp, b);
			return 0;
		}
		dirnode->pos = data_end;
		XfsBufRelease(mp, b);
		entry->index = -1;
		return -1;
	}

	uint32_t db = (uint32_t)dirnode->current;
	uint32_t pos = (uint32_t)dirnode->pos;
	if (!pos)
		pos = 64;
	if (pos & 7U)
		goto corrupt;
	uint64_t max_blocks = (dir->size + XFS_BLOCK_SIZE - 1U) / XFS_BLOCK_SIZE;
	if (max_blocks > XFS_DIR2_LEAF_BLOCK)
		max_blocks = XFS_DIR2_LEAF_BLOCK;
	for (;;) {
		if (db >= max_blocks) {
			dirnode->current = db;
			dirnode->pos = pos;
			entry->index = -1;
			return -1;
		}
		if (pos >= XFS_BLOCK_SIZE) {
			db++;
			pos = 64;
			continue;
		}
		uint64_t fsblock;
		int rc = xfs_dir_map(mp, dir, (uint64_t)db * XFS_BLOCK_SIZE, &fsblock);
		if (rc == XFS_ENOENT) {
			dirnode->current = db;
			dirnode->pos = pos;
			entry->index = -1;
			return -1;
		}
		if (rc != XFS_OK)
			goto corrupt;
		XfsBuffer* b = NULL;
		rc = xfs_dir_read_data(mp, dir, fsblock, XFS_DIR3_DATA_MAGIC, &b);
		if (rc != XFS_OK)
			goto corrupt;
		while (pos + 2U <= XFS_BLOCK_SIZE) {
			uint16_t tag = xfs_be16(b->data + pos);
			if (tag == XFS_DIR2_DATA_FREE_TAG) {
				if (pos + 6U > XFS_BLOCK_SIZE) {
					XfsBufRelease(mp, b);
					goto corrupt;
				}
				uint16_t len = xfs_be16(b->data + pos + 2);
				if (len < 8U || pos + len > XFS_BLOCK_SIZE) {
					XfsBufRelease(mp, b);
					goto corrupt;
				}
				pos += xfs_round_up8(len);
				continue;
			}
			if (pos + 9U > XFS_BLOCK_SIZE) {
				XfsBufRelease(mp, b);
				goto corrupt;
			}
			uint8_t nl = b->data[pos + 8];
			uint32_t esize = xfs_round_up8(9U + nl + (xfs_has_ftype(mp) ? 1U : 0U) + 2U);
			if (nl == 0 || pos + esize > XFS_BLOCK_SIZE ||
				xfs_be16(b->data + pos + esize - 2U) != pos) {
				XfsBufRelease(mp, b);
				goto corrupt;
			}
			uint64_t ino = xfs_be64(b->data + pos);
			xfs_dir_fill_child(mp, entry, (const char*)b->data + pos + 9, nl, ino);
			dirnode->current = db;
			dirnode->pos = pos + esize;
			entry->index++;
			XfsBufRelease(mp, b);
			return 0;
		}
		XfsBufRelease(mp, b);
		db++;
		pos = 64;
	}
corrupt:
	xfs_dir_log_error(mp);
	entry->index = -1;
	return -1;
}

int XfsDirReadDir(XfsMount* mp, const XfsInode* dir, AuVFSNode* dirnode,
				  AuDirectoryEntry* entry) {
	if (!mp || !dir || !dirnode || !entry)
		return XFS_EINVAL;
	return xfs_dir_data_readdir(mp, dir, dirnode, entry) == 0 ? XFS_OK : XFS_EIO;
}
