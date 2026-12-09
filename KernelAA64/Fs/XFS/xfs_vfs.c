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
 * xfs_vfs.c -- VFS callbacks and iterative path/symlink resolution.
 *
 * The resolver uses two 1 KiB path buffers and never recurses.  A symlink
 * expansion rewrites the unparsed remainder into the other buffer, resets the
 * start directory for absolute targets, and continues; the depth is capped at
 * eight.
 */

#include <Fs/XFS/xfs.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <string.h>
#include <Drivers/uart.h>
#include <Hal/AA64/sched.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <fixup.h>

static void xfs_yield(void) {
	uint64_t daif = read_daif();
	mask_irqs();
	AuSchedYieldMs(1);
	restore_daif(daif);
}

/* Serialize the unlogged read-modify-write path without spinning behind
 * synchronous virtio I/O.  The guard is held only long enough to update
 * meta_busy; a contended writer yields its timeslice and retries. */
static void xfs_meta_enter(XfsMount* mp) {
	for (;;) {
		uint64_t daif = AuAcquireSpinlockIrqSave(mp->meta_lock);
		if (!mp->meta_busy) {
			mp->meta_busy = 1;
			AuReleaseSpinlockIrqRestore(mp->meta_lock, daif);
			return;
		}
		AuReleaseSpinlockIrqRestore(mp->meta_lock, daif);
		xfs_yield();
	}
}

static void xfs_meta_leave(XfsMount* mp) {
	uint64_t daif = AuAcquireSpinlockIrqSave(mp->meta_lock);
	mp->meta_busy = 0;
	AuReleaseSpinlockIrqRestore(mp->meta_lock, daif);
}

/* Serialize cursor use on one open file without an ABI field.  XFS does not
 * use status for its own state; the atomic guard makes two readers sharing an
 * fd consume distinct ranges, and a write cannot race a read's snapshot. */
static void xfs_file_enter(AuVFSNode* file) {
	while (__atomic_test_and_set(&file->status, __ATOMIC_ACQUIRE))
		xfs_yield();
}

static void xfs_file_leave(AuVFSNode* file) {
	__atomic_clear(&file->status, __ATOMIC_RELEASE);
}

static int xfs_uuid_eq(const uint8_t* a, const uint8_t* b) {
	return memcmp(a, b, 16) == 0;
}

int XfsReadLink(XfsMount* mp, const XfsInode* inode, char* buf, uint32_t buflen) {
	if (!mp || !inode || !buf || buflen < 2)
		return XFS_EINVAL;
	if (inode->format == XFS_DINODE_FMT_LOCAL) {
		if (inode->size == 0 || inode->size >= buflen || inode->size > XfsInodeDataSize(inode))
			return XFS_EIO;
		const uint8_t* p = inode->raw + XFS_INODE_CORE_SIZE;
		for (uint64_t i = 0; i < inode->size; i++) {
			if (p[i] == 0)
				return XFS_EIO;
		}
		memcpy(buf, p, (uint32_t)inode->size);
		buf[inode->size] = 0;
		return XFS_OK;
	}
	if (inode->format != XFS_DINODE_FMT_EXTENTS && inode->format != XFS_DINODE_FMT_BTREE)
		return XFS_EIO;
	if (inode->size == 0 || inode->size > XFS_SYMLINK_MAX || inode->size >= buflen)
		return XFS_EIO;

	XfsExtent e;
	int rc = XfsBmbtLookup(mp, inode, 0, &e);
	if (rc != 0)
		return XFS_EIO;
	uint64_t fsblock = e.startblock;
	if (!xfs_fsb_valid(mp, fsblock, 1))
		return XFS_EIO;

	XfsBuffer* b = XfsBufRead(mp, fsblock);
	if (!b)
		return XFS_EIO;
	uint8_t* p = b->data;
	struct xfs_dsymlink_hdr* h = (struct xfs_dsymlink_hdr*)p;
	if (xfs_be32(&h->sl_magic) != XFS_SYMLINK_MAGIC ||
		xfs_be32(&h->sl_offset) != 0 ||
		xfs_be32(&h->sl_bytes) != inode->size ||
		xfs_be64(&h->sl_blkno) != xfs_fsb_to_lba(mp, fsblock) ||
		xfs_be64(&h->sl_owner) != inode->ino ||
		!xfs_uuid_eq(h->sl_uuid, mp->meta_uuid) ||
		!XfsCrc32cVerify(p, XFS_BLOCK_SIZE, 12, xfs_le32(&h->sl_crc))) {
		XfsBufRelease(mp, b);
		return XFS_EIO;
	}
	for (uint64_t i = 0; i < inode->size; i++) {
		if (p[56 + i] == 0) {
			XfsBufRelease(mp, b);
			return XFS_EIO;
		}
	}
	memcpy(buf, p + 56, (uint32_t)inode->size);
	buf[inode->size] = 0;
	XfsBufRelease(mp, b);
	return XFS_OK;
}

