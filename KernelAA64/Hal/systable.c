/**
* @file systable.c
* 
* BSD 2-Clause License
*
* Copyright (c) 2023-2025, Manas Kamal Choudhury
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

#include <Hal/linux_signal.h>
#include <Hal/percpu.h>
#include <Hal/smp.h>
#include <stdint.h>
#include <Drivers/uart.h>
#include <Hal/lowlevel.h>
#include <Hal/cpu.h>
#include <Hal/sched.h>
#include <_null.h>
#include <Serv/sysserv.h>
#include <Serv/syscall.h>
#include <process.h>
#include <Fs/srvfs.h>
#include <Mm/shm.h>
#include <Mm/mmap.h>
#include <aucon.h>
#include <ftmngr.h>
#include <Fs/vfs.h>
#include <Fs/tty.h>
#include <Fs/vdisk.h>
#include <Net/socket.h>
#include <Hal/AA64/profile.h>
#include <Cred/group.h>
#include <Cred/cred.h>
#include <proctoken.h>
#include <Fs/pipe.h>
#include <power.h>
#include <Log/_print.h>
#include <Log/klog.h>
#include <timer.h>
#include <bordoisila_ptr.h>
#include <Sync/poll.h>
#include <Sync/futex.h>
#include <Fs/vfsmod.h>
#include <Mm/pmmngr.h>
#include <Mm/weight_cache.h>

AuRegisters* svcCurrentRegs;

/*
 * The syscall entry state an AArch64 handler has to put back before its
 * exception return: a component that enables interrupts during the call can
 * leave ELR_EL1/SPSR_EL1 holding a nested exception's values. x86_64 keeps
 * the return state in the frame itself, nothing to save.
 */
#ifdef ARCH_ARM64
#define SYSCALL_ENTRY_STATE_SAVE()                                                                 \
	uint64_t syscall_elr;                                                                          \
	uint64_t syscall_spsr = read_spsr_el1();                                                       \
	__asm__ volatile("mrs %0, elr_el1" : "=r"(syscall_elr))
#define SYSCALL_ENTRY_STATE_RESTORE()                                                              \
	do {                                                                                           \
		__asm__ volatile("msr elr_el1, %0" : : "r"(syscall_elr));                                  \
		__asm__ volatile("msr spsr_el1, %0" : : "r"(syscall_spsr));                                \
	} while (0)
#else
#define SYSCALL_ENTRY_STATE_SAVE()	  ((void)0)
#define SYSCALL_ENTRY_STATE_RESTORE() ((void)0)
#endif

/* Syscall function format */
typedef int64_t (*syscall_func)(
	int64_t param1, int64_t param2, int64_t param3, int64_t param4, int64_t param5, int64_t param6);

uint64_t null_call(int64_t param1,
				   int64_t param2,
				   int64_t param3,
				   int64_t param4,
				   int64_t param5,
				   int64_t param6) {
	UARTDebugOut("Null call initiated \r\n");
	return 1;
}

extern uint64_t read_sp();

uint64_t test_call() {
	UARTDebugOut("Test call initiated \r\n");
	return 100;
}

#define _UTSNAME_LENGTH 256

struct utsname {
	char sysname[_UTSNAME_LENGTH];
	char nodename[_UTSNAME_LENGTH];
	char release[_UTSNAME_LENGTH];
	char version[_UTSNAME_LENGTH];
	char machine[_UTSNAME_LENGTH];
	char domainname[_UTSNAME_LENGTH];
	char osrelease[_UTSNAME_LENGTH];
};

/**
 * @brief ExecUname -- uname system call
 * @param name -- Pointer to user space utsname structure
 */
int ExecUname(struct utsname* name) {
	if (!name)
		return 1;
	if (!__BORDOISILA_UBUF_VALIDATE(name, sizeof(struct utsname))) {
		UARTDebugOut("ExecUname system call, invalid user buffer : %x \r\n", name);
		return 1;
	}
	//check for pointer validation of name
	strcpy(name->sysname, XENEVA_OS_NAME);
	strcpy(name->nodename, XENEVA_OS_NODENAME);
	strcpy(name->release, XENEVA_KERNEL_RELEASE);
	strcpy(name->version,
		   XENEVA_KERNEL_VERSION " #" XENEVA_KERNEL_BUILD " " XENEVA_KERNEL_BUILD_TAG);
	strcpy(name->machine, XENEVA_KERNEL_MACHINE);
	strcpy(name->domainname, " ");
	strcpy(name->osrelease, XENEVA_OS_RELEASE);
	return 0;
}

