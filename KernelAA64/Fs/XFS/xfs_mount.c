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
 * xfs_mount.c -- XFS v5 superblock/AG validation and VFS registration.
 *
 * This is deliberately fail-closed: every field that changes how bytes are
 * interpreted is checked before it is used, and unsupported formats produce
 * one specific mount-failed line instead of a partial mount.
 */

#include <Fs/XFS/xfs.h>
#include <Fs/fsprobe.h>
#include <Fs/vfs.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <string.h>
#include <Drivers/uart.h>

static int xfs_uuid_eq(const uint8_t* a, const uint8_t* b) {
	return memcmp(a, b, 16) == 0;
}

static void xfs_free_mount(XfsMount* mp) {
	if (!mp)
		return;
	if (mp->buffers) {
		for (uint32_t i = 0; i < XFS_BUF_CACHE_SIZE; i++) {
			if (mp->buffers[i].data)
				AuPmmngrReleasePage(mp->buffers[i].phys);
		}
		kfree(mp->buffers);
	}
	if (mp->inodes)
		kfree(mp->inodes);
	XfsDataCacheDestroy(mp);
	if (mp->buf_lock)
		AuDeleteSpinlock(mp->buf_lock);
	if (mp->ino_lock)
		AuDeleteSpinlock(mp->ino_lock);
	if (mp->data_lock)
		AuDeleteSpinlock(mp->data_lock);
	if (mp->meta_lock)
		AuDeleteSpinlock(mp->meta_lock);
	kfree(mp);
}

static int xfs_validate_ag(XfsMount* mp, uint32_t agno, int require_all) {
	uint64_t fsblock = xfs_agb_to_fsb(mp, agno, 0);
	uint32_t aglen = xfs_ag_length(mp, agno);
	if (!aglen)
		return XFS_EIO;

	XfsBuffer* b = XfsBufRead(mp, fsblock);
	if (!b)
		return XFS_EIO;

	uint8_t* p = b->data;
	struct xfs_agf* agf = (struct xfs_agf*)(p + 512);
	struct xfs_agi* agi = (struct xfs_agi*)(p + 1024);
	struct xfs_agfl* agfl = (struct xfs_agfl*)(p + 1536);
	int rc = XFS_OK;

	if (xfs_be32(&agf->agf_magicnum) != XFS_AGF_MAGIC ||
		xfs_be32(&agf->agf_versionnum) != 1 ||
		xfs_be32(&agf->agf_seqno) != agno ||
		xfs_be32(&agf->agf_length) != aglen ||
		!XfsCrc32cVerify(p + 512, 512, 216, xfs_le32(&agf->agf_crc)) ||
		!xfs_uuid_eq(agf->agf_uuid, mp->meta_uuid)) {
		rc = XFS_EIO;
		goto out;
	}

	if (xfs_be32(&agi->agi_magicnum) != XFS_AGI_MAGIC ||
		xfs_be32(&agi->agi_versionnum) != 1 ||
		xfs_be32(&agi->agi_seqno) != agno ||
		xfs_be32(&agi->agi_length) != aglen ||
		!XfsCrc32cVerify(p + 1024, 512, 312, xfs_le32(&agi->agi_crc)) ||
		!xfs_uuid_eq(agi->agi_uuid, mp->meta_uuid)) {
		rc = XFS_EIO;
		goto out;
	}

	if (require_all) {
		if (xfs_be32(&agfl->agfl_magicnum) != XFS_AGFL_MAGIC ||
			xfs_be32(&agfl->agfl_seqno) != agno ||
			!XfsCrc32cVerify(p + 1536, 512, 32, xfs_le32(&agfl->agfl_crc)) ||
			!xfs_uuid_eq(agfl->agfl_uuid, mp->meta_uuid)) {
			rc = XFS_EIO;
			goto out;
		}
	}

	uint32_t agf_roots[3] = {
		xfs_be32(&agf->agf_bno_root),
		xfs_be32(&agf->agf_cnt_root),
		xfs_be32(&agf->agf_rmap_root)
	};
	uint32_t agf_levels[3] = {
		xfs_be32(&agf->agf_bno_level),
		xfs_be32(&agf->agf_cnt_level),
		xfs_be32(&agf->agf_rmap_level)
	};
	for (int i = 0; i < 3; i++) {
		if (agf_roots[i] >= aglen || agf_levels[i] > 5) {
			rc = XFS_EIO;
			goto out;
		}
	}
	if (xfs_be32(&agi->agi_root) >= aglen || xfs_be32(&agi->agi_level) > 5 ||
		xfs_be32(&agi->agi_free_root) >= aglen || xfs_be32(&agi->agi_free_level) > 5) {
		rc = XFS_EIO;
		goto out;
	}

out:
	XfsBufRelease(mp, b);
	return rc;
}

