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

/*
 * Linux processes for PROCESS_TYPE_LINUX guests.
 *
 * fork: a new process slot whose address space is a page by page copy of
 * the parent's (device pages shared), the descriptors shared as dup shares
 * them, the mapping areas, signal actions and the forking thread's mask.
 * Its only thread resumes from a copy of the parent's syscall frame with
 * x0 = 0. vfork is a fork: the child only execs or exits.
 *
 * execve: the program is checked, then (point of no return) close-on-exec
 * descriptors close, the program loads into a new address space with a
 * new main thread, and every old thread of the process goes. The old
 * address space is destroyed once none of its threads is on a core any
 * more (deferred_roots).
 *
 * wait4: a table of the children Linux processes forked: alive, or gone
 * with a status (zombies) until their parent collects them.
 *
 * Waiting: AuScheduleThread only picks the thread to resume when the
 * exception returns, so a syscall cannot sleep in the middle. A syscall
 * with nothing to report yet re-arms its svc (elr - 4), sleeps a slice and
 * returns its original x0: the thread runs the syscall again afterwards.
 */

#include <aurora.h>
#include <_null.h>
#include <string.h>
#include <process.h>
#include <loader.h>
#include <Serv/sysserv.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Fs/vfs.h>
#include <Fs/pipe.h>
#include <Cap/capability.h>
#include <Drivers/uart.h>
#include <timer.h>
#include <Hal/AA64/sched.h>
#include <Hal/AA64/aa64lowlevel.h>
#include <Hal/linux_mm.h>
#include <Hal/linux_signal.h>
#include <Hal/linux_proc.h>
#include <Hal/linux_procfs.h>
#include <Mm/shm.h>
#include <list.h>
#include <Fs/initrd.h>

#define LNX_ENOENT	2
#define LNX_ENOEXEC 8
#define LNX_ECHILD	10
#define LNX_EAGAIN	11
#define LNX_ENOMEM	12
#define LNX_EFAULT	14
#define LNX_E2BIG	7

#define LNX_SIGKILL 9
#define LNX_SIGSEGV 11
#define LNX_SIGCHLD 17

#define LNX_CLONE_SETTLS		0x00080000
#define LNX_CLONE_PARENT_SETTID 0x00100000
#define LNX_CLONE_CHILD_CLEARTID 0x00200000
#define LNX_CLONE_CHILD_SETTID	0x01000000

#define LNX_WNOHANG 1

#define PHYS_MASK 0x0000FFFFFFFFF000ULL
#define PTE_UXN_BIT (1ULL << 54)

/* ---- thread ids ---- */

uint64_t AuLinuxTid(AuProcess* proc, AA64Thread* t) {
	if (!t)
		return 0;
	if (proc && t == proc->main_thread)
		return (uint64_t)proc->proc_id;
	return t->thread_id + LNX_TID_BIAS;
}

AA64Thread* AuLinuxThreadByTid(AuProcess* proc, uint64_t tid) {
	if (!proc)
		return NULL;
	if (proc->main_thread && tid == (uint64_t)proc->proc_id)
		return proc->main_thread;
	if (tid < LNX_TID_BIAS)
		return NULL;
	for (int i = 0; i < proc->num_thread; i++) {
		AA64Thread* t = proc->threads[i];
		if (t && t != proc->main_thread && t->thread_id == tid - LNX_TID_BIAS &&
			t->state != THREAD_STATE_KILLABLE)
			return t;
	}
	return NULL;
}

/* ---- children: alive, or gone with a status ---- */

#define KID_FREE   0
#define KID_ALIVE  1
#define KID_ZOMBIE 2
#define MAX_KIDS   256

typedef struct {
	int pid, ppid, status;
	uint8_t state;
} LnxKid;

static LnxKid kids[MAX_KIDS];

static LnxKid* kid_find(int pid) {
	for (int i = 0; i < MAX_KIDS; i++)
		if (kids[i].state != KID_FREE && kids[i].pid == pid)
			return &kids[i];
	return NULL;
}

static LnxKid* kid_new(void) {
	for (int i = 0; i < MAX_KIDS; i++)
		if (kids[i].state == KID_FREE)
			return &kids[i];
	return NULL;
}

