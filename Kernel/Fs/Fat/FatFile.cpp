/**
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

#include <Fs/Fat/Fat.h>
#include <Fs/vdisk.h>
#include <Fs/vfs.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <string.h>
#include <Hal/serial.h>
#include <_null.h>
#include <aucon.h>

/*
 * FatFileGetParent -- Returns the parent directory file
 * for a new file
 * @param fsys -- Pointer to file system
 * @param filename -- file path and name to look upon
 */
AuVFSNode* FatFileGetParent(AuVFSNode* fsys, const char* filename) {
	if (!fsys)
		return NULL;
	FatFS* _fs = (FatFS*)fsys->device;
	AuVFSNode* parent = NULL;
	AuVFSNode* retfile =(AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	memset(retfile, 0, sizeof(AuVFSNode));
	char* path = (char*)filename;
	SeTextOut("FatFileGetParent -> %s \r\n", path);
	char* p = strchr(path, '/');
	if(p)
		p++;
	bool is_root = true;
	
	while (p) {
		char pathname[16];
		int i = 0;
		for (i = 0; i < 16; i++) {
			if (p[i] == '/' || p[i] == '\0')
				break;
			pathname[i] = p[i];
		}
		pathname[i] = 0;
		if (is_root) {
			parent = FatLocateDir(fsys, pathname);
			if (parent) {
				memcpy(retfile, parent, sizeof(AuVFSNode));
				kfree(parent);
			}
			is_root = false;
		}
		else {
			parent = FatLocateSubDir(fsys, parent, pathname);
			if (parent) {
				memcpy(retfile, parent, sizeof(AuVFSNode));
				kfree(parent);
			}
		}
		p = strchr(p + 1, '/');
		if (p)
			p++;
	}

	if (!retfile) {
		memset(retfile, 0, sizeof(AuVFSNode));
		retfile->current = _fs->__RootDirFirstCluster;
		retfile->first_block = _fs->__RootDirFirstCluster;
		retfile->flags |= FS_FLAG_DIRECTORY;
	}
	return retfile;
}
/*
 * FatCreateFile -- Creates a blank file 
 * @param fsys -- Pointer to file system
 * @param parent_cluster -- Parent cluster, if it's
 * 0 then parent_cluster equals to root_cluster
 * @param filename -- name of the file
 */
AuVFSNode* FatCreateFile(AuVFSNode* fsys, char* filename) {
	if (!fsys)
		return NULL;
	FatFS* _fs = (FatFS*)fsys->device;

	SeTextOut("Creating file -> %s \r\n", filename);
	AuVFSNode* parent = FatFileGetParent(fsys, filename);
	if (!parent)
		return NULL;
	
	uint32_t parent_cluster = parent->current;
	if (!parent_cluster)
		parent_cluster = _fs->__RootDirFirstCluster;

	AuVFSNode* file = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	memset(file, 0, sizeof(AuVFSNode));

	uint64_t* buff = (uint64_t*)P2V((size_t)AuPmmngrAlloc());
	memset(buff, 0, PAGE_SIZE);

	char* path = (char*)filename;
	char* p = strchr(path, '/');
	if (p)
		p++;

	char extract[16];
	memset(extract, 0, 16);
	while (p) {
		int i = 0;
		for (i = 0; i < 16; i++) {
			if (p[i] == '/' || p[i] == '\0')
				break;
			extract[i] = p[i];
		}
		p = strchr(p + 1, '/');
		if (p)
			p++;
	}

	char fname[11];
	memset(fname, 0, 11);
	FatToDOSFilename(extract, fname, 11);
	//fname[11] = 0;
	SeTextOut("File name extracted -> %s \r\n", fname);

	while (1) {
		for (int j = 0; j < _fs->__SectorPerCluster; j++) {
			memset(buff, 0, PAGE_SIZE);
			AuVDiskRead(_fs->vdisk, FatClusterToSector32(_fs, parent_cluster) + j, 1, (uint64_t*)V2P((size_t)buff));

			FatDir *dirent = (FatDir*)buff;
			for (int i = 0; i < 16; i++) {
				if ((dirent->filename[0] == 0x00) || (dirent->filename[0] == 0xE5)) {
					memcpy(dirent->filename, fname, 11);

					uint32_t cluster = FatFindFreeCluster(fsys);
					if (!cluster ||
						!FatAllocCluster(fsys, cluster, FAT_EOC_MARK) ||
						!FatClearCluster(fsys, cluster)) {
						if (cluster)
							FatAllocCluster(fsys, cluster, 0);
						AuPmmngrFree((void*)V2P((size_t)buff));
						kfree(parent);
						kfree(file);
						return NULL;
					}
					SeTextOut("Creating the flie %s cluster -> %x \r\n", fname, cluster);
					dirent->attrib = FAT_ATTRIBUTE_ARCHIVE;
					dirent->first_cluster = (uint16_t)(cluster & 0x0000FFFF);
					dirent->first_cluster_hi_bytes = (uint16_t)((cluster & 0x0FFF0000) >> 16);
					dirent->date_created = FatFormatDate();
					dirent->time_created = FatFormatTime();
					dirent->last_wrt_date = dirent->date_created;
					dirent->last_wrt_time = dirent->time_created;
					dirent->date_last_accessed = dirent->date_created;
					dirent->file_size = 0; //by default, 0 bytes

					uint64_t sector = FatClusterToSector32(_fs, parent_cluster);
					SeTextOut("sector -> %d , sector -> %d \r\n", sector, sector + j);
					SeTextOut("Parent cluster -> %d \r\n", parent_cluster);
					SeTextOut("Cluster begin lba -> %d \r\n", _fs->__ClusterBeginLBA);
					SeTextOut("Sectors/c -> %d \r\n", _fs->__SectorPerCluster);
					SeTextOut("ROOT Cluster -> %d \r\n", _fs->__RootDirFirstCluster);
					AuVDiskWrite(_fs->vdisk, sector + j, 1, (uint64_t*)V2P((size_t)buff));

					SeTextOut("File created \r\n");
				
					AuPmmngrFree((void*)V2P((size_t)buff));


					strcpy(file->filename, extract);
					file->size = dirent->file_size;
					file->eof = 0;
					file->pos = 0;
					file->current = cluster;
					file->first_block = cluster;
					file->parent_block = parent_cluster;
					file->device = fsys;
					file->flags |= FS_FLAG_GENERAL;
					file->status = FS_STATUS_FOUND;
					kfree(parent);
					return file;
				}
				dirent++;
			}
		}
		parent_cluster = FatReadFAT(fsys, parent_cluster);
		if (parent_cluster == (FAT_EOC_MARK & 0x0FFFFFFF))
			break;
			/* actually, here we need to allocate a new
			 * cluster and write it to root cluster
			 * so that root directory expands
			 */
	}
	kfree(parent);
	kfree(file);
	return NULL;
}

/*
 * FatFileUpdateSize -- writes the file's actual logical end offset.
 */
static bool FatFileDiskIO(FatFS* fs, uint64_t lba, uint32_t count,
						  void* buffer, bool write) {
	if (!fs || !fs->vdisk || !buffer || !count || !fs->__BytesPerSector)
		return false;
	const size_t result = write ?
		AuVDiskWrite(fs->vdisk, lba, count,
			(uint64_t*)V2P((size_t)buffer)) :
		AuVDiskRead(fs->vdisk, lba, count,
			(uint64_t*)V2P((size_t)buffer));
	return result == count ||
		result == (size_t)count * fs->__BytesPerSector;
}

bool FatFileUpdateSize(AuVFSNode* fsys, AuVFSNode* file, size_t size) {
	if (!fsys || !file || !file->parent_block || !fsys->device)
		return false;
	FatFS *_fs = (FatFS*)fsys->device;
	uint32_t dir_cluster = file->parent_block;
	char fname[12] = {};
	FatToDOSFilename(file->filename, fname, 11);
	uint64_t* buff = (uint64_t*)P2V((size_t)AuPmmngrAlloc());
	if (!buff)
		return false;
	bool found = false;
	while (1) {
		for (uint32_t j = 0; j < _fs->__SectorPerCluster; j++) {
			memset(buff, 0, PAGE_SIZE);
			if (!FatFileDiskIO(_fs,
					FatClusterToSector32(_fs, dir_cluster) + j, 1,
					buff, false)) {
				AuPmmngrFree((void*)V2P((size_t)buff));
				return false;
			}
			FatDir *dirent = (FatDir*)buff;
			const uint32_t entries = _fs->__BytesPerSector / sizeof(FatDir);
			for (uint32_t i = 0; i < entries; i++, dirent++) {
				char name[12] = {};
				memcpy(name, dirent->filename, 11);
				if (strcmp(fname, name) == 0) {
					dirent->file_size = (uint32_t)size;
					found = FatFileDiskIO(_fs,
						FatClusterToSector32(_fs, dir_cluster) + j, 1,
						buff, true);
					AuPmmngrFree((void*)V2P((size_t)buff));
					if (found)
						file->size = (uint32_t)size;
					return found;
				}
			}
		}
		const uint32_t next = FatReadFAT(fsys, dir_cluster);
		if (FAT_IS_EOC(next) || next < 2)
			break;
		dir_cluster = next;
	}
	AuPmmngrFree((void*)V2P((size_t)buff));
	return false;
}


/*
* FatFileUpdateFilename -- updates the current file name
* @param fsys -- Pointer to file system
* @param file -- Pointer to file
* @param newname -- new filename
*/
int FatFileUpdateFilename(AuVFSNode* fsys, AuVFSNode* file, char* newname) {
	if (!fsys)
		return -1;
	if (!file)
		return -1;
	/*if (!file->parent_block)
	return;*/
	FatFS *_fs = (FatFS*)fsys->device;

	uint32_t dir_cluster = file->parent_block;

	char fname[11];
	memset(fname, 0, 11);
	FatToDOSFilename(file->filename, fname, 11);
	//fname[11] = 0;

	char nname[11];
	memset(nname, 0, 11);
	FatToDOSFilename(newname, nname, 11);
	//nname[11] = 0;

	uint64_t* buff = (uint64_t*)P2V((size_t)AuPmmngrAlloc());
	memset(buff, 0, PAGE_SIZE);

	while (1) {
		for (int j = 0; j < _fs->__SectorPerCluster; j++) {
			memset(buff, 0, PAGE_SIZE);
			AuVDiskRead(_fs->vdisk, FatClusterToSector32(_fs, dir_cluster) + j, 1, (uint64_t*)V2P((size_t)buff));

			FatDir *dirent = (FatDir*)buff;
			for (int i = 0; i < 16; i++) {
				char name[11];
				memcpy(name, dirent->filename, 11);
				//name[11] = 0;

				if (strcmp(name, fname) == 0) {
					memcpy(dirent->filename, nname, 11);
					AuVDiskWrite(_fs->vdisk, FatClusterToSector32(_fs, dir_cluster) + j, 1, (uint64_t*)V2P((size_t)buff));
					AuPmmngrFree((void*)V2P((size_t)buff));
					return 0;
				}
				dirent++;
			}
		}

		dir_cluster = FatReadFAT(fsys, dir_cluster);
		if (dir_cluster == (FAT_EOC_MARK & 0x0FFFFFFF)) 
			break;
	}
		
	return -1;
}


/*
 * FatFileWriteContent -- write contents to fat file (4kib)
 * @param fsys -- Pointer to file system node
 * @param first_cluster -- first cluster of the file
 * @param buffer -- buffer to write
 */
bool FatFileWriteContent(AuVFSNode* fsys, AuVFSNode* file,
						 uint8_t* buffer, size_t length) {
	if (!fsys || !file || !buffer || !fsys->device)
		return false;
	FatFS* _fs = (FatFS*)fsys->device;
	const size_t cluster_sz = _fs->cluster_sz_in_bytes;
	if (!cluster_sz || cluster_sz > PAGE_SIZE || !length)
		return false;
	uint64_t* buff = (uint64_t*)P2V((size_t)AuPmmngrAlloc());
	if (!buff)
		return false;
	uint32_t cluster = file->current;
	uint32_t prev_cluster = 0;
	uint32_t appended_cluster = 0;
	bool reserved = false;
	bool linked = false;
	auto rollback = [&]() -> bool {
		if (!appended_cluster)
			return true;
		/* Unlink the old tail before releasing a reserved cluster. */
		if (linked) {
			if (!FatAllocCluster(fsys, prev_cluster, FAT_EOC_MARK))
				return false;
			linked = false;
		}
		if (reserved) {
			if (!FatAllocCluster(fsys, appended_cluster, 0))
				return false;
			reserved = false;
		}
		return true;
	};
	if (file->eof) {
		const uint32_t new_cluster = FatFindFreeCluster(fsys);
		if (!new_cluster) {
			AuPmmngrFree((void*)V2P((size_t)buff));
			return false;
		}
		prev_cluster = cluster;
		appended_cluster = new_cluster;
		/* Reserve and terminate the new entry before publishing the link. */
		if (!FatAllocCluster(fsys, new_cluster, FAT_EOC_MARK)) {
			AuPmmngrFree((void*)V2P((size_t)buff));
			return false;
		}
		reserved = true;
		if (!FatAllocCluster(fsys, prev_cluster, new_cluster)) {
			rollback();
			AuPmmngrFree((void*)V2P((size_t)buff));
			return false;
		}
		linked = true;
		if (!FatClearCluster(fsys, new_cluster)) {
			rollback();
			AuPmmngrFree((void*)V2P((size_t)buff));
			return false;
		}
		cluster = new_cluster;
	}
	if (cluster < 2 || FAT_IS_EOC(cluster) ||
		cluster == (FAT_BAD_CLUSTER & 0x0FFFFFFF)) {
		rollback();
		AuPmmngrFree((void*)V2P((size_t)buff));
		return false;
	}
	if (length > cluster_sz)
		length = cluster_sz;
	memcpy(buff, buffer, length);
	if (length < cluster_sz)
		memset((uint8_t*)buff + length, 0, cluster_sz - length);
	const size_t wrote = AuVDiskWrite(_fs->vdisk,
		FatClusterToSector32(_fs, cluster), _fs->__SectorPerCluster,
		(uint64_t*)V2P((uint64_t)buff));
	const bool write_ok = wrote == _fs->__SectorPerCluster ||
		wrote == cluster_sz;
	if (!write_ok) {
		rollback();
		AuPmmngrFree((void*)V2P((size_t)buff));
		return false;
	}
	file->pos++;
	const uint32_t return_cluster = appended_cluster ? FAT_EOC_MARK :
		FatReadFAT(fsys, cluster);
	if (!appended_cluster && !return_cluster) {
		AuPmmngrFree((void*)V2P((size_t)buff));
		return false;
	}
	if (FAT_IS_EOC(return_cluster))
		file->eof = 1;
	else
		cluster = return_cluster;
	file->current = cluster;
	AuPmmngrFree((void*)V2P((size_t)buff));
	return true;
}

/*
 * FatFileWriteDone -- sets the current position
 * to first cluster 
 * @param file -- Pointer to file 
 */
void FatFileWriteDone(AuVFSNode* file) {
	file->current = file->first_block;
	file->eof = 0;
	file->pos = 0;
}

/*
 * FatWrite -- write callback
 * @param fsys -- pointer to file system
 * @param file -- pointer to file
 * @param buffer -- buffer to write
 * @param length -- bytes needed to write
 */
size_t FatWrite(AuVFSNode* fsys, AuVFSNode* file, uint64_t* buffer, uint32_t length) {
	if (!fsys || !file || !buffer || !length || !fsys->device)
		return 0;
	FatFS* _fs = (FatFS*)fsys->device;
	const size_t cluster_sz = _fs->cluster_sz_in_bytes;
	if (!cluster_sz)
		return 0;
	const size_t start = (size_t)file->pos * cluster_sz;
	uint8_t* src = (uint8_t*)buffer;
	size_t written = 0;
	while (written < length) {
		size_t chunk = length - written;
		if (chunk > cluster_sz)
			chunk = cluster_sz;
		if (!FatFileWriteContent(fsys, file, src + written, chunk))
			break;
		written += chunk;
	}
	if (!written)
		return 0;
	const size_t end = start + written;
	const size_t actual_size = file->size > end ? file->size : end;
	if (!FatFileUpdateSize(fsys, file, actual_size))
		return 0;
	return written;
}

/*
 * FatFileClearDirEntry -- clears an entry of a directory
 * @param fsys -- Pointer to file system node
 * @param file -- Pointer to file
 */
int FatFileClearDirEntry(AuVFSNode* fsys, AuVFSNode* file) {
	if (!fsys)
		return -1;
	if (!file)
		return -1;
	
	FatFS* _fs = (FatFS*)fsys->device;

	uint32_t dir_clust = file->parent_block;
	if (!dir_clust) {
		SeTextOut("FatFileClearDirEntry: no parent directory %x \r\n", dir_clust);
		return 1;
	}

	char fname[11];
	memset(fname, 0, 11);
	FatToDOSFilename(file->filename, fname, 11);
	fname[11] = 0;
	SeTextOut("Dir clust -> %x \r\n", dir_clust);
	uint64_t* buff = (uint64_t*)P2V((size_t)AuPmmngrAlloc());
	memset(buff, 0, PAGE_SIZE);

	while (1) {
		for (int j = 0; j < _fs->__SectorPerCluster; j++) {
			memset(buff, 0, PAGE_SIZE);
			AuVDiskRead(_fs->vdisk, FatClusterToSector32(_fs, dir_clust) + j, 1, (uint64_t*)V2P((size_t)buff));

			FatDir *dirent = (FatDir*)buff;
			for (int i = 0; i < 16; i++) {
				char name[11];
				memcpy(name, dirent->filename, 11);
				name[11] = 0;
				if (strcmp(name, fname) == 0) {
					memset(dirent, 0, sizeof(FatDir));
					SeTextOut("Dir clearing found \r\n");
					dirent->filename[0] = 0xE5;
					AuVDiskWrite(_fs->vdisk, FatClusterToSector32(_fs, dir_clust) + j, 1, (uint64_t*)V2P((size_t)buff));
					AuPmmngrFree((void*)V2P((size_t)buff));
					return 0;
				}
				dirent++;
			}
		}

		dir_clust = FatReadFAT(fsys, dir_clust);
		if (dir_clust == (FAT_EOC_MARK & 0x0FFFFFFF)) 
			break;

	}
	return -1;
}

/*
 * FatFileRemove -- remove a file 
 * @param fsys -- Pointer to file
 * @param file -- file to remove
 */
int FatFileRemove(AuVFSNode* fsys, AuVFSNode* file) {
	if (!fsys)
		return 1;
	if (!file)
		return 1;

	uint32_t parent_clust = file->parent_block;
	if (!parent_clust)
		return 1;

	/* because we will iterate all clusters from
	 * first one
	 */
	if (file->current != file->first_block)
		file->current = file->first_block;

	uint32_t cluster = file->current;
	while (1) {
		uint32_t next_cluster = FatReadFAT(fsys, cluster);
		if (next_cluster == (FAT_EOC_MARK & 0x0fffffff)) {
			SeTextOut("EOC mark found in cluster -> %x \n", cluster);
			FatAllocCluster(fsys, cluster, 0x00);
			break;
		}
		else {
			FatAllocCluster(fsys, cluster, 0x00);
		}
		cluster = next_cluster;
	}

	/* clear the dir entry */
	FatFileClearDirEntry(fsys, file);
	return 0;
}

