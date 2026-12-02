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
 * xfs.h -- in-core XFS read-only mount state and driver entry points.
 */

#ifndef __XFS_H__
#define __XFS_H__

#include <stdint.h>
#include <Fs/vdisk.h>
#include <Sync/spinlock.h>
#include <Fs/XFS/xfs_format.h>

#define XFS_BUF_CACHE_SIZE      32U
#define XFS_INODE_CACHE_SIZE    128U
#define XFS_DATA_CACHE_PAGES    16384U  /* 64 MiB of file data */
#define XFS_PATH_MAX            1024U
#define XFS_PATH_BUF            (XFS_PATH_MAX + 1U)
#define XFS_SYMLINK_MAX         1024U
#define XFS_SYMLINK_MAX_DEPTH   8U

#define XFS_OK                  0
#define XFS_ENOENT              (-2)
#define XFS_EIO                 (-5)
#define XFS_ENOMEM              (-12)
#define XFS_EINVAL              (-22)
#define XFS_ENOTDIR             (-20)
#define XFS_ERANGE              (-34)
#define XFS_ENOSPC              (-28)
#define XFS_EROOTCRC            (-100)
#define XFS_EINOBT              (-101)
#define XFS_ESTATE              (-102) /* metadata write may have landed */

typedef struct {
	uint64_t fsblock;
	uint8_t* data;
	uint64_t phys;
	uint32_t ref;
	uint64_t last_use;
	uint8_t valid;
	uint8_t stale;
} XfsBuffer;

typedef struct {
	uint64_t ino;
	uint8_t raw[XFS_INODE_SIZE];
	uint64_t last_use;
	uint8_t valid;
} XfsInodeCacheEntry;

typedef struct {
	uint64_t fsblock;
	uint8_t* data;
	uint64_t last_use;
	uint8_t valid;
} XfsDataPage;

typedef struct {
	uint64_t ino;
	uint8_t raw[XFS_INODE_SIZE];
	uint16_t mode;
	uint8_t version;
	uint8_t format;
	uint32_t uid;
	uint32_t gid;
	uint32_t nlink;
	uint64_t size;
	uint64_t flags;
	uint64_t flags2;
	uint64_t nextents;
	uint32_t anextents;
	uint8_t forkoff;
} XfsInode;

typedef enum {
	XFS_DIR_FMT_SF = 0,
	XFS_DIR_FMT_BLOCK,
	XFS_DIR_FMT_LEAF,
	XFS_DIR_FMT_NODE
} XfsDirFormat;

typedef struct {
	AuVDisk* vdisk;
	uint32_t block_size;
	uint32_t sector_size;
	uint32_t inode_size;
	uint32_t inopblog;
	uint32_t agblklog;
	uint32_t agblocks;
	uint32_t agcount;
	uint64_t dblocks;
	uint64_t logstart;
	uint32_t logblocks;
	uint64_t rootino;
	uint32_t features_ro_compat;
	uint32_t features_incompat;
	uint32_t features_compat;
	uint16_t qflags;
	uint8_t uuid[16];
	uint8_t meta_uuid[16];
	uint8_t label[13];
	uint8_t write_rejected_logged;
	uint8_t write_frozen;
	uint8_t read_error_logged;
	uint8_t dir_error_logged;
	uint8_t inobt_error_logged;
	Spinlock* buf_lock;
	Spinlock* ino_lock;
	Spinlock* data_lock;
	Spinlock* meta_lock;
	volatile uint8_t meta_busy;
	XfsBuffer* buffers;
	XfsInodeCacheEntry* inodes;
	XfsDataPage* data_pages;
	uint64_t buf_clock;
	uint64_t ino_clock;
	uint64_t data_clock;
	uint32_t buf_generation;
	uint32_t data_generation;
	uint32_t ino_generation;
} XfsMount;

typedef struct {
	char cur[XFS_PATH_BUF];
	char next[XFS_PATH_BUF];
	XfsInode ino;
} XfsPathCtx;

/* XFS filesystem block numbers are AG-relative values:
 *     fsb = (agno << agblklog) | agbno
 * not agno * agblocks + agbno.  These helpers are the only valid way to
 * turn an on-disk fsblock into a byte/sector address; AG sizes are not
 * necessarily powers of two (e.g. a 400 MiB image has 25600-block AGs). */
static inline uint32_t xfs_ag_length(const XfsMount* mp, uint32_t agno) {
	uint64_t start = (uint64_t)agno * mp->agblocks;
	if (start >= mp->dblocks)
		return 0;
	uint64_t left = mp->dblocks - start;
	return left < mp->agblocks ? (uint32_t)left : mp->agblocks;
}

static inline uint64_t xfs_agb_to_fsb(const XfsMount* mp, uint32_t agno,
									  uint32_t agbno) {
	return ((uint64_t)agno << mp->agblklog) | agbno;
}

static inline uint32_t xfs_fsb_agno(const XfsMount* mp, uint64_t fsb) {
	uint64_t agno = fsb >> mp->agblklog;
	/* A high-bit bmbt pointer must not alias a valid AG through a cast. */
	return agno >= mp->agcount ? UINT32_MAX : (uint32_t)agno;
}

static inline uint32_t xfs_fsb_agbno(const XfsMount* mp, uint64_t fsb) {
	return (uint32_t)(fsb & (((uint64_t)1 << mp->agblklog) - 1));
}

static inline int xfs_fsb_valid(const XfsMount* mp, uint64_t fsb,
								uint64_t count) {
	uint32_t agno = xfs_fsb_agno(mp, fsb);
	uint32_t agbno = xfs_fsb_agbno(mp, fsb);
	if (agno >= mp->agcount)
		return 0;
	uint32_t aglen = xfs_ag_length(mp, agno);
	return agbno < aglen && count <= (uint64_t)aglen - agbno;
}

