/**
* @file FatDir.c
* 
* BSD 2-Clause License
*
* Copyright (c) 2022-2023, Manas Kamal Choudhury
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

#include <Fs/Fat/FatDir.h>
#include <Fs/Fat/Fat.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <string.h>
#include <_null.h>
#include <Hal/serial.h>
#include <Drivers/uart.h>
#include <Hal/lowlevel.h>

/**
 * @brief FatCreateDir -- create an empty directory
 * @param fsys -- pointer to file system
 * @param parent_clust -- parent cluster which will
 * contain the newly created directory
 * @param filename -- name of the directory
 * @return newly created directory node
 */
AuVFSNode* FatCreateDir(AuVFSNode* fsys, char* filename) {
	if (!fsys)
		return NULL;

	FatFS* _fs = (FatFS*)fsys->device;

	uint32_t parent_clust = 0;

	AuVFSNode* parent = FatFileGetParent(fsys, filename);
	if (!parent)
		parent_clust = _fs->__RootDirFirstCluster;
	else {
		parent_clust = parent->current;
	}

	if (!parent_clust)
		parent_clust = _fs->__RootDirFirstCluster;

	AuVFSNode* file = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	memset(file, 0, sizeof(AuVFSNode));

	uint64_t* buff = (uint64_t*)P2V((size_t)AuPmmngrAllocPage(AURORA_PAGE_NORMAL));
	memset(buff, 0, PAGE_SIZE);

	/* now extract only the filename from
	 * entire path */
	char* path = (char*)filename;
	char* p = strchr(path, '/');
	if (p)
		p++;

	char extract[16];
	memset(extract, 0, 16);
	while (p) {
		int i = 0;
		/* at most 15 chars: a 16-char component left extract without a
		 * terminator and the strcpy below ran off the end */
		for (i = 0; i < 15; i++) {
			if (p[i] == '/' || p[i] == '\0')
				break;
			extract[i] = p[i];
		}
		p = strchr(p + 1, '/');
		if (p) {
			p++;
			memset(extract, 0, 16);
		}
	}

	char fname[11];
	memset(fname, ' ', 11);
	FatToDOSFilename(extract, fname, 11);

	/* Check if directory already exists in parent */
	uint32_t check_clust = parent_clust;
	while (check_clust >= 2 && (!(_fs->__TotalClusters) || check_clust < _fs->__TotalClusters) && !FAT_IS_EOC(check_clust)) {
		for (int j = 0; j < _fs->__SectorPerCluster; j++) {
			memset(buff, 0, PAGE_SIZE);
			AuVDiskRead(_fs->vdisk, FatClusterToSector32(_fs, check_clust) + j, 1, buff);
			FatDir* check_dent = (FatDir*)buff;
			for (int i = 0; i < 16; i++) {
				if (check_dent->filename[0] == 0x00)
					goto create_dir_slot;
				if ((uint8_t)check_dent->filename[0] == 0xE5) {
					check_dent++;
					continue;
				}
				if (memcmp(check_dent->filename, fname, 11) == 0) {
					/* Already exists, avoid creating duplicate */
					AuPmmngrReleasePage((uint64_t)V2P((size_t)buff));
					if (parent)
						kfree(parent);
					kfree(file);
					return NULL;
				}
				check_dent++;
			}
		}
		uint32_t next_c = FatReadFAT(fsys, check_clust);
		if (FAT_IS_EOC(next_c) || next_c < 2)
			break;
		check_clust = next_c;
	}

create_dir_slot:
	while (1) {
		for (int j = 0; j < _fs->__SectorPerCluster; j++) {
			memset(buff, 0, PAGE_SIZE);
			AuVDiskRead(_fs->vdisk, FatClusterToSector32(_fs, parent_clust) + j, 1, buff);

			FatDir* dirent = (FatDir*)buff;
			for (int i = 0; i < 16; i++) {
				if (dirent->filename[0] == 0x00 || dirent->filename[0] == 0xE5) {
					/* allocate a new cluster for dir; on a full volume this
					 * used to write an entry pointing at cluster 0 */
					uint32_t cluster = FatFindFreeCluster(fsys);
					if (!cluster)
						goto create_failed;

					/* fill this direntry*/
					memcpy(dirent->filename, fname, 11);
					FatAllocCluster(fsys, cluster, FAT_EOC_MARK);
					FatClearCluster(fsys, cluster);

					dirent->attrib = FAT_ATTRIBUTE_DIRECTORY;
					dirent->first_cluster = cluster & 0x0000FFFF;
					dirent->first_cluster_hi_bytes = (cluster & 0x0FFF0000) >> 16;
					dirent->date_created = FatFormatDate();
					dirent->time_created = FatFormatTime();
					dirent->last_wrt_date = dirent->date_created;
					dirent->last_wrt_time = dirent->time_created;
					dirent->date_last_accessed = 0;
					dirent->file_size = 0;

					uint8_t* entrybuf = (uint8_t*)P2V((size_t)AuPmmngrAllocPage(AURORA_PAGE_NORMAL));
					memset(entrybuf, 0, PAGE_SIZE);

					FatDir* dot_entry = (FatDir*)entrybuf;
					memset(dot_entry, 0, sizeof(FatDir));
					memset(dot_entry->filename, 0x20, 11);
					dot_entry->filename[0] = '.';
					dot_entry->attrib = FAT_ATTRIBUTE_DIRECTORY;
					dot_entry->date_created = dirent->date_created;
					dot_entry->time_created = dirent->time_created;
					dot_entry->file_size = 0;
					dot_entry->first_cluster = dirent->first_cluster;
					dot_entry->first_cluster_hi_bytes = dirent->first_cluster_hi_bytes;
					dot_entry->last_wrt_date = dirent->last_wrt_date;
					dot_entry->last_wrt_time = dirent->last_wrt_time;

					FatDir* dotdot = (FatDir*)(entrybuf + sizeof(FatDir));
					memset(dotdot, 0, sizeof(FatDir));
					memset(dotdot->filename, 0x20, 11);
					dotdot->filename[0] = '.';
					dotdot->filename[1] = '.';
					dotdot->attrib = FAT_ATTRIBUTE_DIRECTORY;
					dotdot->date_created = dirent->date_created;
					dotdot->time_created = dirent->time_created;
					dotdot->date_last_accessed = dirent->date_last_accessed;
					dotdot->file_size = 0;

					if (parent_clust == _fs->__RootDirFirstCluster) {
						dotdot->first_cluster = 0 & 0x0000FFFF;
						dotdot->first_cluster_hi_bytes = (0 & 0x0FFF0000) >> 16;
					} else {
						dotdot->first_cluster = parent_clust & 0x0000FFFF;
						dotdot->first_cluster_hi_bytes = (parent_clust & 0x0FFF0000) >> 16;
					}

					dotdot->last_wrt_date = dirent->last_wrt_date;
					dotdot->last_wrt_time = dirent->last_wrt_time;

					FatWriteDirSector(_fs, FatClusterToSector32(_fs, cluster), entrybuf);
					FatWriteDirSector(_fs, FatClusterToSector32(_fs, parent_clust) + j, buff);

					AuPmmngrReleasePage((uint64_t)V2P((size_t)entrybuf));
					AuPmmngrReleasePage((uint64_t)V2P((size_t)buff));

					strcpy(file->filename, extract);
					file->size = 0;
					file->eof = 0;
					file->pos = 0;
					file->current = cluster;
					file->device = fsys;
					file->first_block = file->current;
					file->parent_block = parent_clust;
					file->flags |= FS_FLAG_DIRECTORY;

					aa64_data_cache_clean_range(file, sizeof(AuVFSNode));
					kfree(parent);
					return file;
				}
				dirent++;
			}
		}

		/* the next cluster, or a new one when every entry is taken */
		parent_clust = FatDirNextCluster(fsys, parent_clust);
		if (!parent_clust)
			break;
	}

create_failed:
	AuPmmngrReleasePage((uint64_t)V2P((size_t)buff));
	kfree(parent);
	kfree(file);
	return NULL;
}