static int xfs_validate_super(XfsMount* mp, const uint8_t* raw) {
	const struct xfs_dsb* sb = (const struct xfs_dsb*)raw;
	uint16_t version = xfs_be16(&sb->sb_versionnum);
	if ((version & XFS_SB_VERSION_NUMBITS) != XFS_SB_VERSION_5) {
		UARTDebugOut("[xfs]: mount failed: unsupported version %d\r\n",
					 (int)(version & XFS_SB_VERSION_NUMBITS));
		return XFS_EINVAL;
	}

	uint32_t stored_crc = xfs_le32(raw + 224);
	if (!XfsCrc32cVerify(raw, 512, 224, stored_crc)) {
		UARTDebugOut("[xfs]: mount failed: superblock CRC mismatch\r\n");
		return XFS_EIO;
	}

	uint16_t required = XFS_SB_VERSION_NLINKBIT | XFS_SB_VERSION_ALIGNBIT |
						XFS_SB_VERSION_LOGV2BIT | XFS_SB_VERSION_EXTFLGBIT |
						XFS_SB_VERSION_DIRV2BIT | XFS_SB_VERSION_MOREBITSBIT;
	if ((version & required) != required ||
		(version & (XFS_SB_VERSION_BORGBIT | XFS_SB_VERSION_SHAREDBIT))) {
		UARTDebugOut("[xfs]: mount failed: unsupported version features 0x%x\r\n",
					 (unsigned)(version & 0xFFFFU));
		return XFS_EINVAL;
	}

	uint32_t features2 = xfs_be32(&sb->sb_features2);
	uint32_t required2 = XFS_SB_VERSION2_LAZYSBCOUNTBIT | XFS_SB_VERSION2_ATTR2BIT |
						 XFS_SB_VERSION2_PROJID32BIT | XFS_SB_VERSION2_CRCBIT;
	if ((features2 & required2) != required2) {
		UARTDebugOut("[xfs]: mount failed: missing v5 features2 0x%x\r\n",
					 (unsigned)(features2 & 0xFFFFFFFFU));
		return XFS_EINVAL;
	}

	uint32_t ro = xfs_be32(&sb->sb_features_ro_compat);
	uint32_t incompat = xfs_be32(&sb->sb_features_incompat);
	uint32_t log_incompat = xfs_be32(&sb->sb_features_log_incompat);
	uint32_t bad_ro = ro & ~XFS_SB_FEAT_RO_COMPAT_ACCEPTED;
	uint32_t bad_incompat = incompat & ~XFS_SB_FEAT_INCOMPAT_ACCEPTED;
	if (bad_ro) {
		UARTDebugOut("[xfs]: mount failed: unsupported ro compat features 0x%x\r\n",
					 (unsigned)bad_ro);
		return XFS_EINVAL;
	}
	if (bad_incompat) {
		UARTDebugOut("[xfs]: mount failed: unsupported incompat features 0x%x\r\n",
					 (unsigned)bad_incompat);
		return XFS_EINVAL;
	}
	if (log_incompat) {
		UARTDebugOut("[xfs]: mount failed: unsupported log incompat features 0x%x\r\n",
					 (unsigned)log_incompat);
		return XFS_EINVAL;
	}

	uint32_t blocksize = xfs_be32(&sb->sb_blocksize);
	if (blocksize != XFS_BLOCK_SIZE) {
		UARTDebugOut("[xfs]: mount failed: unsupported blocksize %d\r\n",
					 (int)blocksize);
		return XFS_EINVAL;
	}
	if ((mp->vdisk && mp->vdisk->blockSize &&
		 mp->vdisk->blockSize != XFS_SECTOR_SIZE) ||
		xfs_be16(&sb->sb_sectsize) != XFS_SECTOR_SIZE) {
		UARTDebugOut("[xfs]: mount failed: unsupported sectorsize %d\r\n",
					 (int)xfs_be16(&sb->sb_sectsize));
		return XFS_EINVAL;
	}
	if (xfs_be16(&sb->sb_inodesize) != XFS_INODE_SIZE) {
		UARTDebugOut("[xfs]: mount failed: unsupported inodesize %d\r\n",
					 (int)xfs_be16(&sb->sb_inodesize));
		return XFS_EINVAL;
	}
	if (xfs_be16(&sb->sb_inopblock) != XFS_INODES_PER_BLOCK ||
		sb->sb_blocklog != 12 || sb->sb_sectlog != 9 ||
		sb->sb_inodelog != 9 || sb->sb_inopblog != 3) {
		UARTDebugOut("[xfs]: mount failed: unsupported geometry\r\n");
		return XFS_EINVAL;
	}
	if (sb->sb_dirblklog != 0) {
		UARTDebugOut("[xfs]: mount failed: unsupported dirblklog %d\r\n",
					 (int)sb->sb_dirblklog);
		return XFS_EINVAL;
	}
	if (sb->sb_inprogress != 0) {
		UARTDebugOut("[xfs]: mount failed: filesystem creation in progress\r\n");
		return XFS_EINVAL;
	}

	uint32_t agblocks = xfs_be32(&sb->sb_agblocks);
	uint32_t agcount = xfs_be32(&sb->sb_agcount);
	uint64_t dblocks = xfs_be64(&sb->sb_dblocks);
	uint8_t agblklog = sb->sb_agblklog;
	if (!agblocks || !agcount || !dblocks || agblklog > 31 ||
		(uint32_t)agblklog + sb->sb_inopblog > 32U ||
		(1ULL << agblklog) < agblocks) {
		UARTDebugOut("[xfs]: mount failed: bad allocation group geometry\r\n");
		return XFS_EINVAL;
	}
	uint64_t want_agcount = (dblocks - 1) / agblocks + 1;
	if (agcount != want_agcount) {
		UARTDebugOut("[xfs]: mount failed: bad allocation group count\r\n");
		return XFS_EINVAL;
	}
	if (dblocks > AuVDiskVolumeBlocks(mp->vdisk) /
				 (XFS_BLOCK_SIZE / XFS_SECTOR_SIZE)) {
		UARTDebugOut("[xfs]: mount failed: filesystem exceeds device\r\n");
		return XFS_EINVAL;
	}

	uint64_t rblocks = xfs_be64(&sb->sb_rblocks);
	uint64_t rextents = xfs_be64(&sb->sb_rextents);
	uint64_t frextents = xfs_be64(&sb->sb_frextents);
	if (rblocks || rextents || xfs_be32(&sb->sb_rbmblocks) ||
		frextents || sb->sb_rextslog != 0 ||
		xfs_be64(&sb->sb_rtstart) || xfs_be64(&sb->sb_rtreserved) ||
		xfs_be32(&sb->sb_rgcount) || xfs_be32(&sb->sb_rgextents) ||
		sb->sb_rgblklog != 0 || xfs_be64(&sb->sb_metadirino)) {
		UARTDebugOut("[xfs]: mount failed: realtime or metadir features unsupported\r\n");
		return XFS_EINVAL;
	}

	uint64_t logstart = xfs_be64(&sb->sb_logstart);
	uint32_t logblocks = xfs_be32(&sb->sb_logblocks);
	if (!logstart || !logblocks ||
		(uint64_t)logblocks > XFS_MAX_LOG_BLOCKS ||
		(uint64_t)logblocks * blocksize > XFS_MAX_LOG_BYTES) {
		UARTDebugOut("[xfs]: mount failed: invalid internal log geometry\r\n");
		return XFS_EINVAL;
	}
	uint64_t log_agno = logstart >> agblklog;
	uint64_t log_agbno = logstart & (((uint64_t)1 << agblklog) - 1);
	if (log_agno >= agcount || log_agbno >= agblocks ||
		agblocks == 0 || log_agno > UINT64_MAX / agblocks) {
		UARTDebugOut("[xfs]: mount failed: invalid internal log geometry\r\n");
		return XFS_EINVAL;
	}
	uint64_t log_ag_start = log_agno * agblocks;
	if (log_ag_start >= dblocks) {
		UARTDebugOut("[xfs]: mount failed: invalid internal log geometry\r\n");
		return XFS_EINVAL;
	}
	uint64_t log_ag_len = dblocks - log_ag_start;
	if (log_ag_len > agblocks)
		log_ag_len = agblocks;
	if (log_agbno >= log_ag_len ||
		(uint64_t)logblocks > log_ag_len - log_agbno) {
		UARTDebugOut("[xfs]: mount failed: invalid internal log geometry\r\n");
		return XFS_EINVAL;
	}
	if (!xfs_be64(&sb->sb_rootino)) {
		UARTDebugOut("[xfs]: mount failed: no root inode\r\n");
		return XFS_EINVAL;
	}

	/* geometry copied only after every interpretation-changing field passed */
	mp->block_size = blocksize;
	mp->sector_size = xfs_be16(&sb->sb_sectsize);
	mp->inode_size = xfs_be16(&sb->sb_inodesize);
	mp->inopblog = sb->sb_inopblog;
	mp->agblklog = agblklog;
	mp->agblocks = agblocks;
	mp->agcount = agcount;
	mp->dblocks = dblocks;
	mp->logstart = logstart;
	mp->logblocks = logblocks;
	mp->rootino = xfs_be64(&sb->sb_rootino);
	mp->features_ro_compat = ro;
	mp->features_incompat = incompat;
	mp->features_compat = xfs_be32(&sb->sb_features_compat);
	mp->qflags = xfs_be16(&sb->sb_qflags);
	memcpy(mp->uuid, sb->sb_uuid, 16);
	if (incompat & XFS_SB_FEAT_INCOMPAT_META_UUID)
		memcpy(mp->meta_uuid, sb->sb_meta_uuid, 16);
	else
		memcpy(mp->meta_uuid, sb->sb_uuid, 16);
	memcpy(mp->label, sb->sb_fname, 12);
	mp->label[12] = 0;
	return XFS_OK;
}