/**
 * @brief GetCPUStats -- SYS_GET_CPU_STATS, per core usage counters
 * @param buf -- user array of AuCPUStats (XECpuStats)
 * @param max -- capacity of buf
 * @return number of entries written, -1 on a bad buffer
 */
int GetCPUStats(AuCPUStats* buf, int max) {
	if (!buf || max <= 0)
		return -1;
	if (max > AU_MAX_CPUS)
		max = AU_MAX_CPUS;
	if (!__BORDOISILA_UBUF_VALIDATE(buf, (size_t)max * sizeof(AuCPUStats)))
		return -1;
	return AA64SMPGetCPUStats(buf, max);
}

/* SYS_GET_MEM_STATS layouts, mirrored by XEMemStats / XEProcMem in XEClib _keproc.h */
typedef struct _au_mem_stats_ {
	uint64_t total_bytes, used_bytes, free_bytes;
	uint64_t wcache_bytes;          /* LLM weight cache reserved at boot (counted in used) */
	uint64_t wcache_resident_bytes; /* frames holding weights */
	uint64_t wcache_pinned_bytes;   /* frames pinned or mapped by a model */
	uint32_t nproc;                 /* processes in the system (may exceed what was written) */
	uint32_t reserved;
} AuMemStats;

typedef struct _au_proc_mem_ {
	char name[16];
	int32_t pid;
	uint32_t reserved;
	uint64_t heap_bytes;   /* grown heap (approximate: trims are not subtracted) */
	uint64_t mmap_bytes;
	uint64_t image_bytes;
	uint64_t shm_bytes;    /* not tracked yet: 0 */
} AuProcMem;

extern AuProcess* proc_first;

/**
 * @brief GetMemStats -- SYS_GET_MEM_STATS, system memory, the LLM weight
 * cache and per process memory for the monitor
 * @param st -- user AuMemStats
 * @param procs -- user array of AuProcMem, may be NULL
 * @param max -- capacity of procs
 * @return processes written, -1 on a bad buffer
 */
int GetMemStats(AuMemStats* st, AuProcMem* procs, int max) {
	if (!st || !__BORDOISILA_UBUF_VALIDATE(st, sizeof(AuMemStats)))
		return -1;
	if (!procs || max < 0)
		max = 0;
	if (max > 256)
		max = 256;
	if (max && !__BORDOISILA_UBUF_VALIDATE(procs, (size_t)max * sizeof(AuProcMem)))
		return -1;
	memset(st, 0, sizeof(AuMemStats));
	AuPmmStats pm;
	AuPmmngrGetStats(&pm);
	st->total_bytes = pm.managed_pages * PAGE_SIZE;
	st->used_bytes = pm.allocated_pages * PAGE_SIZE;
	st->free_bytes = pm.free_pages * PAGE_SIZE;
	AuWeightCacheStats w;
	memset(&w, 0, sizeof(w));
	AuWeightCacheGetStats(&w);
	st->wcache_bytes = w.backed_bytes;   /* the RAM it holds now, not its boot size */
	st->wcache_resident_bytes = (uint64_t)(w.backed_frames - w.free_frames) * w.frame_size;
	st->wcache_pinned_bytes = (uint64_t)w.pinned_frames * w.frame_size;
	int n = 0;
	for (AuProcess* p = proc_first; p; p = p->next) {
		st->nproc++;
		if (n >= max)
			continue;
		AuProcMem* e = &procs[n++];
		memset(e, 0, sizeof(AuProcMem));
		size_t len = strlen(p->name);
		if (len >= sizeof(e->name))
			len = sizeof(e->name) - 1;
		memcpy(e->name, p->name, len);
		e->pid = p->proc_id;
		e->heap_bytes = p->proc_heapmem_len;
		e->mmap_bytes = p->proc_mmap_len;
		e->image_bytes = p->_image_size_;
	}
	return n;
}