/**
 * @brief FatRemoveDir -- removes an empty directory
 * @param fsys -- Pointer to file system
 * @param file -- Pointer to directory node
 * @return 0 for success, -1 for failure
 */
int FatRemoveDir(AuVFSNode* fsys, AuVFSNode* file) {
	if (!fsys || !file)
		return -1;

	FatFS* _fs = (FatFS*)fsys->device;
	if (!_fs || !_fs->vdisk)
		return -1;

	uint32_t dir_clust = file->current;
	if (dir_clust < 2)
		return -1;

	bool _is_empty = true;

	uint64_t* buff = (uint64_t*)P2V((size_t)AuPmmngrAllocPage(AURORA_PAGE_NORMAL));
	if (!buff)
		return -1;

	/* verify if the directory is empty */
	while (dir_clust >= 2 && (!(_fs->__TotalClusters) || dir_clust < _fs->__TotalClusters) && !FAT_IS_EOC(dir_clust)) {
		for (int j = 0; j < _fs->__SectorPerCluster; j++) {
			memset(buff, 0, PAGE_SIZE);
			AuVDiskRead(_fs->vdisk, FatClusterToSector32(_fs, dir_clust) + j, 1, buff);

			FatDir* dirent = (FatDir*)buff;
			for (int i = 0; i < 16; i++) {
				if (dirent->filename[0] == 0x00) {
					// End of directory entries
					goto check_done;
				}
				if ((uint8_t)dirent->filename[0] == 0xE5) {
					dirent++;
					continue;
				}
				// Ignore "." and ".."
				if (dirent->filename[0] == '.') {
					dirent++;
					continue;
				}
				// Any other entry means directory is not empty
				_is_empty = false;
				goto check_done;
			}
		}

		uint32_t next_clust = FatReadFAT(fsys, dir_clust);
		if (FAT_IS_EOC(next_clust) || next_clust < 2)
			break;
		dir_clust = next_clust;
	}

check_done:
	AuPmmngrReleasePage((uint64_t)V2P((size_t)buff));

	if (_is_empty) {
		return FatFileRemove(fsys, file);
	}

	return -1;
}