static void xfs_path_skip_slashes(char** p) {
	while (**p == '/')
		(*p)++;
}

static int xfs_resolve_path(XfsMount* mp, XfsPathCtx* ctx, uint64_t start_dir,
							const char* path, uint64_t* out_ino, XfsInode* out) {
	if (!mp || !ctx || !path || !out_ino || !out)
		return XFS_EINVAL;
	if (strlen(path) >= XFS_PATH_BUF)
		return XFS_ERANGE;
	strcpy(ctx->cur, path);

	char* bufs[2] = { ctx->cur, ctx->next };
	uint32_t bi = 0;
	char* p = bufs[bi];
	uint64_t base = start_dir;
	uint32_t symlinks = 0;

	for (;;) {
		xfs_path_skip_slashes(&p);
		if (!*p) {
			int rc = XfsInodeGet(mp, base, out);
			if (rc == XFS_OK)
				*out_ino = base;
			return rc;
		}

		char* comp = p;
		while (*p && *p != '/')
			p++;
		char* rest = p;
		if (*p == '/') {
			*p++ = 0;
			rest = p;
		}
		int len = (int)strlen(comp);
		if (len <= 0 || len > 255)
			return XFS_EIO;

		if (len == 1 && comp[0] == '.')
			continue;
		if (len == 2 && comp[0] == '.' && comp[1] == '.') {
			XfsInode curdir;
			int rc = XfsInodeGet(mp, base, &curdir);
			if (rc != XFS_OK)
				return rc;
			rc = XfsDirParent(mp, &curdir, &base);
			if (rc != XFS_OK)
				return rc;
			continue;
		}

		XfsInode curdir;
		int rc = XfsInodeGet(mp, base, &curdir);
		if (rc != XFS_OK)
			return rc;
		if ((curdir.mode & XFS_S_IFMT) != XFS_S_IFDIR)
			return XFS_ENOTDIR;

		uint64_t linkdir = base;
		uint64_t child = 0;
		uint8_t ftype = 0;
		rc = XfsDirLookup(mp, &curdir, comp, len, &child, &ftype);
		if (rc != XFS_OK)
			return rc;
		if (!child)
			return XFS_ENOENT;

		XfsInode child_ino;
		rc = XfsInodeGet(mp, child, &child_ino);
		if (rc != XFS_OK)
			return rc;

		char* rem = rest;
		xfs_path_skip_slashes(&rem);
		int more = (*rem != 0);

		if ((child_ino.mode & XFS_S_IFMT) == XFS_S_IFLNK) {
			if (++symlinks > XFS_SYMLINK_MAX_DEPTH)
				return XFS_EIO;
			char target[XFS_PATH_BUF];
			rc = XfsReadLink(mp, &child_ino, target, sizeof(target));
			if (rc != XFS_OK)
				return rc;
			if (!target[0])
				return XFS_EIO;
			char* dst = bufs[bi ^ 1];
			size_t tn = strlen(target);
			size_t rn = strlen(rem);
			size_t need = tn + (more ? 1U + rn : 0U);
			if (need >= XFS_PATH_BUF)
				return XFS_ERANGE;
			memcpy(dst, target, tn);
			if (more) {
				dst[tn] = '/';
				memcpy(dst + tn + 1, rem, rn);
				dst[tn + 1 + rn] = 0;
			} else {
				dst[tn] = 0;
			}
			if (target[0] == '/')
				base = mp->rootino;
			else
				base = linkdir;
			bi ^= 1;
			p = dst;
			continue;
		}

		if (!more) {
			*out = child_ino;
			*out_ino = child;
			return XFS_OK;
		}
		if ((child_ino.mode & XFS_S_IFMT) != XFS_S_IFDIR)
			return XFS_ENOTDIR;
		base = child;
		p = rest;
	}
}

static int xfs_refresh_impl(AuVFSNode* fsys, AuVFSNode* file) {
	if (!fsys || !fsys->device || !file)
		return XFS_EINVAL;
	XfsMount* mp = (XfsMount*)fsys->device;
	XfsInode inode;
	if (XfsInodeGet(mp, file->first_block, &inode) != XFS_OK)
		return XFS_EIO;
	if ((inode.mode & XFS_S_IFMT) == XFS_S_IFDIR) {
		file->size = 0;
	} else if (inode.size > UINT32_MAX) {
		return XFS_ERANGE;
	} else {
		file->size = (uint32_t)inode.size;
	}
	file->eof = file->pos >= file->size;
	return XFS_OK;
}

int XfsRefreshStatus(AuVFSNode* fsys, AuVFSNode* file) {
	if (!fsys || !fsys->device || !file)
		return XFS_EINVAL;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!AuVDiskPin(mp->vdisk, (uintptr_t)file->private_data))
		return XFS_EIO;
	xfs_file_enter(file);
	int rc = xfs_refresh_impl(fsys, file);
	xfs_file_leave(file);
	AuVDiskUnpin(mp->vdisk);
	return rc;
}

