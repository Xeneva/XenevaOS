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
 * Generated /proc and /sys files for Linux guests. The text is made when
 * the file is opened (as Linux's seq files are read: a snapshot) and kept
 * with the descriptor; reads, pread and lseek walk it.
 *
 * /proc/<pid>/maps is the process's areas (Hal/linux_mm.c: every mmap,
 * PROT_NONE reservations included) and, around them, what its page tables
 * map that no area records: the program and interpreter images, the stack
 * ("[stack]"), the brk heap, the trampoline page. bionic finds the main
 * thread's stack through it and stat's startstack (pthread_getattr_np).
 */

#include <aurora.h>
#include <_null.h>
#include <string.h>
#include <process.h>
#include <loader.h>
#include <timer.h>
#include <Drivers/uart.h>
#include <Serv/sysserv.h>
#include <Mm/kmalloc.h>
#include <Mm/pmmngr.h>
#include <Mm/vmmngr.h>
#include <Fs/vfs.h>
#include <Cap/capability.h>
#include <Hal/AA64/sched.h>
#include <Hal/AA64/aa64smp.h>
#include <Hal/linux_mm.h>
#include <Hal/linux_procfs.h>
#include <Ipc/binder.h>
#include <Hal/linux_shm.h>
#include <Hal/linux_props.h>

#define LNX_ENOENT 2
#define LNX_EBADF  9
#define LNX_ENOMEM 12
#define LNX_EMFILE 24

#define GEN_NAME "lnxgen"
#define PHYS_MASK 0x0000FFFFFFFFF000ULL

typedef struct {
	char* data;
	size_t len;
} LnxGen;

/* ---- a growing text buffer ---- */

typedef struct {
	char* p;
	size_t n, cap;
	bool bad;
} Buf;

static void b_put(Buf* b, const char* s, size_t n) {
	if (b->bad)
		return;
	if (b->n + n + 1 > b->cap) {
		size_t cap = b->cap ? b->cap * 2 : 1024;
		while (cap < b->n + n + 1)
			cap *= 2;
		char* q = (char*)kmalloc(cap);
		if (!q) {
			b->bad = true;
			return;
		}
		if (b->p) {
			memcpy(q, b->p, b->n);
			kfree(b->p);
		}
		b->p = q;
		b->cap = cap;
	}
	memcpy(b->p + b->n, s, n);
	b->n += n;
	b->p[b->n] = 0;
}

static void b_str(Buf* b, const char* s) {
	b_put(b, s, strlen(s));
}

static void b_chr(Buf* b, char c) {
	b_put(b, &c, 1);
}

/* unsigned decimal, right aligned in width */
static void b_udec(Buf* b, uint64_t v, int width) {
	char t[24];
	int n = 0;
	do {
		t[n++] = (char)('0' + v % 10);
		v /= 10;
	} while (v);
	while (width-- > n)
		b_chr(b, ' ');
	while (n)
		b_chr(b, t[--n]);
}

static void b_dec(Buf* b, int64_t v) {
	if (v < 0) {
		b_chr(b, '-');
		v = -v;
	}
	b_udec(b, (uint64_t)v, 0);
}

/* lower case hex, zero padded to width */
static void b_hex(Buf* b, uint64_t v, int width) {
	char t[17];
	int n = 0;
	do {
		t[n++] = "0123456789abcdef"[v & 15];
		v >>= 4;
	} while (v);
	while (width-- > n)
		b_chr(b, '0');
	while (n)
		b_chr(b, t[--n]);
}

/* ---- /proc/<pid>/maps ---- */

typedef struct {
	uint64_t s, e;
	int prot;
	bool named_stack;
} Range;

typedef struct {
	Range* r;
	int n, cap;
} Ranges;

static void r_add(Ranges* rs, uint64_t s, uint64_t e, int prot) {
	if (s >= e)
		return;
	if (rs->n && rs->r[rs->n - 1].e == s && rs->r[rs->n - 1].prot == prot) {
		rs->r[rs->n - 1].e = e;
		return;
	}
	if (rs->n == rs->cap) {
		int cap = rs->cap ? rs->cap * 2 : 64;
		Range* q = (Range*)kmalloc(sizeof(Range) * (size_t)cap);
		if (!q)
			return;
		if (rs->r) {
			memcpy(q, rs->r, sizeof(Range) * (size_t)rs->n);
			kfree(rs->r);
		}
		rs->r = q;
		rs->cap = cap;
	}
	rs->r[rs->n].s = s;
	rs->r[rs->n].e = e;
	rs->r[rs->n].prot = prot;
	rs->r[rs->n].named_stack = false;
	rs->n++;
}

