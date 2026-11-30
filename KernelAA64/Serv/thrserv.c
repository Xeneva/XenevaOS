/**
* @file thrserv.c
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

#include <Serv/sysserv.h>
#include <Hal/sched.h>
#include <Hal/lowlevel.h>
#include <process.h>
#include <loader.h>
#include <_null.h>
#include <Drivers/uart.h>
#include <aucon.h>
#include <Mm/shm.h>
#include <Mm/mmap.h>
#include <signal.h>
#include <timer.h>
#include <Log/klog.h>
#include <string.h>
#include <clean.h>

/**
 * @brief GetThreadID -- returns current id
 * of thread
 */
uint64_t GetThreadID() {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return UINT64_MAX;
	return thr->thread_id;
}

/**
 * @brief GetProcessID -- returns currently running process
 * id
 */
int GetProcessID() {
	AuThread* current_thr = AuGetCurrentThread();
	if (!current_thr)
		return -1;
	AuProcess* proc = AuProcessFindThread(current_thr);
	if (!proc) {
		proc = AuProcessFindSubThread(current_thr);
		if (!proc) {
			return -1;
		}
	}
	return proc->proc_id;
}

/**
 * @brief ProcessExit -- marks a process as died, only available
 * from the main thread of the process
 */
int ProcessExit() {
	UARTDebugOut("Exiting process called \r\n");
	AuThread* current_thr = AuGetCurrentThread();
	AuProcess* proc = AuProcessFindThread(current_thr);
	UARTDebugOut("Proc : %x - %s\r\n", proc, current_thr->name);
	if (!proc) {
		UARTDebugOut("Process exit not found \r\n");
		for (;;)
			;
	}

	AuProcessExit(proc, false);

	AuThreadMoveToTrash(current_thr);
	AuRegisters* regs = AA64GetCurrentRegCtx();
	AuScheduleThread(regs);
	return 0;
}

/**
 * @brief ProcessWaitForTermination -- wait for termination of
 * a child process
 * @param pid -- child process id, if -1 then any process
 */
int ProcessWaitForTermination(int pid) {
	//NOT IMPLEMENTED
	AuThread* current_thr = AuGetCurrentThread();
	AuProcess* proc = AuProcessFindThread(current_thr);
	int ret = AuProcessWaitForTermination(proc, pid);
	if (ret == 1) {
		AuRegisters* regs = AA64GetCurrentRegCtx();
		AuScheduleThread(regs);
	}
	return ret;
}

/**
 * @brief CreateProcess -- creates a new process slot
 * @param parent_id -- parent process id
 * @param name -- name of the current process slot
 */
int CreateProcess(int parent_id, char* name) {
	AuThread* current_thr = AuGetCurrentThread();
	AuProcess* parent = AuProcessFindThread(current_thr);
	if (!parent) {
		parent = AuProcessFindSubThread(current_thr);
		if (!parent)
			return -1;
	}
	char pname[16];
	memset(pname, 0, sizeof(pname));
	if (name) {
		for (int i = 0; i < (int)sizeof(pname) - 1; i++) {
			char c = name[i];
			pname[i] = c;
			if (!c)
				break;
		}
	}
	AuProcess* slot = AuCreateProcessSlot(parent, pname);
	if (!slot)
		return -1;
	return slot->proc_id;
}

/**
 * @brief ProcessSleep -- put the current thread to sleep and process
 * to busy wait state
 * @param ms -- millisecond
 */
int ProcessSleep(uint64_t ms) {
	if (ms <= 0)
		return -1;
	AuThread* current_thr = AuGetCurrentThread();
	if (!current_thr)
		return 0;
	/*if (current_thr->pendingSigCount > 0)
		return 0;*/
	AuRegisters* regs = AA64GetCurrentRegCtx();
	//current_thr->sp = (uint64_t)regs;
	AuSleepThread(current_thr, ms);
	AuScheduleThread(regs);
	return 1;
}

extern void setuprint();
/**
 * @brief PauseThread -- pause the currently running
 * thread
 */
int PauseThread() {
	AuThread* current_thr = AuGetCurrentThread();
	AuRegisters* regs = AA64GetCurrentRegCtx();
	//current_thr->sp = (uint64_t)regs;
	/* a wakeup that came in after the caller last found nothing to do
	 * (another core posted an event in between) returns right away */
	if (!AuThreadPark(current_thr))
		return 1;
	AuScheduleThread(regs);
	return 1;
}