static size_t xfs_get_block_for_impl(AuVFSNode* fsys, AuVFSNode* file,
									 uint64_t offset) {
	if (!fsys || !fsys->device || !file || offset > UINT32_MAX)
		return (size_t)-1;
	XfsMount* mp = (XfsMount*)fsys->device;
	XfsInode inode;
	if (XfsInodeGet(mp, file->first_block, &inode) != XFS_OK)
		return (size_t)-1;
	if (inode.size > UINT32_MAX)
		return (size_t)-1;
	file->size = (uint32_t)inode.size;

	uint64_t fsblock = 0;
	if (inode.format == XFS_DINODE_FMT_LOCAL) {
		fsblock = 0;
	} else if (inode.format == XFS_DINODE_FMT_EXTENTS ||
			   inode.format == XFS_DINODE_FMT_BTREE) {
		XfsExtent e;
		int rc = XfsBmbtLookup(mp, &inode, offset, &e);
		if (rc < 0)
			return (size_t)-1;
		if (rc == 0) {
			uint64_t lblk = offset / XFS_BLOCK_SIZE;
			if (lblk >= e.startoff && lblk - e.startoff < e.blockcount)
				fsblock = e.startblock + (lblk - e.startoff);
		}
	} else {
		return (size_t)-1;
	}

	/* Commit the cursor only after the mapping succeeded. */
	file->pos = (uint32_t)offset;
	file->current = fsblock;
	file->eof = file->pos >= file->size;
	return (size_t)fsblock;
}

size_t XfsGetBlockFor(AuVFSNode* fsys, AuVFSNode* file, uint64_t offset) {
	if (!fsys || !fsys->device || !file)
		return (size_t)-1;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!AuVDiskPin(mp->vdisk, (uintptr_t)file->private_data))
		return (size_t)-1;
	xfs_file_enter(file);
	size_t block = xfs_get_block_for_impl(fsys, file, offset);
	xfs_file_leave(file);
	AuVDiskUnpin(mp->vdisk);
	return block;
}

static int xfs_iocontrol(AuVFSNode* file, int code, void* arg) {
	if (code != FILE_IOCTL_SYNC || arg)
		return XFS_EINVAL;
	AuVFSNode* fsys = (AuVFSNode*)file->device;
	XfsMount* mp = (XfsMount*)fsys->device;
	AuVDisk* disk = mp->vdisk;
	if (!disk->Flush || !AuVDiskPin(disk, (uintptr_t)file->private_data))
		return XFS_EIO;
	/* Serialize with all earlier data and metadata writes on this mount. */
	xfs_meta_enter(mp);
	int rc = disk->Flush(disk);
	xfs_meta_leave(mp);
	AuVDiskUnpin(disk);
	return rc;
}

static AuVFSNode* xfs_open_impl(AuVFSNode* fsys, char* path) {
	if (!fsys || !fsys->device || !path)
		return NULL;
	XfsMount* mp = (XfsMount*)fsys->device;

	uint64_t ino = mp->rootino;
	XfsInode inode;
	memset(&inode, 0, sizeof(inode));
	if (path[0] == 0 || strcmp(path, "/") == 0) {
		if (XfsInodeGet(mp, ino, &inode) != XFS_OK)
			return NULL;
	} else {
		XfsPathCtx* ctx = (XfsPathCtx*)kmalloc(sizeof(XfsPathCtx));
		if (!ctx)
			return NULL;
		int rc = xfs_resolve_path(mp, ctx, mp->rootino, path, &ino, &inode);
		kfree(ctx);
		if (rc != XFS_OK)
			return NULL;
	}

	uint16_t type = inode.mode & XFS_S_IFMT;
	if (type != XFS_S_IFREG && type != XFS_S_IFDIR)
		return NULL;
	size_t path_len = strlen(path);
	if (type == XFS_S_IFREG && path_len > 1 && path[path_len - 1] == '/')
		return NULL;
	if (type == XFS_S_IFREG && inode.size > UINT32_MAX)
		return NULL;
	if (ino > UINT32_MAX)
		return NULL;

	AuVFSNode* file = (AuVFSNode*)kcalloc(1, sizeof(AuVFSNode));
	if (!file)
		return NULL;
	file->device = fsys;
	file->private_data = (void*)(uintptr_t)mp->vdisk->media_generation;
	file->first_block = (uint32_t)ino;
	file->uid = inode.uid;
	file->gid = inode.gid;
	file->mode = (uint16_t)(inode.mode & 07777);
	file->fileCopyCount = 0;
	file->read = XfsRead;
	file->refresh = XfsRefreshStatus;
	if (type == XFS_S_IFDIR) {
		file->flags = FS_FLAG_DIRECTORY | FS_FLAG_REFRESHABLE;
		file->size = 0;
	} else {
		file->flags = FS_FLAG_GENERAL | FS_FLAG_REFRESHABLE;
		file->iocontrol = xfs_iocontrol;
		file->size = (uint32_t)inode.size;
	}

	if (path[0] == 0 || strcmp(path, "/") == 0) {
		strcpy(file->filename, "/");
	} else {
		char tmp[XFS_PATH_BUF];
		strncpy(tmp, path, sizeof(tmp) - 1);
		tmp[sizeof(tmp) - 1] = 0;
		size_t n = strlen(tmp);
		while (n > 0 && tmp[n - 1] == '/')
			tmp[--n] = 0;
		char* last = strrchr(tmp, '/');
		last = last ? last + 1 : tmp;
		strncpy(file->filename, last, sizeof(file->filename) - 1);
		file->filename[sizeof(file->filename) - 1] = 0;
	}
	return file;
}