int XfsRevalidate(AuVFSNode* fsys) {
	if (!fsys || !fsys->device)
		return XFS_EINVAL;
	XfsMount* mp = (XfsMount*)fsys->device;
	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS)
		return XFS_ENOMEM;
	uint8_t* page = (uint8_t*)P2V(phys);
	XfsMount fresh = { .vdisk = mp->vdisk };
	int ok = 0;
	if (XfsReadSectors(mp, 0, 1, page) == XFS_OK) {
		struct xfs_dsb* sb = (struct xfs_dsb*)page;
		uint8_t* meta = (mp->features_incompat & XFS_SB_FEAT_INCOMPAT_META_UUID)
						  ? sb->sb_meta_uuid : sb->sb_uuid;
		ok = xfs_validate_super(&fresh, page) == XFS_OK &&
			 xfs_be32(&sb->sb_blocksize) == mp->block_size &&
			 xfs_be16(&sb->sb_sectsize) == mp->sector_size &&
			 xfs_be16(&sb->sb_inodesize) == mp->inode_size &&
			 sb->sb_agblklog == mp->agblklog &&
			 sb->sb_inopblog == mp->inopblog &&
			 xfs_be32(&sb->sb_agblocks) == mp->agblocks &&
			 xfs_be32(&sb->sb_agcount) == mp->agcount &&
			 xfs_be64(&sb->sb_dblocks) == mp->dblocks &&
			 xfs_be64(&sb->sb_rootino) == mp->rootino &&
			 xfs_be64(&sb->sb_logstart) == mp->logstart &&
			 xfs_be32(&sb->sb_logblocks) == mp->logblocks &&
			 xfs_be32(&sb->sb_features_ro_compat) ==
				 mp->features_ro_compat &&
			 xfs_be32(&sb->sb_features_incompat) ==
				 mp->features_incompat &&
			 xfs_be32(&sb->sb_features_compat) == mp->features_compat &&
			 xfs_be16(&sb->sb_qflags) == mp->qflags &&
			 memcmp(sb->sb_uuid, mp->uuid, 16) == 0 &&
			 memcmp(meta, mp->meta_uuid, 16) == 0;
	}
	AuPmmngrReleasePage(phys);
	if (ok && xfs_validate_ag(mp, 0, 1) != XFS_OK)
		ok = 0;
	if (ok) {
		uint8_t clean = 0;
		if (XfsLogIsClean(mp, &clean) != XFS_OK || !clean)
			ok = 0;
	}
	if (ok) {
		XfsInode root;
		if (XfsInodeGet(mp, mp->rootino, &root) != XFS_OK ||
			(root.mode & XFS_S_IFMT) != XFS_S_IFDIR)
			ok = 0;
	}
	return ok ? XFS_OK : XFS_EIO;
}