/* PROT_* bits of an EL0 page */
static int pte_prot(uint64_t pte) {
	uint32_t ap = (uint32_t)(pte >> 6) & 3;
	int prot = 0;
	if (ap == 1 || ap == 3)
		prot |= 1;
	if (ap == 1)
		prot |= 2;
	if (prot && !(pte & (1ULL << 54)))
		prot |= 4;
	return prot;
}

/* the present user pages of root, as runs of one protection */
static void walk_present(uint64_t* root, Ranges* out) {
	for (uint64_t i0 = 0; i0 < 256; i0++) {
		uint64_t d0 = root[i0];
		if ((d0 & 3) != 3)
			continue;
		uint64_t* l1 = (uint64_t*)P2V(d0 & PHYS_MASK);
		for (uint64_t i1 = 0; i1 < 512; i1++) {
			uint64_t d1 = l1[i1];
			if ((d1 & 3) != 3)
				continue;
			uint64_t* l2 = (uint64_t*)P2V(d1 & PHYS_MASK);
			for (uint64_t i2 = 0; i2 < 512; i2++) {
				uint64_t d2 = l2[i2];
				if ((d2 & 3) != 3)
					continue;
				uint64_t* l3 = (uint64_t*)P2V(d2 & PHYS_MASK);
				for (uint64_t i3 = 0; i3 < 512; i3++) {
					uint64_t pte = l3[i3];
					if ((pte & 3) != 3)
						continue;
					uint64_t va = (i0 << 39) | (i1 << 30) | (i2 << 21) | (i3 << 12);
					r_add(out, va, va + PAGE_SIZE, pte_prot(pte));
				}
			}
		}
	}
}

static void maps_line(Buf* b, Range* r, const char* name) {
	b_hex(b, r->s, 8);
	b_chr(b, '-');
	b_hex(b, r->e, 8);
	b_chr(b, ' ');
	b_chr(b, (r->prot & 1) ? 'r' : '-');
	b_chr(b, (r->prot & 2) ? 'w' : '-');
	b_chr(b, (r->prot & 4) ? 'x' : '-');
	b_str(b, "p 00000000 00:00 0");
	if (name) {
		b_str(b, "                          ");
		b_str(b, name);
	}
	b_chr(b, '\n');
}

static void gen_maps(AuProcess* p, Buf* b) {
	Ranges walk = {0}, areas = {0}, out = {0};
	walk_present(p->cr3, &walk);
	/* the areas as they are: one line each, never merged */
	uint64_t s, e;
	int prot, kind, na = 0;
	while (AuLinuxMmArea(p, na, &s, &e, &prot, &kind))
		na++;
	if (na) {
		areas.r = (Range*)kmalloc(sizeof(Range) * (size_t)na);
		for (int i = 0; areas.r && i < na && AuLinuxMmArea(p, i, &s, &e, &prot, &kind); i++) {
			areas.r[i].s = s;
			areas.r[i].e = e;
			areas.r[i].prot = prot & 7;
			areas.r[i].named_stack = false;
			areas.n = areas.cap = i + 1;
		}
	}
	/* the walk's runs minus the areas, then both in address order */
	Ranges rest = {0};
	int a = 0;
	for (int i = 0; i < walk.n; i++) {
		uint64_t cur = walk.r[i].s, end = walk.r[i].e;
		while (a < areas.n && areas.r[a].e <= cur)
			a++;
		for (int k = a; k < areas.n && areas.r[k].s < end; k++) {
			if (areas.r[k].s > cur)
				r_add(&rest, cur, areas.r[k].s, walk.r[i].prot);
			if (areas.r[k].e > cur)
				cur = areas.r[k].e;
		}
		if (cur < end)
			r_add(&rest, cur, end, walk.r[i].prot);
	}
	int i = 0, k = 0;
	while (i < rest.n || k < areas.n) {
		bool take_rest = k >= areas.n || (i < rest.n && rest.r[i].s < areas.r[k].s);
		Range* r = take_rest ? &rest.r[i++] : &areas.r[k++];
		r_add(&out, r->s, r->e, r->prot);
	}
	uint64_t stack_top = p->_main_stack_;
	for (int j = 0; j < out.n; j++) {
		bool stack = stack_top && out.r[j].s < stack_top && stack_top <= out.r[j].e;
		maps_line(b, &out.r[j], stack ? "[stack]" : NULL);
	}
	if (walk.r)
		kfree(walk.r);
	if (areas.r)
		kfree(areas.r);
	if (rest.r)
		kfree(rest.r);
	if (out.r)
		kfree(out.r);
}