AuVFSNode* XfsOpen(AuVFSNode* fsys, char* path) {
	if (!fsys || !fsys->device || !path)
		return NULL;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!AuVDiskPin(mp->vdisk, 0))
		return NULL;
	AuVFSNode* file = xfs_open_impl(fsys, path);
	AuVDiskUnpin(mp->vdisk);
	return file;
}

static AuVFSNode* xfs_create_file_impl(AuVFSNode* fsys, char* path) {
	if (!fsys || !fsys->device || !path)
		return NULL;
	XfsMount* mp = (XfsMount*)fsys->device;

	/* fileserv passes the user-visible path including the mount letter. */
	const char* p = path;
	if (fsys->filename[0] != '/' && p[0] == '/' &&
		p[1] == fsys->filename[0] && p[2] == '/')
		p += 3;
	while (*p == '/')
		p++;
	if (!*p)
		return NULL;

	char tmp[XFS_PATH_BUF];
	if (strlen(p) >= sizeof(tmp))
		return NULL;
	strcpy(tmp, p);
	char* slash = strrchr(tmp, '/');
	char* name;
	char parent_path[XFS_PATH_BUF];
	if (slash) {
		*slash = 0;
		name = slash + 1;
		strcpy(parent_path, tmp[0] ? tmp : "/");
	} else {
		name = tmp;
		strcpy(parent_path, "/");
	}
	int namelen = (int)strlen(name);
	if (namelen <= 0 || namelen > 255)
		return NULL;

	uint64_t parent_ino = mp->rootino;
	XfsInode parent;
	memset(&parent, 0, sizeof(parent));
	if (strcmp(parent_path, "/") == 0 || parent_path[0] == 0) {
		if (XfsInodeGet(mp, parent_ino, &parent) != XFS_OK)
			return NULL;
	} else {
		XfsPathCtx* ctx = (XfsPathCtx*)kmalloc(sizeof(XfsPathCtx));
		if (!ctx)
			return NULL;
		int rc = xfs_resolve_path(mp, ctx, mp->rootino, parent_path,
								  &parent_ino, &parent);
		kfree(ctx);
		if (rc != XFS_OK)
			return NULL;
	}
	if ((parent.mode & XFS_S_IFMT) != XFS_S_IFDIR)
		return NULL;

	uint64_t existing = 0;
	uint8_t ftype = 0;
	int lookup_rc = XfsDirLookup(mp, &parent, name, namelen, &existing, &ftype);
	if (lookup_rc == XFS_OK)
		return XfsOpen(fsys, (char*)p);
	if (lookup_rc != XFS_ENOENT)
		return NULL;
	uint64_t ino = 0;
	int create_rc = XfsCreateInSf(mp, parent_ino, &parent, name, namelen,
								  &ino);
	if (create_rc != XFS_OK) {
		if (create_rc == XFS_ESTATE)
			mp->write_frozen = 1;
		return NULL;
	}
	return xfs_open_impl(fsys, (char*)p);
}

AuVFSNode* XfsCreateFile(AuVFSNode* fsys, char* path) {
	if (!fsys || !fsys->device)
		return NULL;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!mp->meta_lock || !AuVDiskPin(mp->vdisk, 0))
		return NULL;
	xfs_meta_enter(mp);
	AuVFSNode* node = mp->write_frozen ? NULL : xfs_create_file_impl(fsys, path);
	xfs_meta_leave(mp);
	AuVDiskUnpin(mp->vdisk);
	return node;
}

AuVFSNode* XfsOpenDir(AuVFSNode* fsys, char* path) {
	AuVFSNode* file = XfsOpen(fsys, path);
	if (!file)
		return NULL;
	if (!(file->flags & FS_FLAG_DIRECTORY)) {
		kfree(file);
		return NULL;
	}
	return file;
}

/* Extend an aligned I/O run by whole extent slices, never across a gap,
 * an unwritten extent, or an AG header or internal log. */
