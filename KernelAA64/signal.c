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

#include <signal.h>
#include <Drivers/uart.h>
#include <Hal/sched.h>
#include <Mm/vmmngr.h>
#include <Mm/pmmngr.h>
#include <string.h>
#if defined(__GNUC__) || defined(__clang__)
#ifndef __cplusplus
#include <stdbool.h>
#include <Hal/lowlevel.h>
#endif
#endif

#ifdef ARCH_X64
/* x86_64 signal frames, Hal/x86_64/x86_64_signal.c */
extern void x64_signal_return();
extern bool X64SignalSetupFrame(AuThread* t, int signo);
#define SIGNAL_TRAMPOLINE_CODE x64_signal_return
#else
extern void aa64_signal_return();
#define SIGNAL_TRAMPOLINE_CODE aa64_signal_return
#endif
/**
 * @brief AuAllocSignal -- allocate a signal for destination
 * thread
 * @param thr -- destination thread
 * @param signum -- signal number
 */
int AuAllocSignal(AuThread* thr, int signum) {
	if (!thr)
		return 1;

	if (signum <= 0)
		return 1;

	if (signum > SIGTTOU)
		return 1;

	/* check if all tokens are sold out !!*/

	/** let's go with standard posix signal **/
	/* the target may be taking a signal on another core right now */
	__atomic_fetch_or(&thr->sig_pending, (1UL << signum), __ATOMIC_RELEASE);

	AuThreadMakeReady(thr);
	return 0;
}

static inline int ctzl(uint64_t x) {
	if (x == 0)
		return 64;
	int n = 0;
	while (!(x & 1UL)) {
		x >>= 1;
		n++;
	}
	return n;
}
/**
 * @brief AuSignalDispatch -- dispatch a signal
 * @param thr -- pointer to thread
 */
int AuSignalDispatch(AuThread* thr) {
	/* atomic against AuAllocSignal posting on another core */
	int result = 0;
	uint64_t deliverable = __atomic_load_n(&thr->sig_pending, __ATOMIC_ACQUIRE);
	if (deliverable) {
		int signo = ctzl(deliverable);
		__atomic_fetch_and(&thr->sig_pending, ~(1UL << signo), __ATOMIC_ACQ_REL);
		result = signo;
	}
	//UARTDebugOut("SignalDispatch sig number : %d \r\n", result);
	return result;
}

/**
 * @brief AuSignalDeliver -- deliver the current thread's
 * signal
 * @param current_thread -- pointer to thread
 */
bool AuSignalDeliver(AuThread* current_thread) {
	int signo;
	while ((signo = AuSignalDispatch(current_thread)) != 0) {
		if (signo <= 0 || signo >= 32 || !current_thread->sigs[signo])
			continue;
#ifdef ARCH_X64
		if (!X64SignalSetupFrame(current_thread, signo))
			continue;
#else
		AuRegisters* regs_ = (AuRegisters*)current_thread->sp;
		memcpy(&current_thread->signal.regs, regs_, sizeof(AuRegisters));
		current_thread->signal.elr_el1 = current_thread->elr_el1;
		regs_->x0 = signo;
		current_thread->elr_el1 = (uint64_t)current_thread->sigs[signo];
		regs_->x30 = current_thread->signal.sigret_address;
#endif
		return true;
	}
	return false;
}

/**
 * @brief AuSignalInitializeTrampoline -- installs 
 * return trampoline code to threads sig return address
 * @param t -- pointer to thread struct
 */
void AuSignalInitializeTrampoline(AuThread* t) {
	/* threads of one process share the table: map the trampoline once */
	t->signal.sigret_address = 0xD0000000;
	if (AuGetPhysicalAddressEx((uint64_t*)t->pml, 0xD0000000))
		return;
	uint64_t* phys = (uint64_t*)P2V((uint64_t)AuPmmngrAllocPage(AURORA_PAGE_NORMAL));
	memcpy(phys, &SIGNAL_TRAMPOLINE_CODE, PAGE_SIZE);
	AA64SyncICacheRange(phys, PAGE_SIZE);
	AuMapPageEx((uint64_t*)t->pml,
				V2P((uint64_t)phys),
				0xD0000000,
				PTE_USER_EXECUTABLE | PTE_NORMAL_MEM | PTE_AP_RW_USER);
	t->signal.sigret_address = 0xD0000000;
}