/* ---- address spaces execve left behind ---- */

#define MAX_DEFERRED 16

typedef struct {
	uint64_t* root;
	int pid;
} LnxDeadRoot;

static LnxDeadRoot deferred_roots[MAX_DEFERRED];

static bool thread_uses_root(AA64Thread* t, uint64_t* root) {
	return t && (t->pml == (uint64_t)root || t->pml == V2P((uint64_t)root)) && t->on_cpu;
}

/* a root is free once no core runs one of its threads: its process gone
 * (the reaper waited for them all) or every thread that used it off cpu */
static void reap_deferred(void) {
	for (int i = 0; i < MAX_DEFERRED; i++) {
		LnxDeadRoot* d = &deferred_roots[i];
		if (!d->root || AuIsVirtualAddressSpaceActive(d->root))
			continue;
		AuProcess* p = AuProcessFindPID(d->pid);
		bool busy = false;
		if (p) {
			busy = thread_uses_root(p->main_thread, d->root);
			for (int k = 0; !busy && k < p->num_thread; k++)
				busy = thread_uses_root(p->threads[k], d->root);
		}
		if (busy)
			continue;
		if (AuDestroyVirtualAddressSpace(d->root))
			d->root = NULL;
	}
}

static void defer_root(uint64_t* root, int pid) {
	for (int i = 0; i < MAX_DEFERRED; i++) {
		if (!deferred_roots[i].root) {
			deferred_roots[i].root = root;
			deferred_roots[i].pid = pid;
			return;
		}
	}
	UARTDebugOut("[linux]: no room to free an old address space of pid %d \r\n", pid);
}

/* ---- restartable waits ---- */

#define MAX_WAITERS 128

typedef struct {
	uint64_t tid; /* kernel thread id, 0: free */
	uint64_t nr;
	uint64_t deadline_us;
	bool restarting;
} LnxWait;

static LnxWait waits[MAX_WAITERS];

static LnxWait* wait_slot(bool create) {
	AA64Thread* t = AuGetCurrentThread();
	if (!t)
		return NULL;
	LnxWait* free_slot = NULL;
	for (int i = 0; i < MAX_WAITERS; i++) {
		if (waits[i].tid == t->thread_id)
			return &waits[i];
		if (!waits[i].tid && !free_slot)
			free_slot = &waits[i];
	}
	if (!create)
		return NULL;
	if (!free_slot) {
		/* slots of threads that died waiting */
		for (int i = 0; i < MAX_WAITERS && !free_slot; i++)
			if (!AuThreadFindByID(waits[i].tid))
				free_slot = &waits[i];
		if (!free_slot)
			return NULL;
	}
	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->tid = t->thread_id;
	return free_slot;
}

bool AuLinuxWaitExpired(uint64_t nr, int64_t timeout_ms) {
	LnxWait* w = wait_slot(true);
	if (!w)
		return timeout_ms >= 0;
	uint64_t now = AuGetCurrentUS();
	if (!w->restarting || w->nr != nr) {
		w->nr = nr;
		w->deadline_us = timeout_ms < 0 ? UINT64_MAX : now + (uint64_t)timeout_ms * 1000;
	}
	w->restarting = false;
	if (now >= w->deadline_us) {
		w->tid = 0;
		return true;
	}
	return false;
}

void AuLinuxWaitDone(void) {
	LnxWait* w = wait_slot(false);
	if (w)
		w->tid = 0;
}

int64_t AuLinuxWaitRestart(uint64_t keep_x0, uint64_t slice_ms) {
	AA64Thread* t = AuGetCurrentThread();
	AA64Registers* regs = t ? t->syscall_regs : NULL;
	if (!regs)
		return keep_x0;
	LnxWait* w = wait_slot(true);
	if (w)
		w->restarting = true;
	/* the svc again: in the frame for the plain return, and in ELR_EL1,
	 * which the scheduler saves as the resume point */
	regs->elr -= 4;
	__asm__ volatile("msr elr_el1, %0\n isb" ::"r"((uint64_t)regs->elr));
	ProcessSleep(slice_ms ? slice_ms : 1);
	return keep_x0;
}

/* ---- exit ---- */