static uint32_t xfs_data_run(XfsMount* mp, const XfsInode* inode,
							uint64_t fileoff, uint32_t limit, uint64_t* first) {
	uint32_t run = 0;
	while (run < limit) {
		uint64_t off = fileoff + (uint64_t)run * XFS_BLOCK_SIZE;
		XfsExtent ex;
		if (XfsBmbtLookup(mp, inode, off, &ex) != 0 || ex.unwritten)
			break;
		uint64_t skip = off / XFS_BLOCK_SIZE - ex.startoff;
		uint64_t block = ex.startblock + skip;
		uint32_t n = ex.blockcount - (uint32_t)skip;
		if (n > limit - run)
			n = limit - run;
		if ((run && block != *first + run) ||
			!xfs_data_fsb_writable(mp, block, n))
			break;
		if (!run)
			*first = block;
		run += n;
	}
	return run;
}

static size_t xfs_read_impl(AuVFSNode* fsys, AuVFSNode* file,
							uint64_t* buffer, uint32_t length) {
	if (!fsys || !fsys->device || !file || !buffer || !length)
		return 0;
	XfsMount* mp = (XfsMount*)fsys->device;
	XfsInode inode;
	if (XfsInodeGet(mp, file->first_block, &inode) != XFS_OK)
		return 0;
	if ((inode.mode & XFS_S_IFMT) == XFS_S_IFDIR)
		return 0;

	uint32_t pos = file->pos;
	if (inode.size > UINT32_MAX)
		return 0;
	file->size = (uint32_t)inode.size;
	if (pos >= file->size) {
		file->eof = 1;
		return 0;
	}
	file->eof = 0;
	uint32_t want = length;
	if (want > file->size - pos)
		want = file->size - pos;
	uint8_t* out = (uint8_t*)buffer;

	if (inode.format == XFS_DINODE_FMT_LOCAL) {
		uint32_t fork = XfsInodeDataSize(&inode);
		if (inode.size > fork || pos > inode.size)
			return 0;
		uint32_t n = want;
		if (n > inode.size - pos)
			n = inode.size - pos;
		memcpy(out, inode.raw + XFS_INODE_CORE_SIZE + pos, n);
		file->pos += n;
		if (file->pos >= file->size)
			file->eof = 1;
		return n;
	}

	uint32_t done = 0;
	while (done < want) {
		if (((pos + done) % XFS_BLOCK_SIZE) == 0 &&
			want - done >= 2 * XFS_BLOCK_SIZE &&
			((uintptr_t)(out + done) & (XFS_BLOCK_SIZE - 1U)) == 0) {
			uint32_t limit = (want - done) / XFS_BLOCK_SIZE;
			if (limit > XFS_READ_CHUNK / XFS_BLOCK_SIZE)
				limit = XFS_READ_CHUNK / XFS_BLOCK_SIZE;
			uint64_t run_fsb;
			uint32_t run = xfs_data_run(mp, &inode, pos + done, limit, &run_fsb);
			if (run > 1) {
				uint32_t cached = XfsDataReadCached(mp, run_fsb, run, out + done);
				if (cached != run &&
					XfsReadSectors(mp, xfs_fsb_to_lba(mp, run_fsb + cached),
								   (run - cached) * (XFS_BLOCK_SIZE / XFS_SECTOR_SIZE),
								   out + done + cached * XFS_BLOCK_SIZE) != XFS_OK) {
					if (cached)
						file->current = run_fsb + cached - 1;
					done += cached * XFS_BLOCK_SIZE;
					if (!mp->read_error_logged) {
						mp->read_error_logged = 1;
						UARTDebugOut("[xfs]: file read error at inode %d block %d\r\n",
									 (int)(uint32_t)inode.ino,
									 (int)((pos + done) / XFS_BLOCK_SIZE));
					}
					break;
				}
				file->current = run_fsb + run - 1;
				done += run * XFS_BLOCK_SIZE;
				continue;
			}
		}

		uint64_t fileoff = (uint64_t)pos + done;
		uint64_t lblk = fileoff / XFS_BLOCK_SIZE;
		uint32_t off = (uint32_t)(fileoff % XFS_BLOCK_SIZE);
		XfsExtent e;
		int rc = XfsBmbtLookup(mp, &inode, fileoff, &e);
		if (rc < 0) {
			if (!mp->read_error_logged) {
				mp->read_error_logged = 1;
				UARTDebugOut("[xfs]: file read error at inode %d block %d\r\n",
							 (int)(uint32_t)inode.ino, (int)lblk);
			}
			break;
		}
		uint32_t chunk = XFS_BLOCK_SIZE - off;
		if (chunk > want - done)
			chunk = want - done;
		if (rc == 1 || e.unwritten) {
			memset(out + done, 0, chunk);
			done += chunk;
			continue;
		}
		uint64_t fsblock = e.startblock + (lblk - e.startoff);
		if (!xfs_fsb_valid(mp, fsblock, 1) ||
			XfsDataRead(mp, fsblock, off, out + done, chunk) != XFS_OK) {
			if (!mp->read_error_logged) {
				mp->read_error_logged = 1;
				UARTDebugOut("[xfs]: file read error at inode %d block %d\r\n",
							 (int)(uint32_t)inode.ino, (int)lblk);
			}
			break;
		}
		file->current = fsblock;
		done += chunk;
	}
	file->pos = pos + done;
	if (file->pos >= file->size)
		file->eof = 1;
	return done;
}