/* File data may not target AG headers or the internal log.  This is a
 * write-side check: metadata reads still use xfs_fsb_valid(). */
static inline int xfs_data_fsb_writable(const XfsMount* mp, uint64_t fsb,
										uint64_t count) {
	if (!mp || !xfs_fsb_valid(mp, fsb, count))
		return 0;
	uint32_t agbno = xfs_fsb_agbno(mp, fsb);
	if (agbno == 0 || agbno + count > mp->agblocks)
		return 0;
	if (fsb < mp->logstart + mp->logblocks && fsb + count > mp->logstart)
		return 0;
	return 1;
}

/* Linear data-device block, then the 512-byte LBA fed to AuVDiskRead. */
static inline uint64_t xfs_fsb_to_block(const XfsMount* mp, uint64_t fsb) {
	uint32_t agno = xfs_fsb_agno(mp, fsb);
	uint32_t agbno = xfs_fsb_agbno(mp, fsb);
	return (uint64_t)agno * mp->agblocks + agbno;
}

static inline uint64_t xfs_fsb_to_lba(const XfsMount* mp, uint64_t fsb) {
	return xfs_fsb_to_block(mp, fsb) * 8ULL;
}

/* xfs_buf.c */
XfsBuffer* XfsBufRead(XfsMount* mp, uint64_t fsblock);
void XfsBufRelease(XfsMount* mp, XfsBuffer* buf);
void XfsBufInvalidate(XfsMount* mp, uint64_t fsblock);
int XfsReadSectors(XfsMount* mp, uint64_t lba, uint32_t count, void* data);
int XfsDataRead(XfsMount* mp, uint64_t fsblock, uint32_t off, void* dst,
				uint32_t len);
void XfsDataInvalidate(XfsMount* mp, uint64_t fsblock, uint32_t count);
uint32_t XfsDataReadCached(XfsMount* mp, uint64_t fsblock, uint32_t count, void* dst);
void XfsDataCacheClear(XfsMount* mp);
void XfsDataCacheDestroy(XfsMount* mp);
int XfsCloseFS(AuVFSNode* fsys, AuVFSNode* unused);

/* xfs_mount.c */
AuVFSNode* XfsInitialise(AuVDisk* vdisk, char* mountname);

/* xfs_btree.c */
int XfsValidateShortBtree(XfsMount* mp, XfsBuffer* buf, uint64_t fsblock,
						  uint32_t expected_magic, uint32_t owner, uint16_t* level,
						  uint16_t* numrecs, uint16_t* maxrecs);
int XfsValidateLongBtree(XfsMount* mp, XfsBuffer* buf, uint64_t fsblock,
						 uint64_t expected_owner, uint16_t* level, uint16_t* numrecs,
						 uint16_t* maxrecs);
int XfsInobtLookup(XfsMount* mp, uint32_t agno, uint32_t agino,
				   uint8_t* allocated, uint8_t* hole);
int XfsBmbtLookup(XfsMount* mp, const XfsInode* inode, uint64_t fileoff,
				  XfsExtent* out);
int XfsBmapLastOffset(XfsMount* mp, const XfsInode* inode, uint64_t* eof);

/* xfs_inode.c */
int XfsInodeGet(XfsMount* mp, uint64_t ino, XfsInode* out);
int XfsInodeReadRaw(XfsMount* mp, uint64_t ino, uint8_t* raw);
int XfsInodeWriteRaw(XfsMount* mp, uint64_t ino, const uint8_t* raw);
int XfsCreateInSf(XfsMount* mp, uint64_t parent_ino, const XfsInode* parent,
				  const char* name, int namelen, uint64_t* new_ino);
uint32_t XfsInodeDataSize(const XfsInode* inode);
uint8_t* XfsInodeDataPtr(XfsInode* inode);
int XfsInodeReadBlock(XfsMount* mp, uint64_t fsblock, uint8_t* page);

/* xfs_dir.c */
int XfsDirFormatGet(XfsMount* mp, const XfsInode* inode, XfsDirFormat* fmt);
int XfsDirLookup(XfsMount* mp, const XfsInode* dir, const char* name, int namelen,
				 uint64_t* ino, uint8_t* ftype);
int XfsDirParent(XfsMount* mp, const XfsInode* dir, uint64_t* parent);
int XfsDirEntryType(XfsMount* mp, uint8_t ftype, uint64_t ino, uint16_t* mode);
int XfsDirReadDir(XfsMount* mp, const XfsInode* dir, AuVFSNode* dirnode,
				  AuDirectoryEntry* entry);

/* xfs_vfs.c */
int XfsReadLink(XfsMount* mp, const XfsInode* inode, char* buf, uint32_t buflen);
AuVFSNode* XfsOpen(AuVFSNode* fsys, char* path);
AuVFSNode* XfsOpenDir(AuVFSNode* fsys, char* path);
AuVFSNode* XfsCreateFile(AuVFSNode* fsys, char* path);
size_t XfsRead(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer,
			   uint32_t length);
size_t XfsReadUser(AuVFSNode* fsys, AuVFSNode* file, void* dst, size_t length);
size_t XfsReadBlock(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer);
int XfsReadDir(AuVFSNode* fsys, AuVFSNode* dir, AuDirectoryEntry* entry);
size_t XfsGetBlockFor(AuVFSNode* fsys, AuVFSNode* file, uint64_t offset);
int XfsRefreshStatus(AuVFSNode* fsys, AuVFSNode* file);
int XfsRevalidate(AuVFSNode* fsys);
size_t XfsWrite(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer,
				uint32_t length);

/* xfs_log.c */
int XfsLogIsClean(XfsMount* mp, uint8_t* clean);

#endif
