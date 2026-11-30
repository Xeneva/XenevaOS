/**
* BSD 2-Clause License
*
* Copyright (c) 2026, Manas Kamal Choudhury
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
 * ctrlworker.cpp -- one background thread for calls that block for
 * seconds (Bluetooth inquiry, pairing). The window thread hands it one job
 * at a time and keeps drawing; the page polls ControlWorkerBusy and reads
 * the job's result once it is done.
 */

#include "ctrl.h"
#include <sys/_keproc.h>

static ControlJobFn ctrlJobFn;
static void* ctrlJobArg;
static int ctrlJobBusy;
static bool ctrlWorkerRunning;

/**
 * @brief ControlWorkerThread -- runs submitted jobs one after another
 */
static void ControlWorkerThread() {
	while (1) {
		ControlJobFn fn = __atomic_load_n(&ctrlJobFn, __ATOMIC_ACQUIRE);
		if (!fn) {
			_KeProcessSleep(30);
			continue;
		}
		fn(ctrlJobArg);
		__atomic_store_n(&ctrlJobFn, (ControlJobFn)0, __ATOMIC_RELEASE);
		__atomic_store_n(&ctrlJobBusy, 0, __ATOMIC_RELEASE);
	}
}

/**
 * @brief ControlWorkerStart -- create the background thread
 */
bool ControlWorkerStart() {
	if (ctrlWorkerRunning)
		return true;
	if (_KeCreateThread(ControlWorkerThread, (char*)"ctrl-worker") < 0)
		return false;
	ctrlWorkerRunning = true;
	return true;
}

/**
 * @brief ControlWorkerSubmit -- queue a job
 * @return false while another job is still running
 */
bool ControlWorkerSubmit(ControlJobFn fn, void* arg) {
	if (!ctrlWorkerRunning && !ControlWorkerStart())
		return false;
	if (__atomic_load_n(&ctrlJobBusy, __ATOMIC_ACQUIRE))
		return false;
	__atomic_store_n(&ctrlJobBusy, 1, __ATOMIC_RELEASE);
	ctrlJobArg = arg;
	__atomic_store_n(&ctrlJobFn, fn, __ATOMIC_RELEASE);
	return true;
}

/**
 * @brief ControlWorkerBusy -- whether a job is queued or running
 */
bool ControlWorkerBusy() {
	return __atomic_load_n(&ctrlJobBusy, __ATOMIC_ACQUIRE) != 0;
}