static size_t xfs_write_impl(AuVFSNode* fsys, AuVFSNode* file,
							 uint64_t* buffer, uint32_t length);

size_t XfsWrite(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer,
				uint32_t length) {
	if (!fsys || !fsys->device || !file)
		return 0;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!mp->meta_lock || !AuVDiskPin(mp->vdisk, (uintptr_t)file->private_data))
		return 0;
	xfs_file_enter(file);
	xfs_meta_enter(mp);
	size_t written = mp->write_frozen ? 0 : xfs_write_impl(fsys, file, buffer, length);
	xfs_meta_leave(mp);
	xfs_file_leave(file);
	AuVDiskUnpin(mp->vdisk);
	return written;
}

size_t XfsRead(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer,
				uint32_t length) {
	if (!fsys || !fsys->device || !file)
		return 0;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!AuVDiskPin(mp->vdisk, (uintptr_t)file->private_data))
		return 0;
	xfs_file_enter(file);
	size_t got = xfs_read_impl(fsys, file, buffer, length);
	xfs_file_leave(file);
	AuVDiskUnpin(mp->vdisk);
	return got;
}

size_t XfsReadUser(AuVFSNode* fsys, AuVFSNode* file, void* dst, size_t length) {
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!length || !AuVDiskPin(mp->vdisk, (uintptr_t)file->private_data))
		return 0;

	size_t chunk = length < XFS_READ_CHUNK ? length : XFS_READ_CHUNK;
	uint32_t pages = (chunk + PAGE_SIZE - 1) / PAGE_SIZE;
	uint64_t phys = pages > 1
		? AuPmmngrAllocPages(pages, 1, 0, AURORA_PAGE_DMA_STAGE)
		: PMM_INVALID_PHYS;
	if (phys == PMM_INVALID_PHYS) {
		pages = 1;
		chunk = PAGE_SIZE;
		phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
		if (phys == PMM_INVALID_PHYS) {
			AuVDiskUnpin(mp->vdisk);
			return 0;
		}
	}

	uint64_t* stage = (uint64_t*)P2V(phys);
	size_t done = 0;
	/* Hold the same cursor lock as seek, read and write through usercopy. */
	xfs_file_enter(file);
	while (done < length) {
		size_t want = length - done < chunk ? length - done : chunk;
		uint32_t pos = file->pos;
		uint64_t current = file->current;
		size_t got = xfs_read_impl(fsys, file, stage, (uint32_t)want);
		if (!got)
			break;
		long remaining = __bordoisila_copy_to_user((uint8_t*)dst + done, stage, got);
		size_t copied = remaining < 0 ? 0 : got - (size_t)remaining;
		done += copied;
		if (copied < got) {
			file->pos = pos + copied;
			/* This block hint is not needed to resolve the next read. */
			file->current = current;
			file->eof = file->pos >= file->size;
			break;
		}
		if (got < want)
			break;
	}
	xfs_file_leave(file);
	if (pages == 1)
		AuPmmngrReleasePage(phys);
	else
		AuPmmngrReleasePages(phys);
	AuVDiskUnpin(mp->vdisk);
	return done;
}

size_t XfsReadBlock(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer) {
	return XfsRead(fsys, file, buffer, XFS_BLOCK_SIZE);
}

int XfsReadDir(AuVFSNode* fsys, AuVFSNode* dir, AuDirectoryEntry* entry) {
	if (!fsys || !fsys->device || !dir || !entry)
		return -1;
	XfsMount* mp = (XfsMount*)fsys->device;
	if (!AuVDiskPin(mp->vdisk, (uintptr_t)dir->private_data)) {
		entry->index = -1;
		return -1;
	}
	xfs_file_enter(dir);
	XfsInode inode;
	int rc = XfsInodeGet(mp, dir->first_block, &inode);
	if (rc == XFS_OK)
		rc = XfsDirReadDir(mp, &inode, dir, entry);
	xfs_file_leave(dir);
	AuVDiskUnpin(mp->vdisk);
	if (rc != XFS_OK)
		entry->index = -1;
	return rc == XFS_OK ? 0 : -1;
}