/* ---- per process files ---- */

static int live_threads(AuProcess* p) {
	int n = p->main_thread ? 1 : 0;
	for (int i = 0; i < p->num_thread; i++)
		if (p->threads[i] && p->threads[i] != p->main_thread &&
			p->threads[i]->state != THREAD_STATE_KILLABLE)
			n++;
	return n;
}

static uint64_t start_stack(AuProcess* p) {
	if (p->main_thread && p->main_thread->uentry && p->main_thread->uentry->rsp)
		return p->main_thread->uentry->rsp;
	return p->_main_stack_ ? p->_main_stack_ - 16 : 0;
}

static void gen_stat(AuProcess* p, Buf* b) {
	b_dec(b, p->proc_id);
	b_str(b, " (");
	b_str(b, p->name);
	b_str(b, ") R ");
	b_dec(b, p->linux_ppid ? p->linux_ppid : 1);
	b_chr(b, ' ');
	b_dec(b, p->proc_id); /* pgrp */
	b_chr(b, ' ');
	b_dec(b, p->proc_id); /* session */
	b_str(b, " 0 -1 4194560 0 0 0 0 "); /* tty, tpgid, flags, faults */
	uint64_t ticks = p->total_runtime_us / 10000; /* clock ticks of 10 ms */
	b_udec(b, ticks, 0);
	b_str(b, " 0 0 0 20 0 "); /* stime, cutime, cstime, priority, nice */
	b_dec(b, live_threads(p));
	b_str(b, " 0 0 0 0 18446744073709551615 "); /* itreal, starttime, vsize, rss, rsslim */
	b_str(b, "4194304 4194304 "); /* startcode, endcode */
	b_udec(b, start_stack(p), 0);
	/* kstkesp .. exit_code (fields 29..52), exit_signal SIGCHLD */
	for (int f = 29; f <= 52; f++) {
		b_chr(b, ' ');
		b_dec(b, f == 38 ? 17 : 0);
	}
	b_chr(b, '\n');
}

static void gen_status(AuProcess* p, Buf* b) {
	b_str(b, "Name:\t");
	b_str(b, p->name);
	b_str(b, "\nUmask:\t0022\nState:\tR (running)\nTgid:\t");
	b_dec(b, p->proc_id);
	b_str(b, "\nNgid:\t0\nPid:\t");
	b_dec(b, p->proc_id);
	b_str(b, "\nPPid:\t");
	b_dec(b, p->linux_ppid ? p->linux_ppid : 1);
	b_str(b, "\nTracerPid:\t0\nUid:\t");
	for (int i = 0; i < 4; i++) {
		b_dec(b, (int64_t)p->creds.uid);
		b_chr(b, i < 3 ? '\t' : '\n');
	}
	b_str(b, "Gid:\t");
	for (int i = 0; i < 4; i++) {
		b_dec(b, (int64_t)p->creds.gid);
		b_chr(b, i < 3 ? '\t' : '\n');
	}
	b_str(b, "FDSize:\t");
	b_dec(b, FILE_DESC_PER_PROCESS);
	b_str(b, "\nGroups:\t\nThreads:\t");
	b_dec(b, live_threads(p));
	b_str(b, "\nSigQ:\t0/0\nSigPnd:\t0000000000000000\nShdPnd:\t0000000000000000\n"
			 "SigBlk:\t0000000000000000\nSigIgn:\t0000000000000000\nSigCgt:\t0000000000000000\n"
			 "CapInh:\t0000000000000000\nCapPrm:\t0000000000000000\nCapEff:\t0000000000000000\n"
			 "Seccomp:\t0\nCpus_allowed_list:\t0");
	uint32_t ncpu = AA64SMPGetCPUCount();
	if (ncpu > 1) {
		b_chr(b, '-');
		b_dec(b, ncpu - 1);
	}
	b_chr(b, '\n');
}

