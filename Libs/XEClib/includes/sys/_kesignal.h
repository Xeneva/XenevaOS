/**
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

#ifndef __KE_SIGNAL_H__
#define __KE_SIGNAL_H__

/** in arch64 decided to go with minimal number of calls */
#define SIGHUP	1  /* Terminal closed or hangup*/
#define SIGINT	2  /* Interrupt (CTRL+C) */
#define SIGQUIT 3  /* Quit (CTRL+), generate core dump */
#define SIGILL	4  /* Illegal instruction*/
#define SIGTRAP 5  /* Breakpoint or trace trap */
#define SIGABRT 6  /* Abort a process */
#define SIGBUS	7  /* Bus error */
#define SIGFPE	8  /* Floating-point exception */
#define SIGKILL 9  /* Forcefully terminate */
#define SIGUSR1 10 /* User-defined signal 1*/
#define SIGSEGV 11 /* Invalid memory access (segmentation fault) */
#define SIGUSR2 12 /* user-defined signal 2*/
#define SIGPIPE 13 /* Write to a broken pipe */
#define SIGALRM 14 /* Alarm timer expired */
#define SIGTERM 15 /* Graceful termination request */
#define SIGCHLD 17 /*Child process stopped or exited */
#define SIGCONT 18 /* Continue a stopped process */
#define SIGSTOP 19 /* Stop process */
#define SIGTSTP 20 /* Terminal stop */
#define SIGTTIN 21 /* Background process attempted terminal input */
#define SIGTTOU 22 /* Background process attempted terminal output */


#define NUMSIGNALS 23

#define NSIG NUMSIGNALS

typedef void (*XESigHandler)(int signum);

#endif