/**
 * @brief CpuSetIsolated -- SYS_CPU_SET_ISOLATED, reserve cores (root only)
 * @param mask -- bit n isolates core n; 0 = use all cores normally
 */
int CpuSetIsolated(uint32_t mask) {
	AuThread* thr = AuGetCurrentThread();
	AuProcess* proc = thr ? (AuProcess*)thr->procSlot : NULL;
	if (!proc)
		proc = thr ? AuProcessFindThread(thr) : NULL;
	if (!proc || !AuCredIsRoot(&proc->creds))
		return -3;
	return AuCpuSetIsolatedMask(mask);
}

/** @brief CpuGetIsolated -- SYS_CPU_GET_ISOLATED */
uint64_t CpuGetIsolated() {
	return AuCpuGetIsolatedMask();
}

/**
 * @brief ThreadSetAffinity -- SYS_THREAD_SET_AFFINITY, bind the calling
 * thread to a core (-1 unbinds). Returns once it runs there
 */
int ThreadSetAffinity(int cpu) {
	AuThread* thr = AuGetCurrentThread();
	int r = AuThreadSetAffinity(thr, cpu);
	if (r != 0)
		return r;
	if (cpu >= 0 && (uint32_t)cpu != AuGetCPUNum()) {
		/* move now: give up this core, resume at EL0 on the bound one */
		AuRegisters* regs = AA64GetCurrentRegCtx();
		AU_REGS_SET_RETURN(regs, 0);
		AuScheduleThread(regs);
	}
	return 0;
}

AuRegisters* AA64GetCurrentRegCtx() {
	/* per thread: syscalls run on several cores at once now, and a parked
	 * syscall may resume on another core */
	AuThread* thr = AuGetCurrentThread();
	if (thr && thr->syscall_regs)
		return thr->syscall_regs;
	return svcCurrentRegs;
}