AuVFSNode* XfsInitialise(AuVDisk* vdisk, char* mountname) {
	static uint8_t crc_tested;
	if (!vdisk || !mountname)
		return NULL;

	if (!crc_tested) {
		if (!XfsCrc32cSelfTest()) {
			UARTDebugOut("[xfs]: mount failed: crc32c self-test\r\n");
			return NULL;
		}
		crc_tested = 1;
		UARTDebugOut("[xfs]: crc32c self-test passed\r\n");
	}

	uint64_t phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
	if (phys == PMM_INVALID_PHYS) {
		UARTDebugOut("[xfs]: mount failed: out of memory\r\n");
		return NULL;
	}
	uint8_t* page = (uint8_t*)P2V(phys);
	memset(page, 0, XFS_SECTOR_SIZE);
	size_t got = AuVDiskRead(vdisk, 0, 1, (uint64_t*)page);
	if (got != XFS_SECTOR_SIZE || memcmp(page, "XFSB", 4) != 0) {
		UARTDebugOut("[xfs]: mount failed: bad superblock magic\r\n");
		AuPmmngrReleasePage(phys);
		return NULL;
	}

	XfsMount* mp = (XfsMount*)kcalloc(1, sizeof(XfsMount));
	if (!mp) {
		AuPmmngrReleasePage(phys);
		UARTDebugOut("[xfs]: mount failed: out of memory\r\n");
		return NULL;
	}
	mp->vdisk = vdisk;

	if (xfs_validate_super(mp, page) != XFS_OK) {
		AuPmmngrReleasePage(phys);
		xfs_free_mount(mp);
		return NULL;
	}
	AuPmmngrReleasePage(phys);

	mp->buffers = (XfsBuffer*)kcalloc(XFS_BUF_CACHE_SIZE, sizeof(XfsBuffer));
	mp->inodes = (XfsInodeCacheEntry*)kcalloc(XFS_INODE_CACHE_SIZE,
											  sizeof(XfsInodeCacheEntry));
	mp->data_pages = (XfsDataPage*)kcalloc(XFS_DATA_CACHE_PAGES,
										   sizeof(XfsDataPage));
	mp->buf_lock = AuCreateSpinlock(0);
	mp->ino_lock = AuCreateSpinlock(0);
	mp->data_lock = AuCreateSpinlock(0);
	mp->meta_lock = AuCreateSpinlock(0);
	if (!mp->buffers || !mp->inodes || !mp->data_pages ||
		!mp->buf_lock || !mp->ino_lock || !mp->data_lock || !mp->meta_lock) {
		UARTDebugOut("[xfs]: mount failed: out of memory\r\n");
		xfs_free_mount(mp);
		return NULL;
	}
	if (xfs_validate_ag(mp, 0, 1) != XFS_OK) {
		UARTDebugOut("[xfs]: mount failed: corrupt AG 0 header\r\n");
		xfs_free_mount(mp);
		return NULL;
	}

	uint8_t clean = 0;
	if (XfsLogIsClean(mp, &clean) != XFS_OK || !clean) {
		UARTDebugOut("[xfs]: mount failed: log is dirty\r\n");
		xfs_free_mount(mp);
		return NULL;
	}

	XfsInode root;
	int root_rc = XfsInodeGet(mp, mp->rootino, &root);
	if (root_rc != XFS_OK) {
		if (root_rc == XFS_EROOTCRC)
			UARTDebugOut("[xfs]: mount failed: root inode CRC mismatch\r\n");
		else if (root_rc == XFS_EINOBT)
			UARTDebugOut("[xfs]: mount failed: corrupt inobt block\r\n");
		else
			UARTDebugOut("[xfs]: mount failed: corrupt root inode\r\n");
		xfs_free_mount(mp);
		return NULL;
	}
	if ((root.mode & XFS_S_IFMT) != XFS_S_IFDIR) {
		UARTDebugOut("[xfs]: mount failed: root inode is not a directory\r\n");
		xfs_free_mount(mp);
		return NULL;
	}
	if (mp->rootino > UINT32_MAX) {
		UARTDebugOut("[xfs]: mount failed: root inode exceeds VFS limit\r\n");
		xfs_free_mount(mp);
		return NULL;
	}
	UARTDebugOut("[xfs]: root inode %d ok\r\n", (int)(uint32_t)mp->rootino);

	AuVFSNode* fsys = (AuVFSNode*)kcalloc(1, sizeof(AuVFSNode));
	if (!fsys) {
		UARTDebugOut("[xfs]: mount failed: out of memory\r\n");
		xfs_free_mount(mp);
		return NULL;
	}
	strncpy(fsys->filename, mountname, sizeof(fsys->filename) - 1);
	fsys->filename[sizeof(fsys->filename) - 1] = 0;
	fsys->flags = FS_FLAG_FILE_SYSTEM | FS_FLAG_DIRECTORY | FS_FLAG_REVALIDATABLE;
	fsys->device = mp;
	fsys->first_block = (uint32_t)mp->rootino;
	fsys->open = XfsOpen;
	fsys->opendir = XfsOpenDir;
	fsys->create_file = XfsCreateFile;
	fsys->read = XfsRead;
	fsys->read_block = XfsReadBlock;
	fsys->read_dir = XfsReadDir;
	fsys->get_blockfor = XfsGetBlockFor;
	fsys->revalidate = XfsRevalidate;
	fsys->write = XfsWrite;
	fsys->write_chunk = XFS_WRITE_CHUNK;
	fsys->read_user = XfsReadUser;
	fsys->close = XfsCloseFS;

	vdisk->fsys = fsys;
	if (AuVFSAddFileSystem(fsys) != 0) {
		xfs_free_mount(mp);
		kfree(fsys);
		vdisk->fsys = NULL;
		return NULL;
	}
	if (strcmp(mountname, "/") == 0)
		AuVFSRegisterRoot(fsys);

	UARTDebugOut("[xfs]: mounted at %s: blocksize 4096, agcount %d, inodesize 512, ro 0x%x, incompat 0x%x\r\n",
				 mountname, (int)mp->agcount, (unsigned)mp->features_ro_compat,
				 (unsigned)mp->features_incompat);
	return fsys;
}