/* guest memory of p through its tables (it need not be the active space) */
static bool read_guest(AuProcess* p, uint64_t va, void* dst, size_t len) {
	uint8_t* out = (uint8_t*)dst;
	while (len) {
		uint64_t* root = p->cr3;
		uint64_t d = root[(va >> 39) & 0x1FF];
		if ((d & 3) != 3)
			return false;
		uint64_t* t = (uint64_t*)P2V(d & PHYS_MASK);
		d = t[(va >> 30) & 0x1FF];
		if ((d & 3) != 3)
			return false;
		t = (uint64_t*)P2V(d & PHYS_MASK);
		d = t[(va >> 21) & 0x1FF];
		if ((d & 3) != 3)
			return false;
		t = (uint64_t*)P2V(d & PHYS_MASK);
		d = t[(va >> 12) & 0x1FF];
		if ((d & 3) != 3)
			return false;
		size_t off = va & (PAGE_SIZE - 1);
		size_t n = PAGE_SIZE - off < len ? PAGE_SIZE - off : len;
		memcpy(out, (uint8_t*)P2V(d & PHYS_MASK) + off, n);
		out += n;
		va += n;
		len -= n;
	}
	return true;
}

/* argv as the process has it: its strings, each NUL terminated */
static void gen_cmdline(AuProcess* p, Buf* b) {
	uint64_t s = p->linux_arg_start, e = p->linux_arg_end;
	if (s && e > s && e - s <= 64 * 1024) {
		char* tmp = (char*)kmalloc(e - s);
		if (tmp && read_guest(p, s, tmp, e - s)) {
			b_put(b, tmp, e - s);
			kfree(tmp);
			return;
		}
		if (tmp)
			kfree(tmp);
	}
	b_put(b, p->name, strlen(p->name) + 1);
}

/* ---- system files ---- */

static const char* hwcap_names[32] = {
	"fp",	  "asimd", "evtstrm", "aes",	"pmull", "sha1",  "sha2",	  "crc32",
	"atomics", "fphp",  "asimdhp", "cpuid",  "asimdrdm", "jscvt", "fcma",	  "lrcpc",
	"dcpop",   "sha3",  "sm3",	 "sm4",	"asimddp", "sha512", "sve",	  "asimdfhm",
	"dit",	  "uscat", "ilrcpc",  "flagm",  "ssbs",  "sb",	"paca",	  "pacg"};

static void gen_cpuinfo(Buf* b) {
	uint64_t midr;
	__asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
	uint64_t hw = AuLinuxHwcap();
	uint32_t n = AA64SMPGetCPUCount();
	for (uint32_t c = 0; c < n; c++) {
		b_str(b, "processor\t: ");
		b_dec(b, c);
		b_str(b, "\nBogoMIPS\t: 48.00\nFeatures\t:");
		for (int i = 0; i < 32; i++)
			if (hw & (1ULL << i)) {
				b_chr(b, ' ');
				b_str(b, hwcap_names[i]);
			}
		b_str(b, "\nCPU implementer\t: 0x");
		b_hex(b, (midr >> 24) & 0xFF, 2);
		b_str(b, "\nCPU architecture: 8\nCPU variant\t: 0x");
		b_hex(b, (midr >> 20) & 0xF, 1);
		b_str(b, "\nCPU part\t: 0x");
		b_hex(b, (midr >> 4) & 0xFFF, 3);
		b_str(b, "\nCPU revision\t: ");
		b_dec(b, (int64_t)(midr & 0xF));
		b_str(b, "\n\n");
	}
}

static void mem_line(Buf* b, const char* name, uint64_t kb) {
	b_str(b, name);
	b_udec(b, kb, (int)(24 - strlen(name)));
	b_str(b, " kB\n");
}