static void* syscalls[AURORA_MAX_SYSCALL] = {
	[SYS_NULL] = null_call,
	[SYS_TEXTOUT] = UARTDebugOutUser,
	[SYS_PAUSE_THREAD] = PauseThread,
	[SYS_GET_THREAD_ID] = GetThreadID,
	[SYS_GET_PROCESS_ID] = GetProcessID,
	[SYS_PROCESS_EXIT] = ProcessExit,
	[SYS_PROCESS_WAIT] = ProcessWaitForTermination,
	[SYS_CREATE_PROCESS] = CreateProcess,
	[SYS_PROCESS_LOAD_EXEC] = ProcessLoadExec,
	[SYS_CREATE_SHARED_MEM] = CreateSharedMem,
	[SYS_OBTAIN_SHARED_MEM] = ObtainSharedMem,
	[SYS_UNMAP_SHARED_MEM] = UnmapSharedMem,
	[SYS_OPEN_FILE] = OpenFile,
	[SYS_CREATE_MEM_MAPPING] = CreateMemMapping,
	[SYS_UNMAP_MEM_MAPPING] = UnmapMemMapping,
	[SYS_GET_PROCESS_HEAP_MEM] = GetProcessHeapMem,
	[SYS_READ_FILE] = ReadFile,
	[SYS_WRITE_FILE] = WriteFile,
	[SYS_CREATE_DIR] = CreateDir,
	[SYS_REMOVE_FILE] = RemoveFile,
	[SYS_CLOSE_FILE] = CloseFile,
	[SYS_FILE_IO_CONTROL] = FileIoControl,
	[SYS_FILE_STAT] = FileStat,
	[SYS_PROCESS_SLEEP] = ProcessSleep,
	[SYS_SIGNAL_RETURN] = SignalReturn,
	[SYS_SET_SIGNAL] = SetSignal,
	[SYS_GET_SYSTEM_TIMER_TICK] = AuGetSystemTimerTick,
	[SYS_GET_FONT_ID] = AuFTMngrGetFontID,
	[SYS_GET_NUM_FONTS] = AuFTMngrGetNumFonts,
	[SYS_GET_FONT_SIZE] = AuFTMngrGetFontSize,
	[SYS_MEM_MAP_DIRTY] = MemMapDirty,
	[SYS_CREATE_TTY] = AuTTYCreate,
	[SYS_CREATE_USER_THREAD] = CreateUserThread,
	[SYS_SET_FILE_TO_PROCESS] = SetFileToProcess,
	[SYS_PROCESS_HEAP_UNMAP] = ProcessHeapUnmap,
	[SYS_SEND_SIGNAL] = SendSignal,
	[SYS_GET_CURRENT_TIME] = 0,
	[SYS_OPEN_DIR] = OpenDir,
	[SYS_READ_DIR] = ReadDir,
	[SYS_CREATE_TIMER] = 0,
	[SYS_START_TIMER] = 0,
	[SYS_STOP_TIMER] = 0,
	[SYS_DESTROY_TIMER] = 0,
	[SYS_GET_FILE_DESC] = ProcessGetFileDesc,
	[SYS_FILE_SET_OFFSET] = FileSetOffset,
	[SYS_GET_TIME_OF_DAY] = 0,
	[SYS_CREATE_SOCKET] = AuCreateSocket,
	[SYS_NET_CONNECT] = NetConnect,
	[SYS_NET_SEND] = NetSend,
	[SYS_NET_RECEIVE] = NetReceive,
	[SYS_SOCKET_SET_OPT] = NetSocketSetOpt,
	[SYS_NET_BIND] = NetBind,
	[SYS_NET_ACCEPT] = NetAccept,
	[SYS_NET_LISTEN] = NetListen,
	[SYS_SOCKETPAIR] = NetSocketPair,
	[SYS_GETSOCKOPT] = NetGetSockOpt,
	[SYS_GETSOCKNAME] = NetGetSockName,
	[SYS_GETPEERNAME] = NetGetPeerName,
	[SYS_SHUTDOWN] = NetShutdown,
	[SYS_SENDMMSG] = NetSendMmsg,
	[SYS_RECVMMSG] = NetRecvMmsg,
	[SYS_ACCEPT4] = NetAccept4,
	[SYS_SENDTO] = NetSendTo,
	[SYS_RECVFROM] = NetRecvFrom,
	[SYS_IF_NAMETOINDEX] = NetIfNameToIndex,
	[SYS_GETIFADDRS] = NetGetIfAddrs,
	[SYS_VFS_MOUNT] = VFSMount,
	[SYS_VFS_UNMOUNT] = VFSUnmount,
	[SYS_CREATE_PIPE] = AuCreatePipe,
	[SYS_GET_VDISK_INFO] = AuGetVDiskInfo,
	[SYS_GET_VDISK_PARTITION_INFO] = AuGetVDiskPartitionInfo,
	[SYS_GET_ENVIRONMENT_BLOCK] = GetEnvironmenBlock,
	[SYS_CRED_CHANGE_ID] = AuCredChangeID,
	[SYS_CRED_ADD_SGROUP] = AuCredAddSGroup,
	[SYS_CRED_SET_CAP] = AuCredSetCap,
	[SYS_CRED_GET_CAP] = AuCredGetCap,
	[SYS_SET_UID] = AuSetUID,
	[SYS_SET_GID] = AuSetGID,
	[SYS_CRED_GET_GROUP_ID] = AuCredGetGroupID,
	[SYS_PROCESS_TOKEN_ADD_SELF] = AuProcessTokenAddSelf,
	[SYS_PROCESS_TOKEN_GET_THREAD_ID] = AuProcessTokenGetThreadID,
	[SYS_PROCESS_TOKEN_REMOVE_SELF] = AuProcessTokenRemoveSelf,
	[SYS_POWER_DOWN] = AuPowerDown,
	[SYS_POWER_RESET] = AuPowerReset,
	[SYS_GET_CURRENT_US] = AuGetCurrentUS,
	[SYS_GET_CURRENT_MS] = AuGetCurrentMS,
	[SYS_ALARM] = Alarm,
	[SYS_SET_ITIMER] = SetITimer,
	[SYS_GET_ITIMER] = GetITimer,
	[SYS_GET_NUM_PROCESS_COUNT] = AuProcGetNumProcessCount,
	[SYS_PROCESS_FETCH] = AuProcessFetch,
	[SYS_SET_WALLTIME] = AuSetWalltime,
	[SYS_GET_WALLTIME] = AuGetWalltime,
	[SYS_EXIT_SUB_THREAD] = ExitSubThread,
	[SYS_SEND_SIGNAL_TO_THREAD] = SendSignalToThread,
	[SYS_THREAD_WAIT_FOR_TERMINATION] = AuThreadWaitForTermination,
	[SYS_KERNEL_UNAME] = ExecUname,
	[SYS_FILE_POLL] = AuPoll,
	[SYS_FILE_CHMOD] = Chmod,
	[SYS_FILE_FSYS_OWN] = AuVFSOwnFsys,
	[SYS_FUTEX] = AuFutexSyscall,
	[SYS_GET_CPU_STATS] = GetCPUStats,
	[SYS_GET_MEM_STATS] = GetMemStats,
	[SYS_CPU_SET_ISOLATED] = CpuSetIsolated,
	[SYS_CPU_GET_ISOLATED] = CpuGetIsolated,
	[SYS_THREAD_SET_AFFINITY] = ThreadSetAffinity,
};