void AuLinuxSetExitStatus(AuProcess* proc, int status) {
	if (!proc || proc->linux_status_set)
		return;
	proc->linux_status = status;
	proc->linux_status_set = true;
}

void AuLinuxExitCurrent(AuProcess* proc, AA64Registers* regs) {
	AA64Thread* t = AuGetCurrentThread();
	AuProcessExit(proc, true);
	if (t)
		AuThreadMoveToTrash(t);
	if (regs)
		AuScheduleThread(regs);
}

void AuLinuxProcessGone(AuProcess* proc) {
	if (!proc || !(proc->type_flags & PROCESS_TYPE_LINUX))
		return;
	reap_deferred();
	int status = proc->linux_status_set ? proc->linux_status : LNX_SIGSEGV;

	/* shared mappings leave the address space before it is destroyed
	 * (their objects -- memfds, binder areas -- keep the pages), and
	 * before the descriptors that may hold those objects close */
	AuLinuxMmDetachShared(proc, proc->cr3);

	/* close through the normal path while this is still the caller's
	 * process: pipes drop their ends (a reader sees end of file) */
	AA64Thread* cur = AuGetCurrentThread();
	if (cur && (AuProcess*)cur->procSlot == proc) {
		for (int i = 0; i < FILE_DESC_PER_PROCESS; i++) {
			if (proc->fds[i])
				AuLinuxClose(proc, i);
		}
	}

	LnxKid* k = kid_find(proc->proc_id);
	if (k) {
		AuProcess* parent = k->ppid ? AuProcessFindPID(k->ppid) : NULL;
		if (parent && !(parent->state & PROCESS_STATE_DIED)) {
			k->state = KID_ZOMBIE;
			k->status = status;
			AuLinuxSignalSend(parent, LNX_SIGCHLD);
		} else {
			k->state = KID_FREE;
		}
	}
	/* its own children: zombies nobody will collect, orphans */
	for (int i = 0; i < MAX_KIDS; i++) {
		if (kids[i].state == KID_FREE || kids[i].ppid != proc->proc_id)
			continue;
		if (kids[i].state == KID_ZOMBIE) {
			kids[i].state = KID_FREE;
		} else {
			kids[i].ppid = 0;
			AuProcess* c = AuProcessFindPID(kids[i].pid);
			if (c)
				c->linux_ppid = 0;
		}
	}
}

/* ---- wait4 ---- */

static bool wait_match(LnxKid* k, AuProcess* proc, int pid) {
	if (k->state == KID_FREE || k->ppid != proc->proc_id)
		return false;
	return pid <= 0 || k->pid == pid; /* process groups: any child */
}

int64_t AuLinuxWait4(AuProcess* proc, int pid, int* ustatus, int options, uint64_t keep_x0) {
	reap_deferred();
	bool alive = false;
	for (int i = 0; i < MAX_KIDS; i++) {
		LnxKid* k = &kids[i];
		if (!wait_match(k, proc, pid))
			continue;
		if (k->state == KID_ALIVE) {
			alive = true;
			continue;
		}
		int got = k->pid;
		if (ustatus)
			*ustatus = k->status;
		k->state = KID_FREE;
		AuLinuxWaitDone();
		return got;
	}
	if (!alive) {
		AuLinuxWaitDone();
		return -LNX_ECHILD;
	}
	if (options & LNX_WNOHANG) {
		AuLinuxWaitDone();
		return 0;
	}
	return AuLinuxWaitRestart(keep_x0, 5);
}

/* ---- fork ---- */

static uint64_t* l3_entry(uint64_t* root, uint64_t va) {
	uint64_t d = root[(va >> 39) & 0x1FF];
	if ((d & 3) != 3)
		return NULL;
	uint64_t* t = (uint64_t*)P2V(d & PHYS_MASK);
	d = t[(va >> 30) & 0x1FF];
	if ((d & 3) != 3)
		return NULL;
	t = (uint64_t*)P2V(d & PHYS_MASK);
	d = t[(va >> 21) & 0x1FF];
	if ((d & 3) != 3)
		return NULL;
	t = (uint64_t*)P2V(d & PHYS_MASK);
	return &t[(va >> 12) & 0x1FF];
}