/*
 * Data-write milestone: overwrite bytes already backed by an allocated,
 * written extent, and grow di_size within that extent.  New block allocation,
 * holes/unwritten extents, general resizing, unlinking, and transactions
 * remain explicit non-goals until the allocator/transaction work lands.
 */
static size_t xfs_write_impl(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer,
							 uint32_t length) {
	if (!fsys || !fsys->device || !file || !buffer || !length)
		return 0;
	XfsMount* mp = (XfsMount*)fsys->device;
	XfsInode inode;
	if (XfsInodeGet(mp, file->first_block, &inode) != XFS_OK)
		return 0;
	if ((inode.mode & XFS_S_IFMT) == XFS_S_IFDIR)
		return 0;
	/* In-place writes cannot COW a shared reflink extent. */
	if (inode.flags2 & XFS_DIFLAG2_REFLINK)
		return 0;

	uint32_t pos = file->pos;
	if (inode.size <= UINT32_MAX)
		file->size = (uint32_t)inode.size;
	if (pos < file->size)
		file->eof = 0;
	uint32_t want = length;
	if (want > UINT32_MAX - pos)
		want = UINT32_MAX - pos;
	if (!want)
		return 0;
	uint8_t* src = (uint8_t*)buffer;
	uint32_t done = 0;

	if (inode.format == XFS_DINODE_FMT_LOCAL) {
		uint32_t fork = XfsInodeDataSize(&inode);
		if (inode.size > fork || pos > inode.size)
			return 0;
		uint32_t n = want;
		if (n > inode.size - pos)
			n = inode.size - pos;
		if (n == 0)
			return 0;
		memcpy(inode.raw + XFS_INODE_CORE_SIZE + pos, src, n);
		if (XfsInodeWriteRaw(mp, inode.ino, inode.raw) != XFS_OK) {
			if (!mp->write_rejected_logged) {
				mp->write_rejected_logged = 1;
				UARTDebugOut("[xfs]: write rejected: read-only filesystem\r\n");
			}
			return 0;
		}
		file->pos += n;
		if (file->pos >= file->size)
			file->eof = 1;
		return n;
	}

	if (inode.format != XFS_DINODE_FMT_EXTENTS &&
		inode.format != XFS_DINODE_FMT_BTREE)
		return 0;

	uint64_t phys = 0;
	uint8_t* page = NULL;
	uint64_t zphys = 0;
	uint8_t* zpage = NULL;

	/* A seek beyond EOF followed by a write must not expose stale bytes
	 * between the old EOF and the new write position.  Zero the allocated
	 * written portions of that gap first; holes and unwritten extents
	 * already read as zero. */
	if ((uint64_t)pos > inode.size) {
		uint64_t gap = inode.size;
		int gap_ok = 1;
		while (gap < pos) {
			uint64_t lblk = gap / XFS_BLOCK_SIZE;
			uint32_t off = (uint32_t)(gap % XFS_BLOCK_SIZE);
			uint32_t chunk = XFS_BLOCK_SIZE - off;
			if ((uint64_t)chunk > (uint64_t)pos - gap)
				chunk = (uint32_t)((uint64_t)pos - gap);
			XfsExtent ge;
			int grc = XfsBmbtLookup(mp, &inode, gap, &ge);
			if (grc < 0) {
				gap_ok = 0;
				break;
			}
			if (grc == 1 || ge.unwritten) {
				gap += chunk;
				continue;
			}
			uint64_t gfsb = ge.startblock + (lblk - ge.startoff);
			if (!xfs_data_fsb_writable(mp, gfsb, 1)) {
				gap_ok = 0;
				break;
			}
			uint8_t* zout;
			if (off == 0 && chunk == XFS_BLOCK_SIZE) {
				if (!zpage) {
					zphys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
					if (zphys == PMM_INVALID_PHYS) {
						gap_ok = 0;
						break;
					}
					zpage = (uint8_t*)P2V(zphys);
					memset(zpage, 0, XFS_BLOCK_SIZE);
				}
				zout = zpage;
			} else {
				if (!page) {
					phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
					if (phys == PMM_INVALID_PHYS) {
						gap_ok = 0;
						break;
					}
					page = (uint8_t*)P2V(phys);
				}
				if (XfsInodeReadBlock(mp, gfsb, page) != XFS_OK) {
					gap_ok = 0;
					break;
				}
				memset(page + off, 0, chunk);
				zout = page;
			}
			XfsDataInvalidate(mp, gfsb, 1);
			size_t got = AuVDiskWrite(mp->vdisk, xfs_fsb_to_lba(mp, gfsb), 8,
									  (uint64_t*)zout);
			XfsDataInvalidate(mp, gfsb, 1);
			if (got != XFS_BLOCK_SIZE) {
				gap_ok = 0;
				break;
			}
			gap += chunk;
		}
		if (zpage)
			AuPmmngrReleasePage(zphys);
		if (!gap_ok) {
			if (page)
				AuPmmngrReleasePage(phys);
			return 0;
		}
	}

	while (done < want) {
		/* The caller supplies a page-aligned contiguous staging buffer. */
		if (((pos + done) % XFS_BLOCK_SIZE) == 0 &&
			want - done >= 2 * XFS_BLOCK_SIZE &&
			((uintptr_t)(src + done) & (XFS_BLOCK_SIZE - 1U)) == 0) {
			uint32_t limit = (want - done) / XFS_BLOCK_SIZE;
			if (limit > XFS_WRITE_CHUNK / XFS_BLOCK_SIZE)
				limit = XFS_WRITE_CHUNK / XFS_BLOCK_SIZE;
			uint64_t run_fsb;
			uint32_t run = xfs_data_run(mp, &inode, pos + done, limit, &run_fsb);
			if (run > 1) {
				XfsDataInvalidate(mp, run_fsb, run);
				size_t got = AuVDiskWrite(
					mp->vdisk, xfs_fsb_to_lba(mp, run_fsb),
					run * (XFS_BLOCK_SIZE / XFS_SECTOR_SIZE),
					(uint64_t*)(src + done));
				XfsDataInvalidate(mp, run_fsb, run);
				if (got != (size_t)run * XFS_BLOCK_SIZE) {
					if (!mp->write_rejected_logged) {
						mp->write_rejected_logged = 1;
						UARTDebugOut("[xfs]: write rejected: read-only filesystem\r\n");
					}
					break;
				}
				file->current = run_fsb + run - 1;
				done += run * XFS_BLOCK_SIZE;
				continue;
			}
		}

		uint64_t fileoff = (uint64_t)pos + done;
		uint64_t lblk = fileoff / XFS_BLOCK_SIZE;
		uint32_t off = (uint32_t)(fileoff % XFS_BLOCK_SIZE);
		uint32_t chunk = XFS_BLOCK_SIZE - off;
		if (chunk > want - done)
			chunk = want - done;
		XfsExtent e;
		int rc = XfsBmbtLookup(mp, &inode, fileoff, &e);
		if (rc != 0 || e.unwritten)
			break;
		uint64_t fsblock = e.startblock + (lblk - e.startoff);
		if (!xfs_data_fsb_writable(mp, fsblock, 1))
			break;

		/* A full-block overwrite does not need the old contents.  When
		 * the caller's buffer is a whole page (fileserv's staging page),
		 * write it directly: one virtio request and no staging copy. */
		int full = off == 0 && chunk == XFS_BLOCK_SIZE;
		int direct = full &&
					 (((uint64_t)(uintptr_t)(src + done) &
					   (XFS_BLOCK_SIZE - 1U)) == 0);
		uint8_t* out = src + done;
		if (!direct) {
			if (!page) {
				phys = AuPmmngrAllocPage(AURORA_PAGE_NORMAL);
				if (phys == PMM_INVALID_PHYS)
					break;
				page = (uint8_t*)P2V(phys);
			}
			if (!full &&
				XfsInodeReadBlock(mp, fsblock, page) != XFS_OK)
				break;
			memcpy(page + off, src + done, chunk);
			out = page;
		}
		/* Invalidate before the attempt: a timed-out virtio request is
		 * not cancelled and may complete after this returns. */
		XfsDataInvalidate(mp, fsblock, 1);
		size_t got = AuVDiskWrite(mp->vdisk,
								  xfs_fsb_to_lba(mp, fsblock), 8,
								  (uint64_t*)out);
		XfsDataInvalidate(mp, fsblock, 1);
		if (got != XFS_BLOCK_SIZE) {
			if (!mp->write_rejected_logged) {
				mp->write_rejected_logged = 1;
				UARTDebugOut("[xfs]: write rejected: read-only filesystem\r\n");
			}
			break;
		}
		file->current = fsblock;
		done += chunk;
	}
	if (done) {
		uint32_t new_size = pos + done;
		if (new_size > inode.size) {
			xfs_put_be64(inode.raw + 56, new_size);
			if (XfsInodeWriteRaw(mp, inode.ino, inode.raw) != XFS_OK) {
				if (!mp->write_rejected_logged) {
					mp->write_rejected_logged = 1;
					UARTDebugOut("[xfs]: write rejected: read-only filesystem\r\n");
				}
				if (page)
					AuPmmngrReleasePage(phys);
				/* Only bytes still visible below the old EOF count. The
				 * failed inode write leaves the on-disk size uncertain. */
				mp->write_frozen = 1;
				size_t visible = pos < inode.size ? inode.size - pos : 0;
				if (visible > done)
					visible = done;
				file->pos = pos + (uint32_t)visible;
				file->eof = file->pos >= file->size;
				return visible;
			}
			file->size = new_size;
		}
		file->pos = new_size;
	}
	if (file->pos >= file->size)
		file->eof = 1;
	if (page)
		AuPmmngrReleasePage(phys);
	return done;
}