static void gen_meminfo(Buf* b) {
	AuPmmStats st;
	AuPmmngrGetStats(&st);
	uint64_t total = st.managed_pages * 4, free_kb = st.free_pages * 4;
	mem_line(b, "MemTotal:", total);
	mem_line(b, "MemFree:", free_kb);
	mem_line(b, "MemAvailable:", free_kb);
	mem_line(b, "Buffers:", 0);
	mem_line(b, "Cached:", 0);
	mem_line(b, "SwapCached:", 0);
	mem_line(b, "Active:", total - free_kb);
	mem_line(b, "Inactive:", 0);
	mem_line(b, "SwapTotal:", 0);
	mem_line(b, "SwapFree:", 0);
	mem_line(b, "Shmem:", 0);
}

static void gen_cpu_list(Buf* b) {
	uint32_t n = AA64SMPGetCPUCount();
	b_chr(b, '0');
	if (n > 1) {
		b_chr(b, '-');
		b_dec(b, n - 1);
	}
	b_chr(b, '\n');
}

/* ---- path to generator ---- */

typedef enum {
	GEN_NONE,
	GEN_DIR,
	GEN_MAPS,
	GEN_STAT,
	GEN_STATUS,
	GEN_CMDLINE,
	GEN_COMM,
	GEN_CPUINFO,
	GEN_MEMINFO,
	GEN_UPTIME,
	GEN_VERSION,
	GEN_CPULIST,
	GEN_ATTR,
	GEN_SE_ZERO, /* selinuxfs: enforce, deny_unknown, checkreqprot */
	GEN_SE_ONE,	 /* selinuxfs: mls */
	GEN_SE_VERS	 /* selinuxfs: policyvers */
} GenKind;

/* what path names; *target the process of a /proc/<pid> path */
static GenKind resolve(AuProcess* self, const char* path, AuProcess** target) {
	*target = self;
	if (!strcmp(path, "/proc") || !strcmp(path, "/proc/") || !strcmp(path, "/sys") ||
		!strcmp(path, "/sys/devices/system/cpu"))
		return GEN_DIR;
	if (!strcmp(path, "/proc/cpuinfo"))
		return GEN_CPUINFO;
	if (!strcmp(path, "/proc/meminfo"))
		return GEN_MEMINFO;
	if (!strcmp(path, "/proc/uptime"))
		return GEN_UPTIME;
	if (!strcmp(path, "/proc/version"))
		return GEN_VERSION;
	/*
	 * A permissive selinuxfs: Android's libselinux needs one mounted
	 * (servicemanager checks selinux_status_open), and with no class
	 * files and deny_unknown 0 every access check it makes passes, which
	 * is right while XenevaOS has no SELinux policy.
	 */
	if (!strcmp(path, "/sys/fs") || !strcmp(path, "/sys/fs/selinux"))
		return GEN_DIR;
	if (!strcmp(path, "/sys/fs/selinux/enforce") || !strcmp(path, "/sys/fs/selinux/deny_unknown") ||
		!strcmp(path, "/sys/fs/selinux/checkreqprot") || !strcmp(path, "/sys/fs/selinux/reject_unknown"))
		return GEN_SE_ZERO;
	if (!strcmp(path, "/sys/fs/selinux/mls"))
		return GEN_SE_ONE;
	if (!strcmp(path, "/sys/fs/selinux/policyvers"))
		return GEN_SE_VERS;
	if (!strcmp(path, "/sys/devices/system/cpu/online") ||
		!strcmp(path, "/sys/devices/system/cpu/possible") ||
		!strcmp(path, "/sys/devices/system/cpu/present"))
		return GEN_CPULIST;
	if (strncmp(path, "/proc/", 6) != 0)
		return GEN_NONE;
	const char* rest = path + 6;
	if (!strncmp(rest, "self", 4) && (rest[4] == '/' || rest[4] == 0)) {
		rest += 4;
	} else if (!strncmp(rest, "thread-self", 11) && (rest[11] == '/' || rest[11] == 0)) {
		rest += 11;
	} else if (*rest >= '0' && *rest <= '9') {
		int pid = 0;
		while (*rest >= '0' && *rest <= '9')
			pid = pid * 10 + (*rest++ - '0');
		if (*rest != '/' && *rest != 0)
			return GEN_NONE;
		AuProcess* p = AuProcessFindPID(pid);
		if (!p || !(p->type_flags & PROCESS_TYPE_LINUX))
			return GEN_NONE;
		*target = p;
	} else {
		return GEN_NONE;
	}
	if (*rest == 0 || !strcmp(rest, "/"))
		return GEN_DIR;
	rest++;
	if (!strcmp(rest, "maps"))
		return GEN_MAPS;
	if (!strcmp(rest, "stat"))
		return GEN_STAT;
	if (!strcmp(rest, "status"))
		return GEN_STATUS;
	if (!strcmp(rest, "cmdline"))
		return GEN_CMDLINE;
	if (!strcmp(rest, "comm"))
		return GEN_COMM;
	if (!strcmp(rest, "attr/current") || !strcmp(rest, "attr/prev"))
		return GEN_ATTR;
	return GEN_NONE;
}