#ifdef __KERNEL_PROFILER_ON__
static char* syscall_name[AURORA_MAX_SYSCALL] = {
	[SYS_NULL] = "null_call",
	[SYS_TEXTOUT] = "UARTDebugOutUser",
	[SYS_PAUSE_THREAD] = "PauseThread",
	[SYS_GET_THREAD_ID] = "GetThreadID",
	[SYS_GET_PROCESS_ID] = "GetProcessID",
	[SYS_PROCESS_EXIT] = "ProcessExit",
	[SYS_PROCESS_WAIT] = "ProcessWaitForTermination",
	[SYS_CREATE_PROCESS] = "CreateProcess",
	[SYS_PROCESS_LOAD_EXEC] = "ProcessLoadExec",
	[SYS_CREATE_SHARED_MEM] = "CreateSharedMem",
	[SYS_OBTAIN_SHARED_MEM] = "ObtainSharedMem",
	[SYS_UNMAP_SHARED_MEM] = "UnmapSharedMem",
	[SYS_OPEN_FILE] = "OpenFile",
	[SYS_CREATE_MEM_MAPPING] = "CreateMemMapping",
	[SYS_UNMAP_MEM_MAPPING] = "UnmapMemMapping",
	[SYS_GET_PROCESS_HEAP_MEM] = "GetProcessHeapMem",
	[SYS_READ_FILE] = "ReadFile",
	[SYS_WRITE_FILE] = "WriteFile",
	[SYS_CREATE_DIR] = "CreateDir",
	[SYS_REMOVE_FILE] = "RemoveFile",
	[SYS_CLOSE_FILE] = "CloseFile",
	[SYS_FILE_IO_CONTROL] = "FileIoControl",
	[SYS_FILE_STAT] = "FileStat",
	[SYS_PROCESS_SLEEP] = "ProcessSleep",
	[SYS_SIGNAL_RETURN] = "SignalReturn",
	[SYS_SET_SIGNAL] = "SetSignal",
	[SYS_GET_SYSTEM_TIMER_TICK] = "AuGetSystemTimerTick",
	[SYS_GET_FONT_ID] = "AuFTMngrGetFontID",
	[SYS_GET_NUM_FONTS] = "AuFTMngrGetNumFonts",
	[SYS_GET_FONT_SIZE] = "AuFTMngrGetFontSize",
	[SYS_MEM_MAP_DIRTY] = "MemMapDirty",
	[SYS_CREATE_TTY] = "AuTTYCreate",
	[SYS_CREATE_USER_THREAD] = "CreateUserThread",
	[SYS_SET_FILE_TO_PROCESS] = "SetFileToProcess",
	[SYS_PROCESS_HEAP_UNMAP] = "ProcessHeapUnmap",
	[SYS_SEND_SIGNAL] = "SendSignal",
	[SYS_GET_CURRENT_TIME] = "GetCurrentTime",
	[SYS_OPEN_DIR] = "OpenDir",
	[SYS_READ_DIR] = "ReadDir",
	[SYS_CREATE_TIMER] = "CreateTimer",
	[SYS_START_TIMER] = "StartTimer",
	[SYS_STOP_TIMER] = "StopTimer",
	[SYS_DESTROY_TIMER] = "DestroyTimer",
	[SYS_GET_FILE_DESC] = "ProcessGetFileDesc",
	[SYS_FILE_SET_OFFSET] = "FileSetOffset",
	[SYS_GET_TIME_OF_DAY] = "GetTimeOfDay",
	[SYS_CREATE_SOCKET] = "AuCreateSocket",
	[SYS_NET_CONNECT] = "NetConnect",
	[SYS_NET_SEND] = "NetSend",
	[SYS_NET_RECEIVE] = "NetReceive",
	[SYS_SOCKET_SET_OPT] = "NetSocketSetOpt",
	[SYS_NET_BIND] = "NetBind",
	[SYS_NET_ACCEPT] = "NetAccept",
	[SYS_NET_LISTEN] = "NetListen",
	[SYS_SOCKETPAIR] = "NetSocketPair",
	[SYS_GETSOCKOPT] = "NetGetSockOpt",
	[SYS_GETSOCKNAME] = "NetGetSockName",
	[SYS_GETPEERNAME] = "NetGetPeerName",
	[SYS_SHUTDOWN] = "NetShutdown",
	[SYS_SENDMMSG] = "NetSendMmsg",
	[SYS_RECVMMSG] = "NetRecvMmsg",
	[SYS_ACCEPT4] = "NetAccept4",
	[SYS_SENDTO] = "NetSendTo",
	[SYS_RECVFROM] = "NetRecvFrom",
	[SYS_IF_NAMETOINDEX] = "NetIfNameToIndex",
	[SYS_GETIFADDRS] = "NetGetIfAddrs",
	[SYS_VFS_MOUNT] = "VFSMount",
	[SYS_VFS_UNMOUNT] = "VFSUnmount",
	[SYS_CREATE_PIPE] = "AuCreatePipe",
	[SYS_GET_VDISK_INFO] = "AuGetVDiskInfo",
	[SYS_GET_VDISK_PARTITION_INFO] = "AuGetVDiskPartitionInfo",
	[SYS_GET_ENVIRONMENT_BLOCK] = "GetEnvironmenBlock",
	[SYS_CRED_CHANGE_ID] = "AuCredChangeID",
	[SYS_CRED_ADD_SGROUP] = "AuCredAddSGroup",
	[SYS_CRED_SET_CAP] = "AuCredSetCap",
	[SYS_CRED_GET_CAP] = "AuCredGetCap",
	[SYS_SET_UID] = "AuSetUID",
	[SYS_SET_GID] = "AuSetGID",
	[SYS_CRED_GET_GROUP_ID] = "AuCredGetGroupID",
	[SYS_PROCESS_TOKEN_ADD_SELF] = "AuProcessTokenAddSelf",
	[SYS_PROCESS_TOKEN_GET_THREAD_ID] = "AuProcessTokenGetThreadID",
	[SYS_PROCESS_TOKEN_REMOVE_SELF] = "AuProcessTokenRemoveSelf",
	[SYS_POWER_DOWN] = "AuPowerDown",
	[SYS_POWER_RESET] = "AuPowerReset",
	[SYS_GET_CURRENT_US] = "AuGetCurrentUS",
	[SYS_GET_CURRENT_MS] = "AuGetCurrentMS",
	[SYS_ALARM] = "Alarm",
	[SYS_SET_ITIMER] = "SetITimer",
	[SYS_GET_ITIMER] = "GetITimer",
	[SYS_GET_NUM_PROCESS_COUNT] = "AuProcGetNumProcessCount",
	[SYS_PROCESS_FETCH] = "AuProcessFetch",
	[SYS_SET_WALLTIME] = "AuSetWalltime",
	[SYS_GET_WALLTIME] = "AuGetWalltime",
	[SYS_FUTEX] = "AuFutexSyscall",
	[SYS_GET_CPU_STATS] = "GetCPUStats",
	[SYS_CPU_SET_ISOLATED] = "CpuSetIsolated",
	[SYS_CPU_GET_ISOLATED] = "CpuGetIsolated",
	[SYS_THREAD_SET_AFFINITY] = "ThreadSetAffinity",
};
#endif