static void clean_for_exec(void* page) {
	for (uint64_t a = (uint64_t)page; a < (uint64_t)page + PAGE_SIZE; a += 64)
		__asm__ volatile("dc cvau, %0" ::"r"(a) : "memory");
}

/* one page of the parent into the child: device pages shared, the rest
 * copied (into the page the child already has there: stack, envp) */
static bool copy_page(AuProcess* parent, uint64_t* dst, uint64_t va, uint64_t pte, int owner) {
	uint64_t phys = pte & PHYS_MASK;
	uint64_t* slot = l3_entry(dst, va);
	LnxPagesObj* obj = NULL;
	if (AuLinuxMmSharedAt(parent, va, &obj)) {
		/* MAP_SHARED: the same page, one more mapping of its object */
		if (!slot || !(*slot & 1)) {
			if (!AuMapPageEx(dst, phys, va, PTE_NORMAL_MEM | PTE_AP_RW_USER))
				return false;
			slot = l3_entry(dst, va);
		}
		if (slot)
			*slot = pte;
		if (obj)
			obj->mapped(obj, 1);
		return true;
	}
	if (AuRamdiskContains(phys)) {
		/* a file page mapped from the ramdisk: shared, read only (a write
		 * copies it, in either process) */
		if (!slot || !(*slot & 1)) {
			if (!AuMapPageEx(dst, phys, va, PTE_NORMAL_MEM | PTE_AP_RW_USER))
				return false;
			slot = l3_entry(dst, va);
		}
		if (slot)
			*slot = pte;
		return true;
	}
	if (((pte >> 2) & 7) == 0) { /* attribute index 0: device memory */
		if (!slot || !(*slot & 1)) {
			if (!AuMapPageEx(dst, phys, va, PTE_DEVICE_MEM | PTE_AP_RW_USER))
				return false;
			slot = l3_entry(dst, va);
		}
		if (slot)
			*slot = pte;
		return true;
	}
	if (slot && (*slot & 1)) {
		memcpy((void*)P2V(*slot & PHYS_MASK), (void*)P2V(phys), PAGE_SIZE);
		return true;
	}
	uint64_t np = AuPmmngrAllocPageForOwner(AURORA_PAGE_NORMAL, owner);
	if (!np || np == PMM_INVALID_PHYS)
		return false;
	memcpy((void*)P2V(np), (void*)P2V(phys), PAGE_SIZE);
	if (!(pte & PTE_UXN_BIT))
		clean_for_exec((void*)P2V(np));
	if (!AuMapPageEx(dst, np, va, PTE_NORMAL_MEM | PTE_AP_RW_USER)) {
		AuPmmngrReleasePage(np);
		return false;
	}
	slot = l3_entry(dst, va);
	if (slot)
		*slot = (pte & ~PHYS_MASK) | np;
	return true;
}

/* the user half (entries 0..255) of src into dst */
static bool copy_space(AuProcess* parent, uint64_t* src, uint64_t* dst, int owner) {
	for (uint64_t i0 = 0; i0 < 256; i0++) {
		uint64_t d0 = src[i0];
		if ((d0 & 3) != 3)
			continue;
		uint64_t* l1 = (uint64_t*)P2V(d0 & PHYS_MASK);
		for (uint64_t i1 = 0; i1 < 512; i1++) {
			uint64_t d1 = l1[i1];
			if ((d1 & 3) != 3) {
				if ((d1 & 3) == 1)
					UARTDebugOut("[linux]: fork: block mapping skipped \r\n");
				continue;
			}
			uint64_t* l2 = (uint64_t*)P2V(d1 & PHYS_MASK);
			for (uint64_t i2 = 0; i2 < 512; i2++) {
				uint64_t d2 = l2[i2];
				if ((d2 & 3) != 3) {
					if ((d2 & 3) == 1)
						UARTDebugOut("[linux]: fork: block mapping skipped \r\n");
					continue;
				}
				uint64_t* l3 = (uint64_t*)P2V(d2 & PHYS_MASK);
				for (uint64_t i3 = 0; i3 < 512; i3++) {
					uint64_t pte = l3[i3];
					if ((pte & 3) != 3)
						continue;
					uint64_t va = (i0 << 39) | (i1 << 30) | (i2 << 21) | (i3 << 12);
					if (!copy_page(parent, dst, va, pte, owner))
						return false;
				}
			}
		}
	}
	__asm__ volatile("dsb ish\n ic ialluis\n dsb ish\n isb" ::: "memory");
	return true;
}