/* /proc or /sys as a whole first component (not /system) */
static bool is_ours(const char* path) {
	return (!strncmp(path, "/proc", 5) && (path[5] == '/' || path[5] == 0)) ||
		   (!strncmp(path, "/sys", 4) && (path[4] == '/' || path[4] == 0));
}

static void generate(GenKind k, AuProcess* p, Buf* b) {
	switch (k) {
	case GEN_MAPS: gen_maps(p, b); break;
	case GEN_STAT: gen_stat(p, b); break;
	case GEN_STATUS: gen_status(p, b); break;
	case GEN_CMDLINE: gen_cmdline(p, b); break;
	case GEN_COMM:
		b_str(b, p->name);
		b_chr(b, '\n');
		break;
	case GEN_CPUINFO: gen_cpuinfo(b); break;
	case GEN_MEMINFO: gen_meminfo(b); break;
	case GEN_UPTIME: {
		uint64_t cs = AuGetCurrentUS() / 10000;
		b_udec(b, cs / 100, 0);
		b_chr(b, '.');
		b_udec(b, (cs % 100) / 10, 0);
		b_udec(b, cs % 10, 0);
		b_str(b, " 0.00\n");
		break;
	}
	case GEN_VERSION:
		b_str(b, "Linux version 6.1.0-xeneva (xeneva@aurora) (clang) #1 SMP PREEMPT\n");
		break;
	case GEN_CPULIST: gen_cpu_list(b); break;
	case GEN_SE_ZERO:
		b_str(b, "0");
		break;
	case GEN_SE_ONE:
		b_str(b, "1");
		break;
	case GEN_SE_VERS:
		b_str(b, "33");
		break;
	case GEN_ATTR:
		/* the SELinux context: one for everything, SELinux being off */
		b_put(b, "u:r:kernel:s0", 14);
		break;
	default: break;
	}
}

static const char* dev_kind(const char* path);

/* selinuxfs's status page: version 1, sequence 0, not enforcing, no
 * policy loaded, unknown permissions allowed */
static LnxShm* se_status;

static int64_t open_shm_ro(AuProcess* proc, LnxShm* s, const char* path) {
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* n = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	if (!n)
		return -LNX_ENOMEM;
	memset(n, 0, sizeof(AuVFSNode));
	strcpy(n->filename, "memfd");
	AuLinuxShmGet(s);
	n->device = s;
	n->size = (uint32_t)AuLinuxShmSize(s);
	proc->fds[fd] = n;
	AuLinuxFdPathSet(proc, fd, path);
	return fd;
}

int64_t AuLinuxProcOpen(AuProcess* proc, const char* path) {
	if (!path || !is_ours(path))
		return 1;
	if (!strcmp(path, "/sys/fs/selinux/status")) {
		if (!se_status) {
			se_status = AuLinuxShmCreate("selinux_status", PAGE_SIZE);
			if (!se_status)
				return -LNX_ENOMEM;
			uint32_t st[5] = {1, 0, 0, 0, 0};
			AuLinuxShmIO(se_status, 0, st, sizeof(st), true);
			*AuLinuxShmSeals(se_status) = 0x000Fu;
		}
		return open_shm_ro(proc, se_status, path);
	}
	AuProcess* target;
	GenKind k = resolve(proc, path, &target);
	if (k == GEN_NONE || k == GEN_DIR || !target)
		return -LNX_ENOENT;
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	Buf b = {0};
	generate(k, target, &b);
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	LnxGen* g = (LnxGen*)kmalloc(sizeof(LnxGen));
	if (b.bad || !node || !g) {
		if (b.p)
			kfree(b.p);
		if (node)
			kfree(node);
		if (g)
			kfree(g);
		return -LNX_ENOMEM;
	}
	memset(node, 0, sizeof(AuVFSNode));
	strcpy(node->filename, GEN_NAME);
	g->data = b.p;
	g->len = b.n;
	node->device = g;
	node->size = (uint32_t)b.n;
	node->pos = 0;
	proc->fds[fd] = node;
	return fd;
}