extern void set_syscall_retval(uint64_t val);
extern bool isSyscall();
extern void modifyx17();
/*
 * The XenevaOS calls a Linux guest may make (Hal/linux_abi.c, Linux syscall
 * numbers LNX_XENEVA_GATE + SYS_*): what it needs to be a client of the
 * XenevaOS desktop -- its thread id (the postbox address), shared memory
 * (window buffers) and device control (/dev/postbox). Others are refused.
 */
int64_t AuXenevaGateCall(uint32_t n, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4,
						 int64_t a5) {
	switch (n) {
	case SYS_GET_THREAD_ID:
	case SYS_CREATE_SHARED_MEM:
	case SYS_OBTAIN_SHARED_MEM:
	case SYS_UNMAP_SHARED_MEM:
	case SYS_FILE_IO_CONTROL:
		break;
	default:
		return -38; /* ENOSYS */
	}
	syscall_func func = (syscall_func)syscalls[n];
	if (!func)
		return -38;
	return func(a0, a1, a2, a3, a4, a5);
}

/**
 * @brief AuSyscallHandler -- common system call handler, called by the
 * architecture's syscall entry (AArch64 SVC, x86_64 SYSCALL)
 * @param regs -- the syscall's exception frame
 */
int64_t AuLinuxSyscall(
	uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);

