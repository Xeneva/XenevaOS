/**
* @file sched_common.h
*
* BSD 2-Clause License
*
* Copyright (c) 2022-2025, Manas Kamal Choudhury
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

#ifndef __SCHED_COMMON_H__
#define __SCHED_COMMON_H__

/*
 * Architecture neutral scheduler API (types: <Hal/sched_types.h>).
 * Included at the end of the
 * architecture thread header (Hal/AA64/sched.h, Hal/x86_64/x86_64_sched.h),
 * which defines AuThread and AuRegisters first. Include <Hal/sched.h>.
 */

#include <stdint.h>
#include <aurora.h>
#include <Hal/sched_types.h>


#ifndef __SCHED_ARCH_THREAD_DEFINED__
#error "include <Hal/sched.h>, not <Hal/sched_common.h>"
#endif

extern void AuSchedulerInitialize();
extern uint64_t AuCreateKernelStack(uint64_t* pml);
AU_EXTERN AU_EXPORT AuThread* AuCreateKthread(void (*entry)(uint64_t), uint64_t* pml, char* name);
/**
 * @brief AuCreateSubKthread -- create sub kernel thread of parent
 * kthread
 * @param entry -- Pointer to entry point
 * @param pml -- Pointer to Page directory
 * @param name -- Name of the thread
 * @return Pointer to newly created thread
 */
AU_EXTERN AU_EXPORT AuThread*
AuCreateSubKthread(void (*entry)(uint64_t), uint64_t stack, uint64_t* pml, char* name);

extern void AuScheduleThread(AuRegisters* regs);
extern void AuScheduleNext();
/* Park the caller for about ms and run another thread. Returns 0, or
 * -1 when the scheduler is not running yet. */
AU_EXTERN AU_EXPORT int AuSchedYieldMs(uint64_t ms);
extern void AuSchedulerStart();
extern AuThread* AuGetIdleThread();
AU_EXTERN AU_EXPORT AuThread* AuGetCurrentThread();

/**
 * @brief AuBlockThread -- blocks a running thread
 * @param thread -- Pointer to thread
 */
AU_EXTERN AU_EXPORT void AuBlockThread(AuThread* thread);

/**
* @brief AuUnblockThread -- unblocks a thread and insert it to
* ready list
* @param t -- pointer to thread
*/
AU_EXTERN AU_EXPORT void AuUnblockThread(AuThread* thread);

/**
 * @brief AuThreadWakePoller -- wake up a thread that was left
 * in sleep/block while polling
 * @param t -- Pointer to thread
 */
AU_EXTERN AU_EXPORT void AuThreadWakePoller(AuThread* t);
/**
 * @brief AuForceScheduler -- force the scheduler
 * to switch next thread
 */
AU_EXTERN AU_EXPORT void AuForceScheduler();

/**
 * @brief AuSleepThread -- block a running thread
 * and put it into sleep list
 * @param thread -- Pointer to thread
 */
AU_EXTERN AU_EXPORT void AuSleepThread(AuThread* thread, uint64_t ms);

/**
 * @brief AuThreadFindByID -- finds a thread by its id from
 * ready queue
 * @param id -- id of the thread
 */
AU_EXTERN AU_EXPORT AuThread* AuThreadFindByID(uint64_t id);

/**
 * @brief AuThreadFindByIDBlockList -- finds a thread by its id from
 * the block queue
 * @param id -- id of the thread
 */
AU_EXTERN AU_EXPORT AuThread* AuThreadFindByIDBlockList(uint64_t id);

/**
 * @brief AuThreadFindByIDSleepList -- finds a thread by its id from
 * the sleep queue
 * @param id -- thread id
 */
AU_EXTERN AU_EXPORT AuThread* AuThreadFindByIDSleepList(uint64_t id);
/**
 * @brief AuThreadMoveToTrash -- move given thread to
 * trash
 * @param t -- Thread to move to trash
 */
AU_EXTERN AU_EXPORT void AuThreadMoveToTrash(AuThread* t);

/**
 * @brief AuThreadCleanTrash -- clean a thread from
 * trash list
 */
extern void AuThreadCleanTrash(AuThread* t);

/**
 * @brief AuGetSystemTimerTick -- return the current system
 * timer tick
 */
extern uint64_t AuGetSystemTimerTick();

/**
 * @brief AuHandleSleepThreads -- handle sleep thread, 
 * rearrange all sleep threads
 */
extern void AuHandleSleepThreads();