/* a descriptor shared with the child, as dup shares it */
static void copy_fd(AuProcess* parent, AuProcess* child, int i) {
	AuVFSNode* f = parent->fds[i];
	if (!f)
		return;
	if (f->flags & FS_FLAG_SOCKET) {
		/* a socket's close frees its node: not shareable yet */
		UARTDebugOut("[linux]: fork: socket fd %d not inherited \r\n", i);
		return;
	}
	child->fds[i] = f;
	f->fileCopyCount++;
	if ((f->flags & FS_FLAG_PIPE) && f->device)
		((AuPipe*)f->device)->refcount++;
	if (parent->caps[i].valid) {
		child->caps[i] = parent->caps[i];
		child->caps[i].owner = child->creds.uid;
	}
}

/* a tid into a process's memory, through its tables (the child's space
 * is not the active one) */
static void write_tid_in(uint64_t* root, uint64_t uaddr, uint32_t tid) {
	if (!uaddr || (uaddr & 3))
		return;
	uint64_t* slot = l3_entry(root, uaddr & ~(uint64_t)(PAGE_SIZE - 1));
	if (!slot || !(*slot & 1))
		return;
	*(uint32_t*)(P2V(*slot & PHYS_MASK) + (uaddr & (PAGE_SIZE - 1))) = tid;
}

int64_t AuLinuxFork(AuProcess* parent, AA64Registers* regs, uint64_t flags, uint64_t newsp,
					uint64_t parent_tid, uint64_t tls, uint64_t child_tid) {
	AA64Thread* pthr = AuGetCurrentThread();
	if (!parent || !regs || !pthr)
		return -LNX_EFAULT;
	reap_deferred();
	LnxKid* k = kid_new();
	if (!k)
		return -LNX_EAGAIN;

	AuProcess* child = AuCreateProcessSlot(parent, parent->name);
	if (!child)
		return -LNX_ENOMEM;
	child->type_flags |= PROCESS_TYPE_LINUX;
	child->linux_ppid = parent->proc_id;
	child->_user_stack_index_ = parent->_user_stack_index_;
	child->proc_mem_heap = parent->proc_mem_heap;
	child->proc_heapmem_len = parent->proc_heapmem_len;
	child->mmap_next = parent->mmap_next;
	child->shm_break = parent->shm_break;
	child->linux_arg_start = parent->linux_arg_start;
	child->linux_arg_end = parent->linux_arg_end;
	child->_main_stack_ = parent->_main_stack_;

	if (!copy_space(parent, parent->cr3, child->cr3, child->proc_id) || !AuLinuxMmFork(parent, child)) {
		UARTDebugOut("[linux]: fork: out of memory \r\n");
		child->state = PROCESS_STATE_DIED; /* no threads: the reaper takes it */
		return -LNX_ENOMEM;
	}
	for (int i = 0; i < FILE_DESC_PER_PROCESS; i++)
		copy_fd(parent, child, i);
	if (parent->linux_exe) {
		size_t n = strlen(parent->linux_exe) + 1;
		child->linux_exe = (char*)kmalloc(n);
		if (child->linux_exe)
			memcpy(child->linux_exe, parent->linux_exe, n);
	}

	uint32_t cpid = (uint32_t)child->proc_id;
	if (flags & LNX_CLONE_CHILD_SETTID)
		write_tid_in(child->cr3, child_tid, cpid);

	/* the child's thread: the parent's syscall frame, returning 0 */
	uint64_t top = AuCreateKernelStack(child->cr3) & ~(uint64_t)15;
	AA64Registers* frame = (AA64Registers*)(top - sizeof(AA64Registers));
	memcpy(frame, regs, sizeof(AA64Registers));
	frame->x0 = 0;
	if (newsp)
		frame->EL0SP = (int64_t)newsp;

	k->pid = (int)cpid;
	k->ppid = parent->proc_id;
	k->status = 0;
	k->state = KID_ALIVE;

	uint64_t sched_daif = AuSchedLock();
	AA64Thread* t = AuCreateSubKthread(AuProcessEntSubThread, (uint64_t)frame, child->cr3, "lfork");
	t->threadType = THREAD_LEVEL_USER | THREAD_LEVEL_SUBTHREAD;
	t->procSlot = child;
	t->justStored = true;
	t->elr_el1 = read_elr_el1();
	t->spsr_el1 = read_spsr_el1();
	t->sp = (uint64_t)frame;
	t->linux_tls = (flags & LNX_CLONE_SETTLS) ? tls : aa64_read_tpidr_el0();
	/* callee-saved d8..d15 survive a call: the FP state comes along */
	aa64_store_fp(t->fp_regs, &t->fpcr, &t->fpsr);
	if (flags & LNX_CLONE_CHILD_CLEARTID)
		t->clear_child_tid = child_tid;
	child->main_thread = t;
	AuSchedUnlock(sched_daif);
	/* the child runs no syscall before this one ends (kernel lock) */
	AuLinuxSignalFork(parent, child, pthr->thread_id, t->thread_id);

	if (flags & LNX_CLONE_PARENT_SETTID)
		write_tid_in(parent->cr3, parent_tid, cpid);
	return (int64_t)cpid;
}

