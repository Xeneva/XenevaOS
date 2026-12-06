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
 * Linux signals for PROCESS_TYPE_LINUX guests.
 *
 * Per process: the 64 actions (handler, flags, restorer, mask). Per thread
 * (by thread id): the blocked mask, pending signals and the alternate
 * stack. kill / tkill / tgkill mark a signal pending; it is delivered when
 * the thread next returns from a Linux syscall -- at once when a thread
 * signals itself (raise).
 *
 * Delivery builds the arm64 struct rt_sigframe below the guest's stack
 * (or on its alternate stack): siginfo (128 bytes), then the ucontext with
 * the interrupted registers in uc_mcontext (fault_address, x0..x30, sp,
 * pc, pstate, and a __reserved area holding only the terminating record),
 * and a frame record for unwinders. The handler starts with x0 = signo,
 * x1 = &info, x2 = &uc, lr = the action's restorer, which calls
 * rt_sigreturn: the registers and mask come back from the frame. Without
 * SA_RESTORER (bionic on arm64, which expects Linux's vDSO trampoline) lr
 * is a page of this layer's own mapped into the process, LNX_SIGTRAMP:
 * "mov x8, #139; svc #0".
 *
 * Signals are taken on the way back to EL0: after a syscall, at a fault
 * of the thread (SIGSEGV, SIGBUS, SIGILL, SIGTRAP with si_addr; a blocked
 * or ignored fault signal takes its default action, as on Linux), and when
 * the scheduler resumes a preempted thread from its exception frame, so a
 * thread in a loop sees them within a tick. The frame carries the FP/SIMD
 * registers (fpsimd_context in __reserved): the exception vectors keep
 * them in the 528 bytes below every register frame (rt_sigreturn puts them
 * back there); a resumed thread has them in its thread state.
 *
 * The resume path holds the kernel lock only when it is free (trylock)
 * and never ends a process there: a fatal default action records the
 * status and sends the thread to an exit_group stub on the trampoline page.
 *
 * Default actions: SIGCHLD, SIGCONT, SIGURG, SIGWINCH are ignored, the
 * rest end the process.
 */

#include <aurora.h>
#include <_null.h>
#include <string.h>
#include <process.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Drivers/uart.h>
#include <Hal/AA64/sched.h>
#include <Sync/bkl.h>
#include <Hal/linux_signal.h>
#include <Hal/linux_proc.h>

#define NSIG_LNX 64

#define LNX_SIGKILL	 9
#define LNX_SIGSTOP	 19
#define LNX_SIGCHLD	 17
#define LNX_SIGCONT	 18
#define LNX_SIGURG	 23
#define LNX_SIGWINCH 28

#define LNX_SA_SIGINFO	 0x00000004u
#define LNX_SA_ONSTACK	 0x08000000u
#define LNX_SA_RESTORER	 0x04000000u
#define LNX_SA_NODEFER	 0x40000000u
#define LNX_SA_RESETHAND 0x80000000u

#define LNX_SS_ONSTACK 1
#define LNX_SS_DISABLE 2

#define LNX_SI_USER	 0
#define LNX_SI_TKILL (-6)

#define LNX_EINVAL 22
#define LNX_EAGAIN 11
#define LNX_EFAULT 14
#define LNX_ESRCH  3
#define LNX_ENOMEM 12
#define LNX_ENOSYS 38

#define SIG_BIT(s) (1ULL << ((s) - 1))

typedef struct {
	uint64_t handler, flags, restorer, mask;
} LnxAction;

typedef struct {
	uint64_t tid;
	uint64_t blocked, pending;
	int pending_code[NSIG_LNX + 1]; /* si_code of the pending one */
	int pending_pid[NSIG_LNX + 1];
	uint64_t pending_addr[NSIG_LNX + 1]; /* si_addr of a fault */
	uint64_t alt_sp, alt_size;
	uint32_t alt_flags;
} LnxSigThread;

#define LNX_SIG_THREADS 128

typedef struct _lnx_sig_ {
	LnxAction act[NSIG_LNX + 1];
	LnxSigThread thr[LNX_SIG_THREADS];
	bool tramp;
} LnxSig;

/* the sigreturn trampoline page: high in the guest's space, above the
 * mmap window (Hal/linux_mm.c ends at 0x7F0000000000) */
#define LNX_SIGTRAMP 0x00007F7FFFFFE000ULL
#define LNX_EXITSTUB (LNX_SIGTRAMP + 8)

static bool tramp_map(AuProcess* proc, LnxSig* s) {
	if (s->tramp)
		return true;
	uint64_t phys = AuPmmngrAllocPageForOwner(AURORA_PAGE_NORMAL, proc->proc_id);
	if (!phys || phys == PMM_INVALID_PHYS)
		return false;
	uint32_t* code = (uint32_t*)P2V(phys);
	memset(code, 0, PAGE_SIZE);
	code[0] = 0xD2801168u; /* mov x8, #139 (rt_sigreturn) */
	code[1] = 0xD4000001u; /* svc #0 */
	code[2] = 0xD2800BC8u; /* LNX_EXITSTUB: mov x8, #94 (exit_group) */
	code[3] = 0xD4000001u; /* svc #0 */
	__asm__ volatile("dc cvau, %0\n dsb ish\n ic ialluis\n dsb ish\n isb" ::"r"(code) : "memory");
	if (!AuMapPage(phys, LNX_SIGTRAMP, (uint8_t)(PTE_NORMAL_MEM | PTE_AP_RW_USER))) {
		AuPmmngrReleasePage(phys);
		return false;
	}
	AuVPage* pg = AuVmmngrGetPage(LNX_SIGTRAMP, VIRT_GETPAGE_ONLY_RET, VIRT_GETPAGE_ONLY_RET);
	if (pg) {
		pg->bits.ap = 3; /* EL0 read only */
		pg->bits.uxn = 0;
		pg->bits.pxn = 1;
	}
	__asm__ volatile("dsb ishst\n tlbi vmalle1is\n dsb ish\n isb" ::: "memory");
	s->tramp = true;
	return true;
}

static int64_t send(AuProcess* proc, uint64_t tid, int sig, int code, int from_pid);
static LnxSigThread* thr_of(struct _lnx_sig_* s, uint64_t tid, bool create);

static LnxSig* sig_of(AuProcess* proc, bool create) {
	if (!proc)
		return NULL;
	LnxSig* s = (LnxSig*)proc->linux_sig;
	if (s || !create)
		return s;
	s = (LnxSig*)kmalloc(sizeof(LnxSig));
	if (!s)
		return NULL;
	memset(s, 0, sizeof(LnxSig));
	proc->linux_sig = s;
	return s;
}

/* fork: the actions, and the forking thread's mask and alternate stack
 * for the child's only thread; nothing pending */
void AuLinuxSignalFork(AuProcess* parent, AuProcess* child, uint64_t parent_tid,
					   uint64_t child_tid) {
	LnxSig* ps = sig_of(parent, false);
	if (!ps)
		return;
	LnxSig* cs = sig_of(child, true);
	if (!cs)
		return;
	memcpy(cs->act, ps->act, sizeof(cs->act));
	cs->tramp = ps->tramp; /* the page came along with the address space */
	LnxSigThread* pt = thr_of(ps, parent_tid, false);
	LnxSigThread* ct = thr_of(cs, child_tid, true);
	if (pt && ct) {
		ct->blocked = pt->blocked;
		ct->alt_sp = pt->alt_sp;
		ct->alt_size = pt->alt_size;
		ct->alt_flags = pt->alt_flags;
	}
}

/* execve: handled signals go back to their default (ignored ones stay
 * ignored), the trampoline page has to be mapped again, alternate stacks
 * are gone; masks and pending signals stay */
void AuLinuxSignalExec(AuProcess* proc, uint64_t old_tid, uint64_t new_tid) {
	LnxSig* s = sig_of(proc, false);
	if (!s)
		return;
	for (int i = 1; i <= NSIG_LNX; i++)
		if (s->act[i].handler != 1) {
			s->act[i].handler = 0;
			s->act[i].flags = 0;
			s->act[i].restorer = 0;
		}
	s->tramp = false;
	LnxSigThread keep;
	LnxSigThread* t = thr_of(s, old_tid, false);
	if (t)
		keep = *t;
	for (int i = 0; i < LNX_SIG_THREADS; i++)
		s->thr[i].tid = 0;
	if (t) {
		LnxSigThread* n = thr_of(s, new_tid, true);
		if (n) {
			n->blocked = keep.blocked;
			n->pending = keep.pending;
		}
	}
}

/* a signal for the process (its main thread takes it): SIGCHLD to a parent */
/* a new thread of the process (clone with CLONE_VM): the mask of the
 * thread that made it, no alternate stack, nothing pending -- Linux's
 * rules. bionic blocks every signal around clone and the new thread
 * unblocks them once its TLS is set up. */
void AuLinuxSignalThreadNew(AuProcess* proc, uint64_t parent_tid, uint64_t child_tid) {
	LnxSig* s = sig_of(proc, false);
	if (!s)
		return;
	LnxSigThread* pt = thr_of(s, parent_tid, false);
	LnxSigThread* ct = thr_of(s, child_tid, true);
	if (!ct)
		return;
	uint64_t keep_tid = ct->tid;
	memset(ct, 0, sizeof(*ct));
	ct->tid = keep_tid;
	if (pt)
		ct->blocked = pt->blocked;
}

/* a thread ended: its slot is free again */
void AuLinuxSignalThreadGone(AuProcess* proc, uint64_t tid) {
	LnxSig* s = sig_of(proc, false);
	LnxSigThread* t = s ? thr_of(s, tid, false) : NULL;
	if (t)
		memset(t, 0, sizeof(*t));
}

void AuLinuxSignalSend(AuProcess* proc, int sig) {
	if (proc && proc->main_thread && (proc->type_flags & PROCESS_TYPE_LINUX))
		send(proc, proc->main_thread->thread_id, sig, LNX_SI_USER, 0);
}

void AuLinuxSignalFree(AuProcess* proc) {
	LnxSig* s = sig_of(proc, false);
	if (!s)
		return;
	kfree(s);
	proc->linux_sig = NULL;
}

static LnxSigThread* thr_of(struct _lnx_sig_* s, uint64_t tid, bool create) {
	LnxSigThread* free_slot = NULL;
	for (int i = 0; i < LNX_SIG_THREADS; i++) {
		if (s->thr[i].tid == tid)
			return &s->thr[i];
		if (!s->thr[i].tid && !free_slot)
			free_slot = &s->thr[i];
	}
	if (!create || !free_slot)
		return NULL;
	memset(free_slot, 0, sizeof(*free_slot));
	free_slot->tid = tid;
	return free_slot;
}

static int64_t send(AuProcess* proc, uint64_t tid, int sig, int code, int from_pid) {
	if (sig < 0 || sig > NSIG_LNX)
		return -LNX_EINVAL;
	if (sig == 0)
		return 0; /* existence check */
	LnxSig* s = sig_of(proc, true);
	if (!s)
		return -LNX_ENOMEM;
	LnxSigThread* t = thr_of(s, tid, true);
	if (!t)
		return -LNX_ENOMEM;
	t->pending |= SIG_BIT(sig);
	t->pending_code[sig] = code;
	t->pending_pid[sig] = from_pid;
	t->pending_addr[sig] = 0;
	return 0;
}

/* ---- registers by number ---- */

static int64_t* reg_ptr(AA64Registers* r, int n) {
	switch (n) {
	case 0: return &r->x0;
	case 1: return &r->x1;
	case 2: return &r->x2;
	case 3: return &r->x3;
	case 4: return &r->x4;
	case 5: return &r->x5;
	case 6: return &r->x6;
	case 7: return &r->x7;
	case 8: return &r->x8;
	case 9: return &r->x9;
	case 10: return &r->x10;
	case 11: return &r->x11;
	case 12: return &r->x12;
	case 13: return &r->x13;
	case 14: return &r->x14;
	case 15: return &r->x15;
	case 16: return &r->x16;
	case 17: return &r->x17;
	case 18: return &r->x18;
	case 19: return &r->x19;
	case 20: return &r->x20;
	case 21: return &r->x21;
	case 22: return &r->x22;
	case 23: return &r->x23;
	case 24: return &r->x24;
	case 25: return &r->x25;
	case 26: return &r->x26;
	case 27: return &r->x27;
	case 28: return &r->x28;
	case 29: return &r->x29;
	default: return &r->x30;
	}
}

/* ---- the frame (arm64 struct rt_sigframe) ---- */

#define SIGINFO_BYTES	128
#define UC_OFF			SIGINFO_BYTES		/* struct ucontext */
#define UC_STACK_OFF	(UC_OFF + 16)		/* uc_stack */
#define UC_SIGMASK_OFF	(UC_OFF + 40)		/* uc_sigmask */
#define MC_OFF			(UC_OFF + 176)		/* uc_mcontext, 16 aligned */
#define MC_REGS_OFF		(MC_OFF + 8)
#define MC_SP_OFF		(MC_OFF + 256)
#define MC_PC_OFF		(MC_OFF + 264)
#define MC_PSTATE_OFF	(MC_OFF + 272)
#define MC_RESERVED_OFF (MC_OFF + 288)
#define FRAME_BYTES		(MC_RESERVED_OFF + 4096)

/* struct fpsimd_context, the first record in __reserved */
#define FPSIMD_MAGIC 0x46508001u
#define FPSIMD_BYTES 528
/* the vectors' FP frame below the register frame: q0..q31, fpcr, fpsr */
#define FP_FRAME(regs) ((uint8_t*)(regs) - 528)

static void put64(uint64_t a, uint64_t v) {
	memcpy((void*)a, &v, 8);
}

static uint64_t get64(uint64_t a) {
	uint64_t v;
	memcpy(&v, (void*)a, 8);
	return v;
}

static bool default_ignored(int sig) {
	return sig == LNX_SIGCHLD || sig == LNX_SIGCONT || sig == LNX_SIGURG || sig == LNX_SIGWINCH;
}

static void deliver(AuProcess* proc, AA64Registers* regs, bool from_irq, const uint8_t* fpq,
					uint64_t fpcr, uint64_t fpsr) {
	LnxSig* s = sig_of(proc, false);
	AA64Thread* thr = AuGetCurrentThread();
	if (!s || !thr || !regs)
		return;
	LnxSigThread* t = thr_of(s, thr->thread_id, false);
	if (!t)
		return;
	uint64_t ready = t->pending & ~(t->blocked & ~(SIG_BIT(LNX_SIGKILL) | SIG_BIT(LNX_SIGSTOP)));
	if (!ready)
		return;
	int sig = 1;
	while (!(ready & SIG_BIT(sig)))
		sig++;
	t->pending &= ~SIG_BIT(sig);
	LnxAction* a = &s->act[sig];

	if (a->handler == 1 /* SIG_IGN */ || (a->handler == 0 && default_ignored(sig)))
		return;
	if (a->handler == 0 || sig == LNX_SIGKILL) {
		UARTDebugOut("[linux]: signal %d ends %s (pc %x) \r\n", sig, proc->name, regs->elr);
		AuLinuxSetExitStatus(proc, sig); /* wait4: killed by sig */
		if (from_irq) {
			/* the exit runs as the thread's own syscall */
			if (tramp_map(proc, s))
				regs->elr = (int64_t)LNX_EXITSTUB;
			return;
		}
		AuLinuxExitCurrent(proc, regs);
		return;
	}

	/* where the frame goes: the alternate stack when asked for and the
	 * thread is not on it already */
	uint64_t sp = (uint64_t)regs->EL0SP;
	if ((a->flags & LNX_SA_ONSTACK) && t->alt_size && !(t->alt_flags & LNX_SS_DISABLE) &&
		!(sp >= t->alt_sp && sp < t->alt_sp + t->alt_size))
		sp = t->alt_sp + t->alt_size;
	uint64_t record = (sp - 16) & ~(uint64_t)15; /* frame record: fp, lr */
	uint64_t frame = (record - FRAME_BYTES) & ~(uint64_t)15;
	memset((void*)frame, 0, FRAME_BYTES);

	/* siginfo: signo, errno, code, then pid and uid of the sender */
	int32_t si[6] = {sig, 0, t->pending_code[sig], 0, t->pending_pid[sig], 0};
	memcpy((void*)frame, si, sizeof(si));
	if (t->pending_addr[sig])
		put64(frame + 16, t->pending_addr[sig]); /* si_addr */
	put64(frame + MC_OFF, t->pending_addr[sig]); /* fault_address */

	/* ucontext: the stack, the mask in force, the interrupted registers */
	put64(frame + UC_STACK_OFF, t->alt_sp);
	uint32_t ssf = t->alt_size ? 0 : LNX_SS_DISABLE;
	memcpy((void*)(frame + UC_STACK_OFF + 8), &ssf, 4);
	put64(frame + UC_STACK_OFF + 16, t->alt_size);
	put64(frame + UC_SIGMASK_OFF, t->blocked);
	for (int i = 0; i < 31; i++)
		put64(frame + MC_REGS_OFF + 8 * i, (uint64_t)*reg_ptr(regs, i));
	put64(frame + MC_SP_OFF, (uint64_t)regs->EL0SP);
	put64(frame + MC_PC_OFF, (uint64_t)regs->elr);
	put64(frame + MC_PSTATE_OFF, (uint64_t)regs->spsr);
	/* FP/SIMD: fpsimd_context, then the zero terminator record */
	{
		uint64_t rec = frame + MC_RESERVED_OFF;
		uint32_t hdr[4] = {FPSIMD_MAGIC, FPSIMD_BYTES, (uint32_t)fpsr, (uint32_t)fpcr};
		memcpy((void*)rec, hdr, sizeof(hdr));
		memcpy((void*)(rec + 16), fpq, 512);
	}
	put64(record, (uint64_t)regs->x29);
	put64(record + 8, (uint64_t)regs->x30);

	/* the handler's mask; SA_RESETHAND makes the action one-shot */
	t->blocked |= a->mask | ((a->flags & LNX_SA_NODEFER) ? 0 : SIG_BIT(sig));
	t->blocked &= ~(SIG_BIT(LNX_SIGKILL) | SIG_BIT(LNX_SIGSTOP));
	uint64_t handler = a->handler;
	uint64_t restorer = (a->flags & LNX_SA_RESTORER) ? a->restorer : 0;
	if (!restorer && tramp_map(proc, s))
		restorer = LNX_SIGTRAMP;
	if (a->flags & LNX_SA_RESETHAND)
		a->handler = 0;

	regs->x0 = sig;
	regs->x1 = (int64_t)frame;
	regs->x2 = (int64_t)(frame + UC_OFF);
	regs->x29 = (int64_t)record;
	regs->x30 = (int64_t)restorer;
	regs->EL0SP = (int64_t)frame;
	regs->elr = (int64_t)handler;
}

/* the vectors' FP frame below regs */
static void deliver_exc(AuProcess* proc, AA64Registers* regs) {
	uint8_t* fp = FP_FRAME(regs);
	uint64_t fpcr, fpsr;
	memcpy(&fpcr, fp + 512, 8);
	memcpy(&fpsr, fp + 520, 8);
	deliver(proc, regs, false, fp, fpcr, fpsr);
}

void AuLinuxSignalDeliver(AuProcess* proc, AA64Registers* regs) {
	deliver_exc(proc, regs);
}

/* a fault: forced like Linux's force_sig_fault -- blocked or ignored, it
 * takes the default action */
extern bool AuLinuxAddrName(AuProcess* proc, uint64_t addr, char* out, size_t cap, uint64_t* file_off);

extern bool AuLinuxAddrName(AuProcess* proc, uint64_t addr, char* out, size_t cap, uint64_t* file_off);

/* the last fault of each process, kept quietly: printed when it turns
 * out to be fatal (bionic's crash handler starts its pseudothread) */
typedef struct {
	int pid;
	int sig, code;
	uint64_t tid, pc, lr, addr, sp;
	uint64_t x[31];
	uint64_t at_sp[40];
	char name[9];
} LnxLastFault;
#define LNX_LAST_FAULTS 8
static LnxLastFault last_faults[LNX_LAST_FAULTS];

static int64_t* reg_ptr(AA64Registers* r, int n);

static void note_fault(AuProcess* proc, uint64_t tid, int sig, int code, uint64_t pc, uint64_t lr, uint64_t addr,
					   AA64Registers* regs) {
	LnxLastFault* slot = &last_faults[proc->proc_id % LNX_LAST_FAULTS];
	for (int i = 0; i < 31; i++)
		slot->x[i] = (uint64_t)*reg_ptr(regs, i);
	slot->sp = (uint64_t)regs->EL0SP;
	{
		AA64Thread* ct = AuGetCurrentThread();
		memset(slot->name, 0, sizeof(slot->name));
		if (ct)
			memcpy(slot->name, ct->name, 8);
	}
	memset(slot->at_sp, 0, sizeof(slot->at_sp));
	if (slot->sp && (slot->sp & 7) == 0 && slot->sp < 0x0000800000000000ULL)
		memcpy(slot->at_sp, (void*)slot->sp, sizeof(slot->at_sp)); /* the stack is present: the thread runs on it */
	slot->pid = proc->proc_id;
	slot->sig = sig;
	slot->code = code;
	slot->tid = tid;
	slot->pc = pc;
	slot->lr = lr;
	slot->addr = addr;
}

void AuLinuxSignalReportLastFault(AuProcess* proc) {
	if (!proc)
		return;
	LnxLastFault* f = &last_faults[proc->proc_id % LNX_LAST_FAULTS];
	if (f->pid != proc->proc_id) {
		UARTDebugOut("[linux]: %s: crash handler running, no fault recorded (abort?)\r\n", proc->name);
		return;
	}
	char lib[48], lib2[48];
	uint64_t o1 = 0, o2 = 0;
	if (!AuLinuxAddrName(proc, f->pc, lib, sizeof(lib), &o1))
		strcpy(lib, "?");
	if (!AuLinuxAddrName(proc, f->lr, lib2, sizeof(lib2), &o2))
		strcpy(lib2, "?");
	UARTDebugOut("[linux]: %s: crash handler running; last fault: signal %d code %d tid %d pc %x (%s+%x) lr %x "
				 "(%s+%x) addr %x\r\n",
				 proc->name, f->sig, f->code, (int)f->tid, f->pc, lib, o1, f->lr, lib2, o2, f->addr);
	for (int i = 0; i < 31; i += 4)
		UARTDebugOut("[linux]:   x%d %x x%d %x x%d %x x%d %x\r\n", i, f->x[i], i + 1, i + 1 < 31 ? f->x[i + 1] : 0, i + 2,
					 i + 2 < 31 ? f->x[i + 2] : 0, i + 3, i + 3 < 31 ? f->x[i + 3] : 0);
	UARTDebugOut("[linux]:   thread '%s', stack at sp %x:\r\n", f->name, f->sp);
	for (int i = 0; i < 40; i += 4)
		UARTDebugOut("[linux]:   +%x: %x %x %x %x\r\n", i * 8, f->at_sp[i], f->at_sp[i + 1], f->at_sp[i + 2],
					 f->at_sp[i + 3]);
}

bool AuLinuxSignalFault(AA64Registers* regs, int sig, int code, uint64_t addr) {
	AA64Thread* thr = AuGetCurrentThread();
	AuProcess* proc = thr ? (AuProcess*)thr->procSlot : NULL;
	if (!proc || !(proc->type_flags & PROCESS_TYPE_LINUX) || !regs)
		return false;
	LnxSig* s = sig_of(proc, true);
	LnxSigThread* t = s ? thr_of(s, thr->thread_id, true) : NULL;
	if (!t)
		return false;
	note_fault(proc, thr->thread_id, sig, code, (uint64_t)regs->elr, (uint64_t)regs->x30, addr, regs);
	/* a handled fault of the usual kind (ART's null and suspend checks
	 * read address 0) is the guest's business; the rest is worth a line */
	char lib[48];
	uint64_t off = 0;
	bool named = AuLinuxAddrName(proc, regs->elr, lib, sizeof(lib), &off);
	size_t ln = named ? strlen(lib) : 0;
	bool compiled = (ln > 4 && !strcmp(lib + ln - 4, ".oat")) || (ln > 5 && !strcmp(lib + ln - 5, ".odex"));
	bool art_check = addr < 4096 && s->act[sig].handler > 1 && compiled;
	if (!art_check) {
		if (named)
			UARTDebugOut("[linux]: %s: signal %d code %d at pc %x (%s+%x) addr %x \r\n", proc->name, sig, code,
						 regs->elr, lib, off, addr);
		else
			UARTDebugOut("[linux]: %s: signal %d code %d at pc %x addr %x \r\n", proc->name, sig, code,
						 regs->elr, addr);
	}
	if ((t->blocked & SIG_BIT(sig)) || s->act[sig].handler == 1)
		s->act[sig].handler = 0;
	t->blocked &= ~SIG_BIT(sig);
	/* only this one may be taken now: the faulting instruction must not
	 * run again before its handler */
	uint64_t keep = t->pending;
	t->pending = SIG_BIT(sig);
	t->pending_code[sig] = code;
	t->pending_pid[sig] = 0;
	t->pending_addr[sig] = addr;
	deliver_exc(proc, regs);
	t = thr_of(s, thr->thread_id, false);
	if (t)
		t->pending |= keep & ~SIG_BIT(sig);
	return true;
}

bool AuLinuxSignalResume(AA64Thread* thr, AA64Registers* frame) {
	if (!thr || !frame || (thr->spsr_el1 & 0xF) != 0)
		return false;
	AuProcess* proc = (AuProcess*)thr->procSlot;
	if (!proc || !(proc->type_flags & PROCESS_TYPE_LINUX) || (proc->state & PROCESS_STATE_DIED))
		return false;
	LnxSig* s = (LnxSig*)proc->linux_sig;
	if (!s)
		return false;
	/* a cheap look first: almost every resume finds nothing */
	LnxSigThread* t = thr_of(s, thr->thread_id, false);
	if (!t || !(t->pending & ~(t->blocked & ~(SIG_BIT(LNX_SIGKILL) | SIG_BIT(LNX_SIGSTOP)))))
		return false;
	if (!AuBKLTryLock())
		return false; /* the next resume tries again */
	/* the resume takes pc and pstate from the thread, not the frame */
	frame->elr = (int64_t)thr->elr_el1;
	frame->spsr = (int64_t)thr->spsr_el1;
	deliver(proc, frame, true, thr->fp_regs, thr->fpcr, thr->fpsr);
	thr->elr_el1 = (uint64_t)frame->elr;
	AuBKLUnlock();
	return true;
}

/* rt_sigreturn: back to what the frame at sp saved */
static int64_t sigreturn(AuProcess* proc, AA64Registers* regs) {
	LnxSig* s = sig_of(proc, false);
	AA64Thread* thr = AuGetCurrentThread();
	uint64_t frame = (uint64_t)regs->EL0SP;
	if (!s || !thr || (frame & 15)) {
		AuLinuxSetExitStatus(proc, 11);
		AuLinuxExitCurrent(proc, regs);
		return 0;
	}
	for (int i = 0; i < 31; i++)
		*reg_ptr(regs, i) = (int64_t)get64(frame + MC_REGS_OFF + 8 * i);
	regs->EL0SP = (int64_t)get64(frame + MC_SP_OFF);
	regs->elr = (int64_t)get64(frame + MC_PC_OFF);
	/* only the condition flags come back: EL0, interrupts enabled */
	regs->spsr = (int64_t)(get64(frame + MC_PSTATE_OFF) & 0xF0000000ULL);
	{
		uint64_t rec = frame + MC_RESERVED_OFF;
		uint32_t hdr[4];
		memcpy(hdr, (void*)rec, sizeof(hdr));
		if (hdr[0] == FPSIMD_MAGIC && hdr[1] == FPSIMD_BYTES) {
			uint8_t* fp = FP_FRAME(regs);
			uint64_t fpsr = hdr[2], fpcr = hdr[3];
			memcpy(fp, (void*)(rec + 16), 512);
			memcpy(fp + 512, &fpcr, 8);
			memcpy(fp + 520, &fpsr, 8);
		}
	}
	LnxSigThread* t = thr_of(s, thr->thread_id, true);
	if (t)
		t->blocked = get64(frame + UC_SIGMASK_OFF) & ~(SIG_BIT(LNX_SIGKILL) | SIG_BIT(LNX_SIGSTOP));
	return regs->x0; /* the syscall return keeps x0 as restored */
}

int64_t AuLinuxSignalSyscall(AuProcess* proc, uint64_t nr, uint64_t a0, uint64_t a1, uint64_t a2,
							 uint64_t a3, AA64Registers* regs, bool* handled) {
	*handled = true;
	AA64Thread* thr = AuGetCurrentThread();
	if (!proc || !thr)
		return -LNX_EFAULT;
	switch (nr) {
	case 132: { /* sigaltstack(ss, old) */
		LnxSig* s = sig_of(proc, true);
		LnxSigThread* t = s ? thr_of(s, thr->thread_id, true) : NULL;
		if (!t)
			return -LNX_ENOMEM;
		if (a1) {
			uint32_t f = t->alt_size ? 0 : LNX_SS_DISABLE;
			put64(a1, t->alt_sp);
			memcpy((void*)(a1 + 8), &f, 4);
			memset((void*)(a1 + 12), 0, 4);
			put64(a1 + 16, t->alt_size);
		}
		if (a0) {
			uint32_t f;
			memcpy(&f, (void*)(a0 + 8), 4);
			if (f & LNX_SS_DISABLE) {
				t->alt_sp = t->alt_size = 0;
			} else {
				t->alt_sp = get64(a0);
				t->alt_size = get64(a0 + 16);
			}
			t->alt_flags = f;
		}
		return 0;
	}
	case 134: { /* rt_sigaction(sig, act, old, sigsetsize) */
		int sig = (int)a0;
		if (sig < 1 || sig > NSIG_LNX || (a3 && a3 != 8))
			return -LNX_EINVAL;
		LnxSig* s = sig_of(proc, true);
		if (!s)
			return -LNX_ENOMEM;
		if (a2) {
			LnxAction* o = &s->act[sig];
			put64(a2, o->handler);
			put64(a2 + 8, o->flags);
			put64(a2 + 16, o->restorer);
			put64(a2 + 24, o->mask);
		}
		if (a1) {
			if (sig == LNX_SIGKILL || sig == LNX_SIGSTOP)
				return -LNX_EINVAL;
			LnxAction* n = &s->act[sig];
			n->handler = get64(a1);
			n->flags = get64(a1 + 8);
			n->restorer = get64(a1 + 16);
			n->mask = get64(a1 + 24);
		}
		return 0;
	}
	case 135: { /* rt_sigprocmask(how, set, old, sigsetsize) */
		LnxSig* s = sig_of(proc, true);
		LnxSigThread* t = s ? thr_of(s, thr->thread_id, true) : NULL;
		if (!t)
			return -LNX_ENOMEM;
		if (a2)
			put64(a2, t->blocked);
		if (a1) {
			uint64_t set = get64(a1);
			if (a0 == 0)
				t->blocked |= set;
			else if (a0 == 1)
				t->blocked &= ~set;
			else if (a0 == 2)
				t->blocked = set;
			else
				return -LNX_EINVAL;
			t->blocked &= ~(SIG_BIT(LNX_SIGKILL) | SIG_BIT(LNX_SIGSTOP));
		}
		return 0;
	}
	case 136: { /* rt_sigpending(set, size) */
		LnxSig* s = sig_of(proc, false);
		LnxSigThread* t = s ? thr_of(s, thr->thread_id, false) : NULL;
		if (a0)
			put64(a0, t ? t->pending : 0);
		return 0;
	}
	case 139: /* rt_sigreturn */
		return sigreturn(proc, regs);
	case 137: { /* rt_sigtimedwait(set, info, timeout, sigsetsize): sigwait */
		LnxSig* s = sig_of(proc, true);
		LnxSigThread* t = s ? thr_of(s, thr->thread_id, true) : NULL;
		if (!t || !a0)
			return -LNX_EINVAL;
		uint64_t set = get64(a0);
		uint64_t ready = t->pending & set;
		if (ready) {
			int sig = 1;
			while (!(ready & SIG_BIT(sig)))
				sig++;
			t->pending &= ~SIG_BIT(sig);
			if (a1) {
				memset((void*)a1, 0, 128);
				int32_t si[6] = {sig, 0, t->pending_code[sig], 0, t->pending_pid[sig], 0};
				memcpy((void*)a1, si, sizeof(si));
			}
			AuLinuxWaitDone();
			return sig;
		}
		/* nothing yet: wait (the timeout, when given, bounds it) */
		int64_t ms = -1;
		if (a2) {
			int64_t ts[2];
			memcpy(ts, (void*)a2, 16);
			ms = ts[0] * 1000 + ts[1] / 1000000;
		}
		if (AuLinuxWaitExpired(137, ms))
			return -LNX_EAGAIN;
		return AuLinuxWaitRestart(a0, 20);
	}
	case 129: { /* kill(pid, sig): this process, or another Linux one */
		int pid = (int)a0;
		AuProcess* target = (pid <= 0 || pid == proc->proc_id) ? proc : AuProcessFindPID(pid);
		if (!target || !(target->type_flags & PROCESS_TYPE_LINUX) || !target->main_thread)
			return -LNX_ESRCH;
		uint64_t tid = target == proc ? thr->thread_id : target->main_thread->thread_id;
		return send(target, tid, (int)a1, LNX_SI_USER, proc->proc_id);
	}
	case 240: /* rt_tgsigqueueinfo(tgid, tid, sig, info): bionic's abort() */
	case 130: /* tkill(tid, sig) */
	case 131: { /* tgkill(tgid, tid, sig): guest tids (Hal/linux_proc.h) */
		{
			/* a process raising a fatal signal on itself (abort, a crash
			 * handler re-raising): where from */
			int fsig = (int)(nr == 130 ? a1 : a2);
			if ((fsig == 6 || fsig == 9 || fsig == 11 || fsig == 7) && regs &&
				(nr == 130 || (int)a0 == proc->proc_id)) {
				char lib[48], lib2[48];
				uint64_t o1 = 0, o2 = 0;
				if (!AuLinuxAddrName(proc, (uint64_t)regs->elr, lib, sizeof(lib), &o1))
					strcpy(lib, "?");
				if (!AuLinuxAddrName(proc, (uint64_t)regs->x30, lib2, sizeof(lib2), &o2))
					strcpy(lib2, "?");
				UARTDebugOut("[linux]: %s raises signal %d (pc %s+%x lr %s+%x)\r\n", proc->name, fsig, lib, o1, lib2,
							 o2);
			}
		}
		AuProcess* target = proc;
		if ((nr == 131 || nr == 240) && (int)a0 != proc->proc_id)
			target = AuProcessFindPID((int)a0);
		if (!target || !(target->type_flags & PROCESS_TYPE_LINUX))
			return -LNX_ESRCH;
		AA64Thread* t = AuLinuxThreadByTid(target, nr == 130 ? a0 : a1);
		if (!t)
			return -LNX_ESRCH;
		int sig = (int)(nr == 130 ? a1 : a2);
		return send(target, t->thread_id, sig, LNX_SI_TKILL, proc->proc_id);
	}
	}
	*handled = false;
	return -LNX_ENOSYS;
}
