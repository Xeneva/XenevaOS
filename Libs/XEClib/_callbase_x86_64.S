/**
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

/*
 * XenevaOS system call stubs, x86_64. Generated from _callbase_arm64.S:
 * the same symbols and syscall numbers (BaseHdr/Serv/syscall.h).
 *
 * Xeneva x86_64 syscall ABI (BaseHdr/Hal/x86_64/x86_64_cpu.h): rax =
 * number, r10 = arg0, rdx = arg1, r8 = arg2, r9 = arg3, r12 = arg4,
 * r13 = arg5, result in rax. A stub is entered with the Microsoft x64
 * convention (rcx, rdx, r8, r9, then the stack), so it moves rcx to r10
 * (SYSCALL clobbers rcx and r11) and loads the 5th/6th arguments from the
 * caller's stack into r12/r13, which it saves (they are callee saved).
 */

#include <Serv/syscall.h>

.intel_syntax noprefix
.text

.macro XE_SYSCALL nr
	push r12
	push r13
	mov r12, qword ptr [rsp + 56]
	mov r13, qword ptr [rsp + 64]
	mov r10, rcx
	mov eax, \nr
	syscall
	pop r13
	pop r12
	ret
.endm

.global __chkstk
__chkstk:
	ret

.global _KePrint
_KePrint:
	XE_SYSCALL SYS_TEXTOUT

.global _KePauseThread
_KePauseThread:
	XE_SYSCALL SYS_PAUSE_THREAD

.global _KeGetThreadID
_KeGetThreadID:
	XE_SYSCALL SYS_GET_THREAD_ID

.global _KeGetProcessID
_KeGetProcessID:
	XE_SYSCALL SYS_GET_PROCESS_ID

.global _KeProcessExit
_KeProcessExit:
	XE_SYSCALL SYS_PROCESS_EXIT

.global _KeProcessWaitForTermination
_KeProcessWaitForTermination:
	XE_SYSCALL SYS_PROCESS_WAIT

.global _KeCreateProcess
_KeCreateProcess:
	XE_SYSCALL SYS_CREATE_PROCESS

.global _KeProcessLoadExec
_KeProcessLoadExec:
	XE_SYSCALL SYS_PROCESS_LOAD_EXEC

.global _KeProcessSleep
_KeProcessSleep:
	XE_SYSCALL SYS_PROCESS_SLEEP

.global _KeSetSignal
_KeSetSignal:
	XE_SYSCALL SYS_SET_SIGNAL

.global _KeCreateSharedMem
_KeCreateSharedMem:
	XE_SYSCALL SYS_CREATE_SHARED_MEM

.global _KeObtainSharedMem
_KeObtainSharedMem:
	XE_SYSCALL SYS_OBTAIN_SHARED_MEM

.global _KeUnmapSharedMem
_KeUnmapSharedMem:
	XE_SYSCALL SYS_UNMAP_SHARED_MEM

.global _KeMemMap
_KeMemMap:
	XE_SYSCALL SYS_CREATE_MEM_MAPPING

.global _KeMemUnmap
_KeMemUnmap:
	XE_SYSCALL SYS_UNMAP_MEM_MAPPING

.global _KeGetProcessHeapMem
_KeGetProcessHeapMem:
	XE_SYSCALL SYS_GET_PROCESS_HEAP_MEM

.global _KeOpenFile
_KeOpenFile:
	XE_SYSCALL SYS_OPEN_FILE

.global _KeReadFile
_KeReadFile:
	XE_SYSCALL SYS_READ_FILE

.global _KeWriteFile
_KeWriteFile:
	XE_SYSCALL SYS_WRITE_FILE

.global _KeCreateDir
_KeCreateDir:
	XE_SYSCALL SYS_CREATE_DIR

.global _KeRemoveFile
_KeRemoveFile:
	XE_SYSCALL SYS_REMOVE_FILE

.global _KeCloseFile
_KeCloseFile:
	XE_SYSCALL SYS_CLOSE_FILE

.global _KeFileIoControl
_KeFileIoControl:
	XE_SYSCALL SYS_FILE_IO_CONTROL

.global _KeFileStat
_KeFileStat:
	XE_SYSCALL SYS_FILE_STAT

.global _KeGetSystemTimerTick
_KeGetSystemTimerTick:
	XE_SYSCALL SYS_GET_SYSTEM_TIMER_TICK

.global _KeGetFontID
_KeGetFontID:
	XE_SYSCALL SYS_GET_FONT_ID