/* ---- execve ---- */

#define EXEC_MAX_VEC 1024
#define EXEC_MAX_STR 4096

static char* dup_user_str(const char* u) {
	if (!u)
		return NULL;
	size_t n = 0;
	while (n < EXEC_MAX_STR && u[n])
		n++;
	if (n == EXEC_MAX_STR)
		return NULL;
	char* k = (char*)kmalloc(n + 1);
	if (!k)
		return NULL;
	memcpy(k, u, n);
	k[n] = 0;
	return k;
}

static void free_vec(char** v, int n) {
	if (!v)
		return;
	for (int i = 0; i < n; i++)
		if (v[i])
			kfree(v[i]);
	kfree(v);
}

/* a NULL terminated user vector into the kernel: its count, -errno */
static int dup_user_vec(char** u, char*** out) {
	*out = NULL;
	int n = 0;
	if (u)
		while (n < EXEC_MAX_VEC && u[n])
			n++;
	if (n == EXEC_MAX_VEC)
		return -LNX_E2BIG;
	char** v = (char**)kmalloc(sizeof(char*) * (size_t)(n + 1));
	if (!v)
		return -LNX_ENOMEM;
	memset(v, 0, sizeof(char*) * (size_t)(n + 1));
	for (int i = 0; i < n; i++) {
		v[i] = dup_user_str(u[i]);
		if (!v[i]) {
			free_vec(v, i);
			return -LNX_EFAULT;
		}
	}
	*out = v;
	return n;
}

