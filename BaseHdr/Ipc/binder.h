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

#ifndef __BINDER_H__
#define __BINDER_H__

/*
 * Binder IPC (Ipc/binder.c): the Android interprocess call mechanism,
 * answering the Linux binder driver's interface (/dev/binder, /dev/hwbinder,
 * /dev/vndbinder) for PROCESS_TYPE_LINUX guests.
 *
 * The numbers and structure layouts below are that interface as user space
 * (libbinder, libhwbinder, servicemanager) speaks it, 64-bit, protocol
 * version 8.
 */

#include <stdint.h>
#include <process.h>

#define BINDER_CTX_BINDER	 0
#define BINDER_CTX_HWBINDER	 1
#define BINDER_CTX_VNDBINDER 2
#define BINDER_CTX_COUNT	 3

#define BINDER_PROTOCOL_VERSION 8

/* ioctls */
#define BINDER_WRITE_READ				   0xC0306201u
#define BINDER_SET_IDLE_TIMEOUT			   0x40086203u
#define BINDER_SET_MAX_THREADS			   0x40046205u
#define BINDER_SET_IDLE_PRIORITY		   0x40046206u
#define BINDER_SET_CONTEXT_MGR			   0x40046207u
#define BINDER_THREAD_EXIT				   0x40046208u
#define BINDER_VERSION					   0xC0046209u
#define BINDER_GET_NODE_DEBUG_INFO		   0xC018620Bu
#define BINDER_GET_NODE_INFO_FOR_REF	   0xC018620Cu
#define BINDER_SET_CONTEXT_MGR_EXT		   0x4018620Du
#define BINDER_FREEZE					   0x400C620Eu
#define BINDER_GET_FROZEN_INFO			   0xC00C620Fu
#define BINDER_ENABLE_ONEWAY_SPAM_DETECTION 0x40046210u
#define BINDER_GET_EXTENDED_ERROR		   0xC00C6211u

/* commands user space writes */
#define BC_TRANSACTION				 0x40406300u
#define BC_REPLY					 0x40406301u
#define BC_ACQUIRE_RESULT			 0x40046302u
#define BC_FREE_BUFFER				 0x40086303u
#define BC_INCREFS					 0x40046304u
#define BC_ACQUIRE					 0x40046305u
#define BC_RELEASE					 0x40046306u
#define BC_DECREFS					 0x40046307u
#define BC_INCREFS_DONE				 0x40106308u
#define BC_ACQUIRE_DONE				 0x40106309u
#define BC_ATTEMPT_ACQUIRE			 0x4008630Au
#define BC_REGISTER_LOOPER			 0x0000630Bu
#define BC_ENTER_LOOPER				 0x0000630Cu
#define BC_EXIT_LOOPER				 0x0000630Du
#define BC_REQUEST_DEATH_NOTIFICATION 0x400C630Eu
#define BC_CLEAR_DEATH_NOTIFICATION	 0x400C630Fu
#define BC_DEAD_BINDER_DONE			 0x40086310u
#define BC_TRANSACTION_SG			 0x40486311u
#define BC_REPLY_SG					 0x40486312u

/* returns the driver writes */
#define BR_ERROR						 0x80047200u
#define BR_OK							 0x00007201u
#define BR_TRANSACTION_SEC_CTX			 0x80487202u
#define BR_TRANSACTION					 0x80407202u
#define BR_REPLY						 0x80407203u
#define BR_ACQUIRE_RESULT				 0x80047204u
#define BR_DEAD_REPLY					 0x00007205u
#define BR_TRANSACTION_COMPLETE			 0x00007206u
#define BR_INCREFS						 0x80107207u
#define BR_ACQUIRE						 0x80107208u
#define BR_RELEASE						 0x80107209u
#define BR_DECREFS						 0x8010720Au
#define BR_NOOP							 0x0000720Cu
#define BR_SPAWN_LOOPER					 0x0000720Du
#define BR_FINISHED						 0x0000720Eu
#define BR_DEAD_BINDER					 0x8008720Fu
#define BR_CLEAR_DEATH_NOTIFICATION_DONE 0x80087210u
#define BR_FAILED_REPLY					 0x00007211u
#define BR_FROZEN_REPLY					 0x00007212u
#define BR_ONEWAY_SPAM_SUSPECT			 0x00007213u

/* object types in a transaction's data */
#define BINDER_TYPE_BINDER		0x73622A85u
#define BINDER_TYPE_WEAK_BINDER 0x77622A85u
#define BINDER_TYPE_HANDLE		0x73682A85u
#define BINDER_TYPE_WEAK_HANDLE 0x77682A85u
#define BINDER_TYPE_FD			0x66642A85u
#define BINDER_TYPE_FDA			0x66646185u
#define BINDER_TYPE_PTR			0x70742A85u

#define FLAT_BINDER_FLAG_PRIORITY_MASK	 0x000000FFu
#define FLAT_BINDER_FLAG_ACCEPTS_FDS	 0x00000100u
#define FLAT_BINDER_FLAG_TXN_SECURITY_CTX 0x00001000u
#define BINDER_BUFFER_FLAG_HAS_PARENT	 0x01u

/* transaction flags */
#define TF_ONE_WAY	   0x01u
#define TF_ROOT_OBJECT 0x04u
#define TF_STATUS_CODE 0x08u
#define TF_ACCEPT_FDS  0x10u
#define TF_CLEAR_BUF   0x20u

typedef struct _binder_write_read_ {
	uint64_t write_size, write_consumed, write_buffer;
	uint64_t read_size, read_consumed, read_buffer;
} binder_write_read_t;

typedef struct _binder_transaction_data_ {
	uint64_t target; /* handle (low 32 bits) or the node's pointer */
	uint64_t cookie;
	uint32_t code;
	uint32_t flags;
	int32_t sender_pid;
	uint32_t sender_euid;
	uint64_t data_size;
	uint64_t offsets_size;
	uint64_t buffer;  /* data */
	uint64_t offsets; /* offsets of the objects in data */
} binder_transaction_data_t;

/* a flat_binder_object: BINDER, WEAK_BINDER, HANDLE, WEAK_HANDLE */
typedef struct _binder_flat_object_ {
	uint32_t type;
	uint32_t flags;
	uint64_t binder; /* pointer, or the handle in the low 32 bits */
	uint64_t cookie;
} binder_flat_object_t;

typedef struct _binder_fd_object_ {
	uint32_t type;
	uint32_t pad;
	uint64_t fd; /* low 32 bits */
	uint64_t cookie;
} binder_fd_object_t;

typedef struct _binder_buffer_object_ {
	uint32_t type;
	uint32_t flags;
	uint64_t buffer;
	uint64_t length;
	uint64_t parent;
	uint64_t parent_offset;
} binder_buffer_object_t;

typedef struct _binder_fda_object_ {
	uint32_t type;
	uint32_t pad;
	uint64_t num_fds;
	uint64_t parent;
	uint64_t parent_offset;
} binder_fda_object_t;

/* the Linux layer's hooks (Hal/linux_abi.c) */
void* AuBinderOpen(AuProcess* proc, int ctx, bool nonblock);
/* the descriptor's last reference, or its owner, closed it */
void AuBinderRelease(void* bp, AuProcess* closer, bool last);
int64_t AuBinderIoctl(void* bp, uint32_t cmd, uint64_t arg, uint64_t keep_x0);
int64_t AuBinderMmap(void* bp, AuProcess* proc, uint64_t len, int prot);
/* poll / epoll: work waiting for the calling thread */
bool AuBinderPollReady(void* bp);

#endif