int AuLinuxProcStat(AuProcess* proc, const char* path, bool* is_dir) {
	if (path && (dev_kind(path) || !strcmp(path, "/dev/__properties__") ||
				 !strcmp(path, "/sys/fs/selinux/status") || !strcmp(path, "/dev/binder") ||
				 !strcmp(path, "/dev/hwbinder") || !strcmp(path, "/dev/vndbinder"))) {
		*is_dir = false;
		return 0;
	}
	/* the folders above Android's storage paths (linux_abi.c aliases
	 * /storage/emulated/0 and kin to "/"): there for path walks */
	if (path && (!strcmp(path, "/dev") || !strcmp(path, "/storage") || !strcmp(path, "/storage/emulated") ||
				 !strcmp(path, "/storage/self") || !strcmp(path, "/mnt"))) {
		*is_dir = true;
		return 0;
	}
	if (!path || !is_ours(path))
		return 1;
	AuProcess* target;
	GenKind k = resolve(proc, path, &target);
	if (k == GEN_NONE)
		return -LNX_ENOENT;
	*is_dir = k == GEN_DIR;
	return 0;
}

/* ---- /dev/null, /dev/zero, /dev/urandom, /dev/random ---- */

extern int hwrng_read_bytes(void* buf, unsigned int max);

static const char* dev_kind(const char* path) {
	if (!strcmp(path, "/dev/null"))
		return "devnull";
	if (!strcmp(path, "/dev/zero"))
		return "devzero";
	if (!strcmp(path, "/dev/urandom") || !strcmp(path, "/dev/random"))
		return "devrandom";
	if (!strcmp(path, "/dev/kmsg"))
		return "devkmsg";
	return NULL;
}

int64_t AuLinuxDevOpen(AuProcess* proc, const char* path) {
	if (path && !strcmp(path, "/dev/__properties__")) {
		/* the system property area: a sealed shared memory object */
		LnxShm* area = AuLinuxPropsArea();
		if (!area)
			return -LNX_ENOENT;
		int pfd = AuProcessGetFileDesc(proc);
		if (pfd < 0)
			return -LNX_EMFILE;
		AuVFSNode* pn = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
		if (!pn)
			return -LNX_ENOMEM;
		memset(pn, 0, sizeof(AuVFSNode));
		strcpy(pn->filename, "memfd");
		AuLinuxShmGet(area);
		pn->device = area;
		pn->size = (uint32_t)AuLinuxShmSize(area);
		proc->fds[pfd] = pn;
		AuLinuxFdPathSet(proc, pfd, path);
		return pfd;
	}
	const char* kind = path ? dev_kind(path) : NULL;
	if (!kind)
		return 1;
	int fd = AuProcessGetFileDesc(proc);
	if (fd < 0)
		return -LNX_EMFILE;
	AuVFSNode* node = (AuVFSNode*)kmalloc(sizeof(AuVFSNode));
	if (!node)
		return -LNX_ENOMEM;
	memset(node, 0, sizeof(AuVFSNode));
	strcpy(node->filename, kind);
	proc->fds[fd] = node;
	return fd;
}

bool AuLinuxDevIs(AuVFSNode* node) {
	return node && node->flags == 0 &&
		   (!strcmp(node->filename, "devnull") || !strcmp(node->filename, "devzero") ||
			!strcmp(node->filename, "devrandom") || !strcmp(node->filename, "devkmsg"));
}