/**
 * @brief AuThreadMakeReady -- make a thread forcefully
 * ready for next
 * @param thread -- pointer to thread struct
 */
AU_EXTERN AU_EXPORT void AuThreadMakeReady(AuThread* thread);

/* Scheduler list lock (mask + spinlock, DAIF save/restore). Tick path
 * runs masked already; thread context must use these (or the locking
 * AuThread* wrappers) around list access. */
extern uint64_t AuSchedLock(void);
extern void AuSchedUnlock(uint64_t saved_daif);
extern bool AuSchedValidateLists(void);

/* EDF real-time class, see Hal/sched_edf.c. All no-ops / NULL-safe when
 * the thread is not EDF-enabled; best-effort threads are unaffected. */
extern bool AuEDFSetParams(AuThread* thread, uint64_t period_us, uint64_t wcet_us);
extern void AuEDFRemove(AuThread* thread);
extern void AuEDFWaitPeriod(AuThread* thread);
extern void AuEDFHandleReleases(uint64_t now_us);
extern AuThread* AuEDFPickNext(void);
extern uint64_t AuEDFGetMisses(AuThread* thread);
extern void AuEDFSelfTestStart(void);
extern void AuSoakStart(void);
/* SMP user mode soak test (SMPSOAK=1 builds), see Hal/smp_soak.c */
extern void AuSMPSoakStart(void);

/**
 * @brief AuThreadWaitForTermination -- wait for desired thread
 * termination
 * @param thread_id -- desired thread id
 */
extern int AuThreadWaitForTermination(int thread_id);
/**
 * @brief AuThreadAwakeWaiters -- unblock all awaiting
 * threads for the current thread
 * @praram thread -- current thread which waitlist
 * needs to be freed
 */
extern void AuThreadAwakeWaiters(AuThread* thread);

/**
 * @brief AuSchedCreateAPIdleThread -- create the idle thread of a
 * secondary core, called on the boot core
 * @param cpu_num -- logical cpu number of the secondary core
 */
extern AuThread* AuSchedCreateAPIdleThread(uint32_t cpu_num);

/**
 * @brief AuSchedEnterAPIdle -- start the calling secondary core's timer
 * and switch onto its idle thread, never returns
 */
extern void AuSchedEnterAPIdle(void) __attribute__((noreturn));

/**
 * @brief AuSchedCanRunHere -- may the calling core resume this thread now
 * (not running elsewhere, and kernel contexts only on the boot core).
 * Call with the scheduler lock held.
 */
extern bool AuSchedCanRunHere(AuThread* thread);

/**
 * @brief AuThreadPark -- block the calling thread for a pause unless a
 * wakeup is already pending for it
 * @return true if it blocked (caller reschedules), false otherwise
 */
extern bool AuThreadPark(AuThread* thread);

/**
 * @brief AuThreadUnpark -- wake a paused thread, or leave it a wakeup
 * token so its next pause returns at once
 */
extern void AuThreadUnpark(AuThread* thread);

/*
 * Core reservation (isolation). Two modes:
 *  - all cores general (mask 0, the default): ordinary SMP scheduling;
 *  - some cores isolated: an isolated core runs only threads bound to it
 *    (AuThreadSetAffinity), gets no general work, no wake-up IPIs except
 *    for its own threads, and stops its timer while a single bound thread
 *    owns it, so that thread is never preempted. Meant for latency
 *    critical workloads: LLM inference workers, HFT event loops, RT tasks.
 * Core 0 stays general: it takes device interrupts and the system tick.
 */

/**
 * @brief AuCpuSetIsolatedMask -- set the isolated cores (bit n = core n),
 * 0 returns every core to general use
 * @return 0, -1 if the mask names core 0, -2 if it names an offline core
 */
extern int AuCpuSetIsolatedMask(uint32_t mask);

/** @brief AuCpuGetIsolatedMask -- currently isolated cores */
extern uint32_t AuCpuGetIsolatedMask(void);

/**
 * @brief AuThreadSetAffinity -- bind a thread to one core, -1 unbinds.
 * The thread moves there at its next reschedule
 * @return 0, -1 for a bad or offline core
 */
extern int AuThreadSetAffinity(AuThread* thread, int cpu);

/**
 * @brief AuThreadWaitOffCPU -- wait until no core executes on the
 * thread's context any more, call before freeing its stack or address
 * space. Drops the BKL while waiting.
 */
extern void AuThreadWaitOffCPU(AuThread* thread);


#endif