/**
* @brief FatOpenDir -- opens a directory
* @param fs -- Pointer to file system node
* @param path -- path of the directory
* @return newly opened directory node
*/
AuVFSNode* FatOpenDir(AuVFSNode* fs, char* path) {
	AuVFSNode* ret = NULL;
	if (!fs)
		return ret;
	FatFS* fatfs = (FatFS*)fs->device;
	if (!fatfs)
		return ret;
	ret = FatOpen(fs, path);
	if (ret) {
		if (ret->flags & FS_FLAG_DIRECTORY)
			UARTDebugOut("FS Flag dir \r\n");
	}
	if (ret && !(ret->flags & FS_FLAG_DIRECTORY)) {
		kfree(ret);
		return NULL;
	}
	if (!ret) {
		/* Only return root directory if requested path is "/" or empty */
		if (path && (strcmp(path, "/") == 0 || strlen(path) == 0)) {
			ret = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
			memset(ret, 0, sizeof(AuVFSNode));
			strcpy(ret->filename, "/");
			ret->current = fatfs->__RootDirFirstCluster;
			ret->size = 0;
			ret->eof = 0;
			ret->status = FS_STATUS_FOUND;
			ret->close = 0;
			ret->first_block = fatfs->__RootDirFirstCluster;
			ret->pos = 0;
			ret->device = fs;
			ret->parent_block = fatfs->__RootDirFirstCluster;
			ret->flags |= FS_FLAG_DIRECTORY;
			aa64_data_cache_clean_range(ret, sizeof(AuVFSNode));
			return ret;
		}
		return NULL;
	}
	return ret;
}

/**
 * @brief FatDirectoyRead -- read a fat directory entry
 * @param fs -- File system node
 * @param dir -- Directory file
 * @param dirent -- Aurora Directory Entry
 */