void AuSyscallHandler(AuRegisters* regs) {
	mask_irqs();
	uint64_t vector = AU_REGS_SYSCALL_NUM(regs);
	uint64_t retcode = 0;
	SYSCALL_ENTRY_STATE_SAVE();

	/* Musl puts the Linux number in x8. PE programs still use x16. */
	{
		AuThread* linux_thr = AuGetCurrentThread();
		AuProcess* linux_proc = NULL;
		if (linux_thr) {
			linux_proc = (AuProcess*)linux_thr->procSlot;
			if (!linux_proc)
				linux_proc = AuProcessFindThread(linux_thr);
			if (!linux_proc)
				linux_proc = AuProcessFindSubThread(linux_thr);
		}
		if (linux_proc && (linux_proc->type_flags & PROCESS_TYPE_LINUX)) {
			linux_thr->returnFromSyscall = 1;
			linux_thr->syscallNum = (uint32_t)AU_REGS_LINUX_NUM(regs);
			svcCurrentRegs = regs;
			linux_thr->syscall_regs = regs;
			retcode = (uint64_t)AuLinuxSyscall((uint64_t)AU_REGS_LINUX_NUM(regs),
											   (uint64_t)AU_REGS_LINUX_ARG0(regs),
											   (uint64_t)AU_REGS_LINUX_ARG1(regs),
											   (uint64_t)AU_REGS_LINUX_ARG2(regs),
											   (uint64_t)AU_REGS_LINUX_ARG3(regs),
											   (uint64_t)AU_REGS_LINUX_ARG4(regs),
											   (uint64_t)AU_REGS_LINUX_ARG5(regs));
			AU_REGS_LINUX_SET_RETURN(regs, retcode);
			/* a signal pending for this thread is taken on the way out */
			/* not when the syscall switched threads (exit, execve, a wait that
			 * sleeps): regs is then the frame of a thread not running here */
			if (AuGetCurrentThread() == linux_thr && !(linux_proc->state & PROCESS_STATE_DIED))
				AuLinuxSignalDeliver(linux_proc, regs);
			linux_thr->returnFromSyscall = 0;
			return;
		}
	}

#ifdef __KERNEL_PROFILER_ON__
	if (syscall_name[vector] == 0)
		goto skip_1;
	PROFILE_START(syscall_name[vector]);
skip_1:
#endif
	if ((vector >= AURORA_MAX_SYSCALL) || (vector < 0)) {
		AU_REGS_SET_RETURN(regs, retcode);
		return;
	}

	AuThread* currThr = AuGetCurrentThread();
	currThr->returnFromSyscall = 1;
	currThr->syscallNum = vector;
	svcCurrentRegs = regs;
	currThr->syscall_regs = regs;

	syscall_func func = (syscall_func)syscalls[vector];
	if (!func) {
		currThr->returnFromSyscall = 0;
		AU_REGS_SET_RETURN(regs, (uint64_t)-AU_ERR_ENOSYS);

#ifdef __KERNEL_PROFILER_ON__
		if (syscall_name[vector] == 0)
			goto skip_2;
		PROFILE_END(syscall_name[vector]);
	skip_2:
#endif
		return;
	}

	if (vector == 31) {
		UARTDebugOut("Enterring function arg0: %x, arg1 : %x \r\n", AU_REGS_ARG0(regs),
					 AU_REGS_ARG1(regs));
		UARTDebugOut("Current sp : %x \r\n", read_sp());
	}
	AuSrvfsSyscallEnter(currThr);
	retcode = func(AU_REGS_ARG0(regs), AU_REGS_ARG1(regs), AU_REGS_ARG2(regs), AU_REGS_ARG3(regs),
				   AU_REGS_ARG4(regs), AU_REGS_ARG5(regs));
	AuSrvfsSyscallExit(currThr);
	/* A syscall may synchronously invoke a component that enables interrupts.
	 * If an IRQ schedules the current thread while that component is running,
	 * ELR_EL1 can retain the component's kernel PC instead of the user SVC
	 * return address. Restore the entry PC before the exception return path. */
	SYSCALL_ENTRY_STATE_RESTORE();
	AU_REGS_SET_RETURN(regs, retcode);
	currThr->returnFromSyscall = 0;

#ifdef __KERNEL_PROFILER_ON__
	if (syscall_name[vector] == 0)
		goto skip_3;
	PROFILE_END(syscall_name[vector]);
skip_3:
#endif
	return;
}