.global _KeGetNumFonts
_KeGetNumFonts:
	XE_SYSCALL SYS_GET_NUM_FONTS

.global _KeGetFontSize
_KeGetFontSize:
	XE_SYSCALL SYS_GET_FONT_SIZE

.global _KeMemMapDirty
_KeMemMapDirty:
	XE_SYSCALL SYS_MEM_MAP_DIRTY

.global _KeCreateTTY
_KeCreateTTY:
	XE_SYSCALL SYS_CREATE_TTY

.global _KeCreateThread
_KeCreateThread:
	XE_SYSCALL SYS_CREATE_USER_THREAD

.global _KeCreateThreadArg
_KeCreateThreadArg:
	XE_SYSCALL SYS_CREATE_USER_THREAD

.global _KeFutex
_KeFutex:
	XE_SYSCALL SYS_FUTEX

.global _KeSetFileToProcess
_KeSetFileToProcess:
	XE_SYSCALL SYS_SET_FILE_TO_PROCESS

.global _KeProcessHeapUnmap
_KeProcessHeapUnmap:
	XE_SYSCALL SYS_PROCESS_HEAP_UNMAP

.global _KeSendSignal
_KeSendSignal:
	XE_SYSCALL SYS_SEND_SIGNAL

.global _KeGetCurrentTime
_KeGetCurrentTime:
	XE_SYSCALL SYS_GET_CURRENT_TIME

.global _KeOpenDir
_KeOpenDir:
	XE_SYSCALL SYS_OPEN_DIR

.global _KeReadDir
_KeReadDir:
	XE_SYSCALL SYS_READ_DIR

.global _KeCreateTimer
_KeCreateTimer:
	XE_SYSCALL SYS_CREATE_TIMER

.global _KeStartTimer
_KeStartTimer:
	XE_SYSCALL SYS_START_TIMER

.global _KeStopTimer
_KeStopTimer:
	XE_SYSCALL SYS_STOP_TIMER

.global _KeDestroyTimer
_KeDestroyTimer:
	XE_SYSCALL SYS_DESTROY_TIMER

.global _KeProcessGetFileDesc
_KeProcessGetFileDesc:
	XE_SYSCALL SYS_GET_FILE_DESC

.global _KeFileSetOffset
_KeFileSetOffset:
	XE_SYSCALL SYS_FILE_SET_OFFSET

.global gettimeofday
gettimeofday:
	XE_SYSCALL SYS_GET_TIME_OF_DAY

.global socket
socket:
	XE_SYSCALL SYS_CREATE_SOCKET

.global connect
connect:
	XE_SYSCALL SYS_NET_CONNECT

.global send
send:
	XE_SYSCALL SYS_NET_SEND

.global receive
receive:
	XE_SYSCALL SYS_NET_RECEIVE

.global socket_setopt
socket_setopt:
	XE_SYSCALL SYS_SOCKET_SET_OPT

.global bind
bind:
	XE_SYSCALL SYS_NET_BIND

.global accept
accept:
	XE_SYSCALL SYS_NET_ACCEPT

.global listen
listen:
	XE_SYSCALL SYS_NET_LISTEN

.global getsockopt
getsockopt:
	XE_SYSCALL SYS_GETSOCKOPT

.global accept4
accept4:
	XE_SYSCALL SYS_ACCEPT4

.global socketpair
socketpair:
	XE_SYSCALL SYS_SOCKETPAIR

.global shutdown
shutdown:
	XE_SYSCALL SYS_SHUTDOWN

.global getsockname
getsockname:
	XE_SYSCALL SYS_GETSOCKNAME

.global getpeername
getpeername:
	XE_SYSCALL SYS_GETPEERNAME

.global sendto
sendto:
	XE_SYSCALL SYS_SENDTO

.global recvfrom
recvfrom:
	XE_SYSCALL SYS_RECVFROM

.global sendmmsg
sendmmsg:
	XE_SYSCALL SYS_SENDMMSG

.global recvmmsg
recvmmsg:
	XE_SYSCALL SYS_RECVMMSG

.global _KeIfNameToIndex
_KeIfNameToIndex:
	XE_SYSCALL SYS_IF_NAMETOINDEX

.global _KeGetIfAddrs
_KeGetIfAddrs:
	XE_SYSCALL SYS_GETIFADDRS

.global _KeMount
_KeMount:
	XE_SYSCALL SYS_VFS_MOUNT

.global _KeUnmount
_KeUnmount:
	XE_SYSCALL SYS_VFS_UNMOUNT

.global _KeCreatePipe
_KeCreatePipe:
	XE_SYSCALL SYS_CREATE_PIPE