/**
 * @brief ProcessLoadExec -- loads an executable to a
 * process slot
 */
int ProcessLoadExec(int proc_id, char* filename, int argc, char** argv) {
	AuProcess* proc = AuProcessFindPID(proc_id);

	if (!proc) {
		UARTDebugOut("No process found for proc_id : %d\n", proc_id);
		return -1;
	}

	/* filename is a raw user pointer. copy it first so a malloc(strlen)
	 * overflow in the launcher (no NUL) can't make kernel strlen walk
	 * off into neighbouring user chunks. --axiss */
	char fname[128];
	memset(fname, 0, sizeof(fname));
	if (!filename)
		return -1;
	for (int i = 0; i < (int)sizeof(fname) - 1; i++) {
		char c = filename[i];
		fname[i] = c;
		if (!c)
			break;
	}
	if (!fname[0])
		return -1;

	/* prepare stuffs for passing arguments */
	int char_cnt = 0;
	for (int i = 0; i < argc; i++) {
		size_t l = strlen(argv[i]);
		char_cnt += l;
	}

	char** allocated_argv = 0;
	if (char_cnt > 0) {
		/*
		 BUGG:kmalloc: mentioned in loader.cpp inside AuLoadExecToProcess
		 */
		allocated_argv = (char**)kmalloc(argc * sizeof(char*));
		memset(allocated_argv, 0, argc * sizeof(char*));
		for (int i = 0; i < argc; i++) {
			/*
			 * TRICKY: char pointers from argv[i] is already allocated
			 * in XEShell while spawning the process in order to pass
			 * argument, so we use those allocated user memory areas
			 * directly inside the argument array and only this argument
			 * array will get freed while loading the process, pointer
			 * memory will get freed in XEShell itself
			 */
			allocated_argv[i] = argv[i];
		}
	}

	int status = AuLoadExecToProcess(proc, fname, argc, allocated_argv);
	if (status == -1) {
		if (allocated_argv)
			kfree(allocated_argv);
		UARTDebugOut("Process launched failed %s\r\n", fname);
		//exit the process
		//AuProcessExit(proc, true);
		return -1;
	}
	return status;
}

/**
 * @brief SetFileToProcess -- copies a file from one process
 * to other
 * @param fileno -- file number of the current process
 * @param dest_fdidx -- destination process file index
 * @param proc_id -- destination process id
 */
int SetFileToProcess(int fileno, int dest_fdidx, int proc_id) {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return 0;
	/* file check if current thread's process is
	 * found by checking twice, first by
	 * main thread checkup second by sub thread
	 * checkup
	 */
	AuProcess* proc = AuProcessFindThread(thr);
	if (!proc) {
		proc = AuProcessFindSubThread(thr);
		if (!proc)
			return -1;
	}

	/* now try getting the destination process by its
	* process id
	*/
	AuProcess* destproc = AuProcessFindPID(proc_id);
	if (!destproc)
		return -1;

	/* now try getting the file from current process
	 * file entry
	 */
	AuVFSNode* file = proc->fds[fileno];
	if (!file)
		return -1;

	AuVFSNode* destfile = destproc->fds[dest_fdidx];
	if (destfile)
		return -1;
	else {
		/* now we have no file entry in destination
		 * process's file index, so make entry
		 * of current process's file targeted by
		 * fileno to destination processes file
		 * entry
		 */

		destproc->fds[dest_fdidx] = file;
		file->fileCopyCount += 1;

		/* inherit the capability if inheritance is allowed */
		AuCapability* src = BordoisilaCapLookup(proc, fileno);
		if (src && !(src->flags & CAP_FLAG_NO_INHERIT)) {
			BPrintK(BORDOISILA_INFO,
					"Capability copied from proc : %s, fileno-> %d \r\n",
					proc->name,
					fileno);
			BordoisilaCapCreate(destproc, dest_fdidx, file, src->object_type, src->rights);
		}
	}
	return 0;
}

/**
* @brief CreateUserThread -- creates an user mode thread
* @return the thread index within
* the process
*/
int CreateUserThread(void (*entry)(), char* name) {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return 0;
	AuProcess* proc = AuProcessFindThread(thr);
	if (!proc) {
		proc = AuProcessFindSubThread(thr);
		if (!proc)
			return 0;
	}
	AuRegisters* regs = AA64GetCurrentRegCtx();
	int idx = AuCreateUserthread(proc, entry, name, AU_REGS_ARG2(regs));
	//current_thr->sp = (uint64_t)regs;
	//AuScheduleThread(regs);
	return idx;
}