int64_t AuLinuxExecve(AuProcess* proc, const char* upath, char** uargv, char** uenvp) {
	AA64Thread* cur = AuGetCurrentThread();
	AA64Registers* regs = cur ? cur->syscall_regs : NULL;
	if (!proc || !regs)
		return -LNX_EFAULT;
	reap_deferred();

	char* path = dup_user_str(upath);
	if (!path)
		return -LNX_EFAULT;
	int chk = AuLinuxCheckProgram(path);
	if (chk != 0) {
		kfree(path);
		return chk == -1 ? -LNX_ENOENT : -LNX_ENOEXEC;
	}
	char** argv;
	char** envp;
	int argc = dup_user_vec(uargv, &argv);
	if (argc < 0) {
		kfree(path);
		return argc;
	}
	int envc = dup_user_vec(uenvp, &envp);
	if (envc < 0) {
		free_vec(argv, argc);
		kfree(path);
		return envc;
	}
	if (argc == 0) { /* argv[0] is expected */
		kfree(argv);
		argv = (char**)kmalloc(sizeof(char*) * 2);
		argv[0] = dup_user_str(path);
		argv[1] = NULL;
		argc = 1;
	}

	/* point of no return: close-on-exec descriptors */
	for (int fd = 0; fd < FILE_DESC_PER_PROCESS; fd++) {
		if (proc->fds[fd] && AuLinuxGetCloexec(proc, fd))
			AuLinuxClose(proc, fd);
		AuLinuxSetCloexec(proc, fd, false);
	}

	/* XenevaOS shared memory (a window's buffers) leaves the old space,
	 * which is destroyed later: the compositor's pages must not go with it */
	AuSHMUnmapAll(proc);
	proc->shmmaps = initialize_list();

	uint64_t* old_cr3 = proc->cr3;
	AA64Thread* old_main = proc->main_thread;
	int old_threads = proc->num_thread;

	uint64_t* cr3 = AuCreateVirtualAddressSpace();
	proc->cr3 = cr3;
	proc->_user_stack_index_ = 0;
	uint64_t st = (uint64_t)CreateUserStack(proc, cr3);
	proc->_main_stack_ = (st + 15) & ~(uint64_t)15;
	uint64_t envp_phys = AuPmmngrAllocPageForOwner(AURORA_PAGE_NORMAL, proc->proc_id);
	if (envp_phys && envp_phys != PMM_INVALID_PHYS) {
		uint64_t* old_env = l3_entry(old_cr3, 0x5000);
		if (old_env && (*old_env & 1))
			memcpy((void*)P2V(envp_phys), (void*)P2V(*old_env & PHYS_MASK), PAGE_SIZE);
		else
			memset((void*)P2V(envp_phys), 0, PAGE_SIZE);
		AuMapPageEx(cr3, envp_phys, 0x5000, PTE_AP_RW_USER | PTE_NORMAL_MEM);
	}
	proc->proc_mem_heap = PROCESS_BREAK_ADDRESS;
	proc->proc_heapmem_len = 0;
	proc->mmap_next = PROCESS_MMAP_ADDRESS;
	AuLinuxMmExecReset(proc, old_cr3);

	/* the program's name for logs and process lists */
	const char* base = path;
	for (const char* c = path; *c; c++)
		if (*c == '/')
			base = c + 1;
	strncpy(proc->name, base, sizeof(proc->name) - 1);
	proc->name[sizeof(proc->name) - 1] = 0;

	/* the loader copies the argv strings and frees only the array */
	char** strs = (char**)kmalloc(sizeof(char*) * (size_t)argc);
	if (strs)
		memcpy(strs, argv, sizeof(char*) * (size_t)argc);
	proc->main_thread = NULL;
	int r = AuLinuxLoadProgram(proc, path, argc, argv, envc, envp);
	if (r != 0) {
		if (strs)
			kfree(strs);
		UARTDebugOut("[linux]: execve %s failed after the point of no return \r\n", path);
		free_vec(argv, argc);
		proc->main_thread = old_main;
		proc->cr3 = old_cr3;
		AuDestroyVirtualAddressSpace(cr3);
		kfree(path);
		AuLinuxSetExitStatus(proc, LNX_SIGKILL);
		AuLinuxExitCurrent(proc, regs);
		return 0;
	}
	/* envp stays with the new main thread until its stack is built */
	if (strs)
		free_vec(strs, argc);
	kfree(path);

	AA64Thread* new_main = proc->main_thread;
	AuLinuxSignalExec(proc, cur->thread_id, new_main->thread_id);

	/* every old thread goes; they stay listed so the reaper frees them */
	for (int i = 0; i < old_threads; i++) {
		AA64Thread* t = proc->threads[i];
		if (t && t != cur)
			AuThreadMoveToTrash(t);
	}
	bool listed = false;
	for (int i = 0; i < proc->num_thread; i++)
		if (proc->threads[i] == old_main)
			listed = true;
	if (old_main && old_main != cur)
		AuThreadMoveToTrash(old_main);
	if (old_main && !listed && proc->num_thread < MAX_THREADS_PER_PROCESS)
		proc->threads[proc->num_thread++] = old_main;
	if (cur != old_main) {
		listed = false;
		for (int i = 0; i < proc->num_thread; i++)
			if (proc->threads[i] == cur)
				listed = true;
		if (!listed && proc->num_thread < MAX_THREADS_PER_PROCESS)
			proc->threads[proc->num_thread++] = cur;
	}
	AuThreadMoveToTrash(cur);

	defer_root(old_cr3, proc->proc_id);
	AuScheduleThread(regs);
	return 0;
}