/* read: nothing, zeros, random bytes; write: taken and dropped */
int64_t AuLinuxDevIO(AuVFSNode* node, void* buf, size_t len, bool write) {
	if (write && !strcmp(node->filename, "devkmsg")) {
		/* the kernel log: Android's KernelLogger (libbase) writes here */
		char tmp[128];
		const char* src = (const char*)buf;
		for (size_t off = 0; off < len;) {
			size_t n = len - off < sizeof(tmp) - 1 ? len - off : sizeof(tmp) - 1;
			memcpy(tmp, src + off, n);
			tmp[n] = 0;
			UARTDebugOut("%s", tmp);
			off += n;
		}
		if (len && src[len - 1] != '\n')
			UARTDebugOut("\r\n");
		return (int64_t)len;
	}
	if (write)
		return (int64_t)len;
	if (!strcmp(node->filename, "devnull") || !strcmp(node->filename, "devkmsg"))
		return 0;
	if (!strcmp(node->filename, "devzero")) {
		memset(buf, 0, len);
		return (int64_t)len;
	}
	uint8_t* b = (uint8_t*)buf;
	size_t done = 0;
	while (done < len) {
		unsigned int n = len - done > 256 ? 256 : (unsigned int)(len - done);
		int got = hwrng_read_bytes(b + done, n);
		if (got <= 0) {
			/* no hardware source: a generator seeded from the clock */
			static uint64_t x = 0x9E3779B97F4A7C15ULL;
			x ^= AuGetCurrentUS();
			for (unsigned int i = 0; i < n; i++) {
				x ^= x << 13;
				x ^= x >> 7;
				x ^= x << 17;
				b[done + i] = (uint8_t)x;
			}
			got = (int)n;
		}
		done += (size_t)got;
	}
	return (int64_t)len;
}

bool AuLinuxGenIs(AuVFSNode* node) {
	return node && node->flags == 0 && !strcmp(node->filename, GEN_NAME);
}

int64_t AuLinuxGenRead(AuVFSNode* node, void* buf, size_t len, int64_t off) {
	LnxGen* g = (LnxGen*)node->device;
	bool at_pos = off < 0;
	size_t o = at_pos ? node->pos : (size_t)off;
	if (!g || o >= g->len)
		return 0;
	size_t n = g->len - o < len ? g->len - o : len;
	memcpy(buf, g->data + o, n);
	if (at_pos)
		node->pos = (uint32_t)(o + n);
	return (int64_t)n;
}

bool AuLinuxSpecialIs(AuVFSNode* node) {
	return node && node->flags == 0 &&
		   (!strcmp(node->filename, GEN_NAME) || !strcmp(node->filename, "eventfd") ||
			!strcmp(node->filename, "epoll") || !strcmp(node->filename, "binder") ||
			!strcmp(node->filename, "memfd") || !strcmp(node->filename, "timerfd") ||
			!strcmp(node->filename, "unixsock") || !strcmp(node->filename, "datadir") ||
			AuLinuxDevIs(node));
}

extern void AuLinuxUnixRelease(void* sock);

int AuLinuxClose(AuProcess* proc, int fd) {
	if (!proc || fd < 0 || fd >= FILE_DESC_PER_PROCESS || !proc->fds[fd])
		return -LNX_EBADF;
	AuVFSNode* node = proc->fds[fd];
	AuLinuxFdPathSet(proc, fd, NULL);
	if (!AuLinuxSpecialIs(node))
		return CloseFile(fd) < 0 ? -LNX_EBADF : 0;
	proc->fds[fd] = NULL;
	if (proc->caps[fd].valid)
		BordoisilaCapDestroy(proc, fd);
	if (!strcmp(node->filename, "binder")) {
		/* its process closing it ends its objects; the last copy frees it */
		bool last = node->fileCopyCount <= 0;
		AuBinderRelease(node->device, proc, last);
		if (last)
			kfree(node);
		else
			node->fileCopyCount--;
		return 0;
	}
	if (node->fileCopyCount > 0) {
		node->fileCopyCount--;
		return 0;
	}
	if (AuLinuxGenIs(node)) {
		LnxGen* g = (LnxGen*)node->device;
		if (g && g->data)
			kfree(g->data);
	}
	if (!strcmp(node->filename, "unixsock"))
		AuLinuxUnixRelease(node->device);
	if (!strcmp(node->filename, "memfd")) {
		/* the object stays while something maps it */
		AuLinuxShmPut((LnxShm*)node->device);
		node->device = NULL;
	}
	if (node->device)
		kfree(node->device);
	kfree(node);
	return 0;
}