int FatDirectoryRead(AuVFSNode* fs, AuVFSNode* dir, AuDirectoryEntry* dirent) {
	if (!dirent)
		return -1;
	if (!dir)
		return -1;
	memset(dirent->filename, 0, 32);
	FatFS* fatfs = (FatFS*)fs->device;
	/* a long name's 0x0F entries come just before its short entry, so they
	 * are passed within this call */
	FatLfnName lfn;
	FatLfnReset(&lfn);

	uint32_t spc = fatfs->__SectorPerCluster ? fatfs->__SectorPerCluster : 1;
	uint32_t per_sector = fatfs->__BytesPerSector / sizeof(FatDir);
	if (!per_sector)
		per_sector = 16;

	/* Each call used to allocate a page, walk the cluster chain from the
	 * directory's first cluster and read the entry's sector -- and do all
	 * of it again for every skipped entry. Now the cluster position is
	 * cached in the directory node (the same last_resolved_* pair
	 * FatGetClusterFor uses for file offsets) and sectors come from the
	 * directory sector cache, so a listing reads each sector once. */
	for (;;) {
		int index = dirent->index;
		if (index < 0)
			goto at_end;
		uint32_t total_sector = (uint32_t)index / per_sector;
		uint32_t cluster_offset = total_sector / spc;
		uint32_t sector_in_cluster = total_sector % spc;

		uint32_t first_cluster = dir->first_block ? dir->first_block : dir->current;
		if (first_cluster < 2)
			goto at_end;

		uint32_t current_cluster;
		uint32_t walked;
		if (dir->last_resolved_cluster >= 2 && cluster_offset >= dir->last_resolved_index) {
			current_cluster = dir->last_resolved_cluster;
			walked = (uint32_t)dir->last_resolved_index;
		} else {
			/* rewound (a new listing starts at index 0) */
			current_cluster = first_cluster;
			walked = 0;
		}
		for (; walked < cluster_offset; walked++) {
			current_cluster = FatReadFAT(fs, current_cluster);
			if (FAT_IS_EOC(current_cluster) || current_cluster < 2)
				goto at_end;
		}
		dir->last_resolved_index = cluster_offset;
		dir->last_resolved_cluster = current_cluster;

		uint8_t* sector = FatDirSector(
			fatfs, FatClusterToSector32(fatfs, current_cluster) + sector_in_cluster);
		if (!sector)
			goto at_end;
		FatDir* dir_ = (FatDir*)(sector + ((index % per_sector) * sizeof(FatDir)));

		if (dir_->filename[0] == 0x00)
			goto at_end;

		if (dir_->filename[0] == 0xE5 || dir_->filename[0] == 0x05 ||
			dir_->filename[0] == 0xFF) {
			FatLfnReset(&lfn);
			dirent->index = index + 1;
			continue;
		}
		if (dir_->attrib == FAT_ATTRIBUTE_LONG_NAME) {
			FatLfnFeed(&lfn, (const uint8_t*)dir_);
			dirent->index = index + 1;
			continue;
		}
		/* Volume labels and long-name fragments carry the volume bit,
		 * hidden/system entries are not listable either.  This also
		 * covers FAT_ATTRIBUTE_LONG_NAME (0x0f). */
		if (dir_->attrib & (FAT_ATTRIBUTE_HIDDEN | FAT_ATTRIBUTE_SYSTEM |
							FAT_ATTRIBUTE_VOLUME)) {
			dirent->index = index + 1;
			continue;
		}

		const char* long_name = FatLfnTake(&lfn, dir_->filename);
		if (long_name && strlen(long_name) < 32)
			strcpy(dirent->filename, long_name);
		else {
			FatFromDosToFilename(dirent->filename, (char*)dir_->filename);
			/* Windows NT's case bits (mtools writes them): a lower case
			 * name or extension stored in the short entry */
			bool lower_base = (dir_->reserved & 0x08) != 0, lower_ext = (dir_->reserved & 0x10) != 0;
			bool in_ext = false;
			for (char* c = dirent->filename; *c; c++) {
				if (*c == '.')
					in_ext = true;
				else if (*c >= 'A' && *c <= 'Z' && (in_ext ? lower_ext : lower_base))
					*c += 32;
			}
		}
		FatLfnReset(&lfn);
		dirent->size = dir_->file_size;
		dirent->time = dir_->time_created;
		dirent->date = dir_->date_created;
		dirent->flags = (dir_->attrib & FAT_ATTRIBUTE_DIRECTORY) ?
			FS_FLAG_DIRECTORY : FS_FLAG_GENERAL;
		dirent->index = index + 1;
		return 0;
	}

at_end:
	dirent->index = -1;
	return -1;
}
