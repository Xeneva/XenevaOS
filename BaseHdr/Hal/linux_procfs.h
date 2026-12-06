/**
* BSD 2-Clause License
*
* Copyright (c) 2022-2026, Manas Kamal Choudhury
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

#ifndef __LINUX_PROCFS_H__
#define __LINUX_PROCFS_H__

/*
 * /proc and /sys files for PROCESS_TYPE_LINUX guests (Hal/linux_procfs.c),
 * generated when opened: /proc/self (or /proc/<pid>, /proc/thread-self)
 * maps, stat, status, cmdline, comm; /proc/cpuinfo, meminfo, uptime,
 * version; /sys/devices/system/cpu/online, possible, present.
 *
 * Also the one close every Linux descriptor goes through: the layer's own
 * nodes (eventfd, epoll, generated files) are not VFS files.
 */

#include <stdint.h>
#include <stddef.h>
#include <process.h>
#include <Fs/vfs.h>

/* open: 1 when the path is not under /proc or /sys (the VFS opens it),
 * else the new descriptor or -errno */
int64_t AuLinuxProcOpen(AuProcess* proc, const char* path);
/* stat: 1 not ours, 0 exists (*is_dir set), -errno */
int AuLinuxProcStat(AuProcess* proc, const char* path, bool* is_dir);

/* a generated file: read at off (-1: at the descriptor's position, which
 * advances) */
bool AuLinuxGenIs(AuVFSNode* node);
int64_t AuLinuxGenRead(AuVFSNode* node, void* buf, size_t len, int64_t off);

/* /dev/null, /dev/zero, /dev/urandom, /dev/random: 1 when path is none
 * of them, else the new descriptor or -errno */
int64_t AuLinuxDevOpen(AuProcess* proc, const char* path);
bool AuLinuxDevIs(AuVFSNode* node);
int64_t AuLinuxDevIO(AuVFSNode* node, void* buf, size_t len, bool write);

/* a node of the Linux layer itself (eventfd, epoll, generated file) */
bool AuLinuxSpecialIs(AuVFSNode* node);
/* close fd of proc (the calling process): 0 or -EBADF */
int AuLinuxClose(AuProcess* proc, int fd);

#endif