/**
 * @brief AuSyscallFast -- syscalls that run without the BKL.
 *
 * Only calls whose state has its own protection: the scheduler lock
 * (sleep), the calling thread itself (thread id) and single writer
 * clock values. Taken only by native user threads whose process needs no
 * lookup (procSlot set; Linux processes use their own table), and only
 * while srvfs keeps no per thread history (its hooks are not SMP safe).
 * @param regs -- syscall exception frame
 * @return true if the syscall was handled here
 */
bool AuSyscallFast(AuRegisters* regs) {
	uint64_t vector = AU_REGS_SYSCALL_NUM(regs);
	switch (vector) {
	case SYS_GET_THREAD_ID:
	case SYS_PROCESS_SLEEP:
	case SYS_GET_SYSTEM_TIMER_TICK:
	case SYS_GET_CURRENT_US:
	case SYS_GET_CURRENT_MS:
		break;
	default:
		return false;
	}
	AuThread* thr = AuGetCurrentThread();
	if (!thr || !(thr->threadType & THREAD_LEVEL_USER))
		return false;
	AuProcess* proc = (AuProcess*)thr->procSlot;
	if (proc) {
		if (proc->type_flags & PROCESS_TYPE_LINUX)
			return false;
	} else if (!(thr->threadType & THREAD_LEVEL_NOPROC)) {
		return false;
	}
	if (g_srvfs_active)
		return false;
	syscall_func func = (syscall_func)syscalls[vector];
	if (!func)
		return false;

	mask_irqs();
	SYSCALL_ENTRY_STATE_SAVE();
	thr->returnFromSyscall = 1;
	thr->syscallNum = (uint32_t)vector;
	thr->syscall_regs = regs;
	uint64_t retcode = func(AU_REGS_ARG0(regs), AU_REGS_ARG1(regs), AU_REGS_ARG2(regs),
							AU_REGS_ARG3(regs), AU_REGS_ARG4(regs), AU_REGS_ARG5(regs));
	SYSCALL_ENTRY_STATE_RESTORE();
	AU_REGS_SET_RETURN(regs, retcode);
	thr->returnFromSyscall = 0;
	return true;
}