.global _KeGetStorageDiskInfo
_KeGetStorageDiskInfo:
	XE_SYSCALL SYS_GET_VDISK_INFO

.global _KeGetStoragePartitionInfo
_KeGetStoragePartitionInfo:
	XE_SYSCALL SYS_GET_VDISK_PARTITION_INFO

.global _KeGetEnvironmentBlock
_KeGetEnvironmentBlock:
	XE_SYSCALL SYS_GET_ENVIRONMENT_BLOCK

.global _KeCredChangeID
_KeCredChangeID:
	XE_SYSCALL SYS_CRED_CHANGE_ID

.global _KeCredAddSGroup
_KeCredAddSGroup:
	XE_SYSCALL SYS_CRED_ADD_SGROUP

.global _KeCredSetCap
_KeCredSetCap:
	XE_SYSCALL SYS_CRED_SET_CAP

.global _KeCredGetCap
_KeCredGetCap:
	XE_SYSCALL SYS_CRED_GET_CAP

.global _KeSetUID
_KeSetUID:
	XE_SYSCALL SYS_SET_UID

.global _KeSetGID
_KeSetGID:
	XE_SYSCALL SYS_SET_GID

.global _KeGetGlobalGroupID
_KeGetGlobalGroupID:
	XE_SYSCALL SYS_CRED_GET_GROUP_ID

.global _KeProcessTokenAddSelf
_KeProcessTokenAddSelf:
	XE_SYSCALL SYS_PROCESS_TOKEN_ADD_SELF

.global _KeProcessTokenGetThreadID
_KeProcessTokenGetThreadID:
	XE_SYSCALL SYS_PROCESS_TOKEN_GET_THREAD_ID

.global _KeProcessTokenRemoveSelf
_KeProcessTokenRemoveSelf:
	XE_SYSCALL SYS_PROCESS_TOKEN_REMOVE_SELF

.global _KePowerDown
_KePowerDown:
	XE_SYSCALL SYS_POWER_DOWN

.global _KePowerReset
_KePowerReset:
	XE_SYSCALL SYS_POWER_RESET

.global _KeGetCurrentUS
_KeGetCurrentUS:
	XE_SYSCALL SYS_GET_CURRENT_US

.global _KeGetCurrentMS
_KeGetCurrentMS:
	XE_SYSCALL SYS_GET_CURRENT_MS

.global _KeSetAlarm
_KeSetAlarm:
	XE_SYSCALL SYS_ALARM

.global _KeSetITimer
_KeSetITimer:
	XE_SYSCALL SYS_SET_ITIMER

.global _KeGetITimer
_KeGetITimer:
	XE_SYSCALL SYS_GET_ITIMER

.global _KeGetNumProcessCount
_KeGetNumProcessCount:
	XE_SYSCALL SYS_GET_NUM_PROCESS_COUNT

.global _KeProcessFetch
_KeProcessFetch:
	XE_SYSCALL SYS_PROCESS_FETCH

.global _KeGetMemStats
_KeGetMemStats:
	XE_SYSCALL SYS_GET_MEM_STATS

.global _KeGetCPUStats
_KeGetCPUStats:
	XE_SYSCALL SYS_GET_CPU_STATS

.global _KeCpuSetIsolated
_KeCpuSetIsolated:
	XE_SYSCALL SYS_CPU_SET_ISOLATED

.global _KeCpuGetIsolated
_KeCpuGetIsolated:
	XE_SYSCALL SYS_CPU_GET_ISOLATED

.global _KeThreadSetAffinity
_KeThreadSetAffinity:
	XE_SYSCALL SYS_THREAD_SET_AFFINITY

.global _KeSetWalltime
_KeSetWalltime:
	XE_SYSCALL SYS_SET_WALLTIME

.global _KeGetWalltime
_KeGetWalltime:
	XE_SYSCALL SYS_GET_WALLTIME

.global _PthreadSetParam
_PthreadSetParam:
	mov r8, rcx
	ret

.global _KeExitSubThread
_KeExitSubThread:
	XE_SYSCALL 79

.global _KeSendSignalToThread
_KeSendSignalToThread:
	XE_SYSCALL 80

.global _KeThreadWaitForTermination
_KeThreadWaitForTermination:
	XE_SYSCALL 81

.global uname
uname:
	XE_SYSCALL 82

.global poll
poll:
	XE_SYSCALL 83

.global chmod
chmod:
	XE_SYSCALL 84

.global _KeOwnFsys
_KeOwnFsys:
	XE_SYSCALL 85