/**
 * @brief GetEnvironmentBlock -- returns environment
 * block of this process
 */
size_t GetEnvironmenBlock() {
	AuThread* curr_thr = AuGetCurrentThread();
	AuProcess* proc = AuProcessFindThread(curr_thr);
	if (!proc) {
		proc = AuProcessFindSubThread(curr_thr);
		if (!proc)
			return NULL;
	}
	return proc->_envp_block_;
}

#ifdef ARCH_X64
extern uint64_t X64SignalReturn(AuThread* t);
/* the interrupted frame comes back whole; the result is the interrupted
 * rax, which the syscall dispatcher writes back as the return value */
uint64_t SignalReturn(int signum) {
	(void)signum;
	return X64SignalReturn(AuGetCurrentThread());
}
#else
void SignalReturn(int signum) {
	AuThread* thr = AuGetCurrentThread();
	AuRegisters* regs = (AuRegisters*)thr->sp;
	memcpy(regs, &thr->signal.regs, sizeof(AuRegisters));
	thr->elr_el1 = thr->signal.elr_el1;
	//thr->state = thr->signal.last_thread_state;
	thr->x30 = regs->x30;
}
#endif

/**
 * @brief SendSignal -- send a signal to destination 
 * thread
 * @param pid -- process id
 * @param signum -- signal number
 */
int SendSignal(int pid, int signum) {
	UARTDebugOut("Send signal called \r\n");
	AuProcess* proc = AuProcessFindPID(pid);
	if (!proc)
		return 1;
	UARTDebugOut("Sending Signal to proc : %s \r\n", proc->name);
	AuThread* mainthr = proc->main_thread;
	if (!mainthr)
		return 1;
	return AuAllocSignal(mainthr, signum);
}

/**
 * @brief SendSignalToThread -- sends a signal to
 * specific thread
 * @param thread_id -- thread id
 * @param signum -- signal num tu kela
 */
int SendSignalToThread(int thread_id, int signum) {
	UARTDebugOut("Sending signal to thread \r\n");
	AuThread* thr = AuThreadFindByID(thread_id);
	if (!thr) {
		thr = AuThreadFindByIDBlockList(thread_id);
		if (!thr) {
			thr = AuThreadFindByIDSleepList(thread_id);
			if (!thr) {
				thr = AuThreadFindByIDBlockList(thread_id);
			}
		}
	}
	if (!thr)
		return 1;
	return AuAllocSignal(thr, signum);
}
/*
 * SetSignal -- register a signal handler
 * @param signo -- signal number
 * @param handler -- handler to register
 */
int SetSignal(int signo, AuSignalHandler handler) {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return 0;
	if (signo <= 0 || signo >= 32)
		return 0;
	thr->sigs[signo] = (uint64_t*)handler;
	return 0;
}

/**
 * @brief Alarm -- schedules a timer for next one-shot
 * @param seconds -- amount of second to consider
 */
int Alarm(uint64_t seconds) {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return 0;
	return AuTimerCalculateAlarm(thr, seconds);
}

int SetITimer(int which, const itimerval_t* new_value, itimerval_t* old_value) {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return 0;
	UARTDebugOut("ITIMERVAL : itval.tv_sec : %d \r\n", new_value->it_value.tv_sec);
	UARTDebugOut("ITIMERVAL : itval.tv_usec: %d \r\n", new_value->it_value.tv_usec);
	UARTDebugOut("ITIMERVAL : interval.tv_sec : %d \r\n", new_value->it_interval.tv_sec);
	UARTDebugOut("ITIMERVAL : interval.tv_usec: %d \r\n", new_value->it_interval.tv_usec);
	return AuTimerSetITimer(thr, which, new_value, old_value);
}

int GetITimer(int which, const itimerval_t* curr_value) {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return 0;
	return AuTimerGetITimer(thr, which, curr_value);
}

/**
 * @brief ExitSubThread -- exit a sub thread from process
 */
int ExitSubThread(int thread_id) {
	AuThread* thr = AuGetCurrentThread();
	if (!thr)
		return 1;
	AuProcess* proc = AuProcessFindThread(thr);
	if (!proc) {
		proc = AuProcessFindSubThread(thr);
		if (!proc)
			return 0;
	}
	AuExitSubThread(proc, thr, thread_id);
	AuRegisters* regs = AA64GetCurrentRegCtx();
	AuScheduleThread(regs);
	//never returned
}