/**
* @file _keproc.h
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

#ifndef __KE_PROC_H__
#define __KE_PROC_H__

#include <stdint.h>
#include <_xeneva.h>
#include <sys/_kesignal.h>

#ifdef __cplusplus
XE_EXTERN {
#endif

	/**
	 * process token definitions
	 */
	enum _proc_tokens_ {
		PROCESS_TOKEN_NETWORK,
		PROCESS_TOKEN_DISPLAY,
		PROCESS_TOKEN_AUDIO,
		PROCESS_TOKEN_DEV,
		PROCESS_TOKEN_NETSERVER,
		PROCESS_TOKEN_LAUNCHER,
	};

	/**
 * _sys_proc_list -- a way to report current status
 * of information about all processes
 */
	typedef struct _sys_proc_list_ {
		int proc_id;
		char name[16];
		uint64_t total_runtime_us;
		uint64_t window_runtime_us;
		uint32_t num_threads;
		uint32_t num_file_opened;
		uint32_t cpu_usage;
	} XEProcessList;

	typedef void (*_XEThreadEntry)();

	/**
	 * @brief _KePauseThread -- pause currently running
	 * thread
	 */
	XE_LIB int _KePauseThread();

	/**
	 * @brief _KeGetThreadID -- get currently running
	 * thread id
	 */
	XE_LIB uint64_t _KeGetThreadID();

	/**
	 * @brief _KeGetProcessID -- get currently running
	 *  process id
	 */
	XE_LIB int _KeGetProcessID();

	/**
	 * @brief _KeProcessExit -- exits current process
	 */
	XE_LIB int _KeProcessExit();

	/**
	 * @brief _KeProcessWaitForTermination -- suspends
	 * currently running process until another
	 * process state changes
	 * @param pid -- process id,-1 for all
	 */
	XE_LIB int _KeProcessWaitForTermination(int pid);

	/**
	 * @brief _KeCreateProcess -- create a new process
	 * slot by taking
	 * @param parent_id -- process parent id
	 * @param name -- process name
	 * @return -- process id of newly create process
	 * slot
	 */
	XE_LIB int _KeCreateProcess(int parent_id, char* name);

	/**
	 * @brief _KeProcessLoadExec -- loads an executable to a
	 * process slot
	 * @param proc_id -- process slot id
	 * @param filename -- filename of the process
	 * @param argc -- number of arguments
	 * @param argv -- argument array to pass
	 *
	 */
	XE_LIB int _KeProcessLoadExec(int proc_id, char* filename, int argc, char** argv);

	/**
	* @brief _KeGetProcessHeapMem -- Grabs some memory from
	* heap memory of current process slot
	* @param sz -- size that is needed, should be page-aligned
	*/
	XE_LIB uint64_t _KeGetProcessHeapMem(size_t sz);

	/**
	 * @brief _KeProcessSleep -- put the current process main thread
	 *  to sleep mode
	 *  1s = 10000 ms
	 * @param ms -- millisecond to sleep
	 */
	XE_LIB int _KeProcessSleep(uint64_t ms);

	/**
	 * @brief _KeSetSignal -- register a new signal handler for this
	 * process
	 * @param signo -- signal number
	 * @param handler -- handler function
	 */
	XE_LIB int _KeSetSignal(int signo, XESigHandler handler);

	/**
	 * @brief _KeGetSystemTimerTick -- returns the current system
	 * timer tick
	 */
	XE_LIB size_t _KeGetSystemTimerTick();

	/**
	 * @brief _KeCreateThread -- creates a new thread
	 * inside current process slot
	 */
	XE_LIB int _KeCreateThread(void (*entry)(), char* name);

	/**
	 * @brief _KeCreateThreadArg -- creates a new thread with one
	 * argument delivered in x0 of the entry point
	 */
	XE_LIB int _KeCreateThreadArg(void (*entry)(), char* name, void* arg);

	/**
	 * @brief _KeFutex -- native futex wait/wake/requeue
	 * @param uaddr -- user address of the 32-bit futex word
	 * @param op -- futex command, optionally ORed with PRIVATE_FLAG
	 * @param val -- expected value for wait, count for wake
	 * @param timeout -- relative timespec for wait operations, or NULL
	 * @param uaddr2 -- destination address for requeue
	 * @param val3 -- bitset or compare value
	 */
	XE_LIB int _KeFutex(uint32_t* uaddr, int op, uint32_t val, const void* timeout,
						uint32_t* uaddr2, uint32_t val3);

	/**
	* @brief _KeSetFileToProcess -- copies a file from one process
	* to other
	* @param fileno -- file number of the current process
	* @param dest_fdidx -- destination process file index
	* @param proc_id -- destination process id
	*/
	XE_LIB int _KeSetFileToProcess(int fileno, int dest_fidx, int proc_id);

	/**
	 * @brief _KeSendSignal -- send a signal to desired process
	 * @param pid -- thread id
	 * @param signum -- signal number
	 */
	XE_LIB int _KeSendSignal(int pid, int signum);

	/**
	 * @brief _KeSendSignalToThread -- send a signal to desired
	 * thread
	 * @param tid -- thread id
	 * @param signum -- signal number
	 */
	XE_LIB int _KeSendSignalToThread(int tid, int signum);

	/**
	 * 2brief _KeProcessGetFileDesc -- returns file descriptor for
	 * given filename
	 * @param filename -- name of the file if it's already
	 * opened
	 */
	XE_LIB int _KeProcessGetFileDesc(const char* filename);

	/**
	 * @brief _KeGetEnvironmentBlock -- returns the current environment
	 * block of the process
	 */
	XE_LIB uint64_t _KeGetEnvironmentBlock();

	/**
     * _KeProcessTokenAddSelf -- add current process
     * to its belonging category
     * @param category -- category to look
     */
	XE_LIB int _KeProcessTokenAddSelf(uint8_t category);

	/**
     * @brief _KeProcessTokenGetThreadID -- get the thread id
     * of a slot
	 * @param category -- token category
     */
	XE_LIB int _KeProcessTokenGetThreadID(uint8_t category);

	/**
     * @brief _KeProcessTokenRemoveSelf -- remove self from a token
     * @param category -- category to free
     */
	XE_LIB int _KeProcessTokenRemoveSelf(uint8_t category);

	XE_LIB int _KeGetNumProcessCount();

	XE_LIB int _KeProcessFetch(XEProcessList * list, int num_proc_count);

	/**
	 * _sys_cpu_stats -- usage counters of one cpu core. Times are in
	 * generic timer counter ticks (counter_freq per second) since the
	 * core started scheduling; diff two samples for a usage figure.
	 * Mirrors AA64CPUStats in BaseHdr/Hal/AA64/aa64smp.h (64 bytes)
	 */
	typedef struct _sys_cpu_stats_ {
		uint32_t cpu;
		uint32_t online;
		uint64_t mpidr;
		uint64_t busy_ticks;
		uint64_t idle_ticks;
		uint64_t context_switches;
		uint64_t timer_irqs;
		uint64_t counter_freq;
		char current[8];
	} XECpuStats;

	/**
	 * @brief _KeGetCPUStats -- fetch per core usage counters
	 * @param stats -- array to fill
	 * @param max_cpus -- capacity of stats
	 * @return number of cores written, -1 on error
	 */
	XE_LIB int _KeGetCPUStats(XECpuStats * stats, int max_cpus);

	/* _KeGetMemStats: system memory, the kernel LLM weight cache, per process memory */
	typedef struct _xe_mem_stats_ {
		uint64_t total_bytes, used_bytes, free_bytes;
		uint64_t wcache_bytes;          /* LLM weight cache reserved at boot (part of used) */
		uint64_t wcache_resident_bytes; /* frames holding weights */
		uint64_t wcache_pinned_bytes;   /* frames pinned or mapped by a model */
		uint32_t nproc;                 /* processes in the system */
		uint32_t reserved;
	} XEMemStats;

	typedef struct _xe_proc_mem_ {
		char name[16];
		int32_t pid;
		uint32_t reserved;
		uint64_t heap_bytes;   /* approximate: heap trims are not subtracted */
		uint64_t mmap_bytes;
		uint64_t image_bytes;
		uint64_t shm_bytes;    /* not tracked yet: 0 */
	} XEProcMem;

	/**
	 * @brief _KeGetMemStats -- memory statistics
	 * @param stats -- filled with the system totals
	 * @param procs -- per process entries (may be NULL)
	 * @param max_procs -- capacity of procs
	 * @return entries written to procs, -1 on error
	 */
	XE_LIB int _KeGetMemStats(XEMemStats * stats, XEProcMem * procs, int max_procs);

	/* XECpuStats::online flags */
#define XE_CPU_ONLINE	(1u << 0) /* core schedules threads */
#define XE_CPU_ISOLATED (1u << 1) /* reserved for bound threads */
#define XE_CPU_NOTICK	(1u << 2) /* scheduler timer stopped */

	/**
	 * @brief _KeCpuSetIsolated -- reserve cores for bound threads (root)
	 * @param mask -- bit n isolates core n, 0 = use all cores normally.
	 * Core 0 can not be isolated
	 * @return 0, -1 core 0 in mask, -2 offline core, -3 not permitted
	 */
	XE_LIB int _KeCpuSetIsolated(uint32_t mask);

	/** @brief _KeCpuGetIsolated -- mask of isolated cores */
	XE_LIB uint32_t _KeCpuGetIsolated();

	/**
	 * @brief _KeThreadSetAffinity -- bind the calling thread to a core
	 * (isolated or not), -1 unbinds. Returns once running there
	 * @return 0, -1 bad/offline core
	 */
	XE_LIB int _KeThreadSetAffinity(int cpu);

	XE_LIB int _KeExitSubThread(int thread_id);

	XE_LIB int _KeThreadWaitForTermination(int thread_id);

#ifdef __cplusplus
}
#endif

#endif