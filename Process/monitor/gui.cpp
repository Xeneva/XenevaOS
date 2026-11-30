/**
 * BSD 2-Clause License
 *
 * Copyright (c) 2022-2026, Manas Kamal Choudhury
 * All rights reserved.
 *
 * monitor --gui: memory split (AI / apps & GUI / kernel / free), CPU
 * temperature and clock (/dev/rpifw), a usage bar per core and the
 * processes using the most memory, sampled once a second.
 */
#include <stdint.h>
#include <_xeneva.h>
#include <xe_cpu.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/_keproc.h>
#include <sys/_kefile.h>
#include <sys/_ketime.h>
#include <sys/iocodes.h>
#include <chitralekha.h>
#include <font.h>
#include <draw.h>
#include <keycode.h>
#include <time.h>
#include <sys/mman.h>
#include <widgets/base.h>
#include <widgets/window.h>

#define WIN_W 400
#define WIN_H 392
#define MAXCPU 8
#define MAXPROC 64
#define PAD 12

#define COL_BG     0xFF1B1E22u
#define COL_PANEL  0xFF2A2F35u
#define COL_FG     0xFFE9E6DFu
#define COL_MUTED  0xFF9A958Bu
#define COL_AI     0xFFB07CF0u   /* weights loaded in the cache */
#define COL_AIIDLE 0xFF5E4A7Eu   /* cache reserved, no weights in it */
#define COL_AIAPP  0xFFD9B8FFu   /* llmchat's own heap */
#define COL_APP    0xFF5AA9E6u   /* apps and the desktop */
#define COL_KERN   0xFF8A8F96u   /* kernel and everything not owned by a process */
#define COL_FREE   0xFF3A4048u
#define COL_OK     0xFF7FC98Fu
#define COL_WARN   0xFFE0B860u
#define COL_HOT    0xFFE07060u

extern void ChWindowPaintTitlebar(ChWindow* win);
extern void ChWindowPaintMainActivity(ChWindow* win);

static ChitralekhaApp* app;
static ChWindow* mainWin;
static ChFont* font;

typedef struct {
	uint64_t total, used, free, cache, cache_res, ai_app, apps, kern;
} MemSample;

static MemSample g_mem;
static int g_ncpu;
static uint16_t g_pct[MAXCPU];        /* tenths of a percent over the last second */
static uint32_t g_cpu_flags[MAXCPU];
static XECpuStats g_prev[MAXCPU], g_now[MAXCPU];
static int g_have_prev;
static XEProcMem g_procs[MAXPROC];
static int g_nproc;
static char g_fw[160];                 /* /dev/rpifw: arm_mhz= temp_mc= throttled= */

static int is_ai(const char* n) {
	return !strncmp(n, "llmchat", 7) || !strncmp(n, "llama", 5) || !strncmp(n, "lbench", 6);
}

static uint64_t proc_bytes(const XEProcMem* p) {
	return p->heap_bytes + p->mmap_bytes + p->image_bytes;
}

/* "key=1234" in the firmware status line; hex with 0x */
static int fw_field(const char* key, uint64_t* v) {
	const char* p = strstr(g_fw, key);
	if (!p)
		return 0;
	p += strlen(key);
	uint64_t r = 0, base = 10;
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		base = 16;
		p += 2;
	}
	for (;; p++) {
		int d = (*p >= '0' && *p <= '9') ? *p - '0'
			: (base == 16 && *p >= 'a' && *p <= 'f') ? *p - 'a' + 10
			: (base == 16 && *p >= 'A' && *p <= 'F') ? *p - 'A' + 10 : -1;
		if (d < 0)
			break;
		r = r * base + (uint64_t)d;
	}
	*v = r;
	return 1;
}

static void fw_read(void) {
	g_fw[0] = 0;
	int fd = _KeOpenFile((char*)"/dev/rpifw", FILE_OPEN_READ_ONLY);
	if (fd >= 0) {
		size_t got = _KeReadFile(fd, g_fw, sizeof(g_fw) - 1);
		_KeCloseFile(fd);
		g_fw[got < sizeof(g_fw) ? got : 0] = 0;
	}
}

static int mb(uint64_t b) { return (int)(b >> 20); }

static void sample(void) {
	XEMemStats st;
	memset(&st, 0, sizeof(st));
	int n = _KeGetMemStats(&st, g_procs, MAXPROC);
	g_nproc = n > 0 ? n : 0;
	MemSample m;
	memset(&m, 0, sizeof(m));
	m.total = st.total_bytes;
	m.used = st.used_bytes;
	m.free = st.free_bytes;
	m.cache = st.wcache_bytes;
	m.cache_res = st.wcache_resident_bytes;
	for (int i = 0; i < g_nproc; i++) {
		if (is_ai(g_procs[i].name))
			m.ai_app += proc_bytes(&g_procs[i]);
		else
			m.apps += proc_bytes(&g_procs[i]);
	}
	uint64_t owned = m.cache + m.ai_app + m.apps;
	m.kern = m.used > owned ? m.used - owned : 0;
	g_mem = m;

	int nc = _KeGetCPUStats(g_now, MAXCPU);
	if (nc > MAXCPU)
		nc = MAXCPU;
	for (int i = 0; i < nc; i++) {
		const XECpuStats* c = &g_now[i];
		uint64_t busy = c->busy_ticks, idle = c->idle_ticks;
		if (g_have_prev) {
			busy -= g_prev[i].busy_ticks;
			idle -= g_prev[i].idle_ticks;
		}
		g_pct[i] = (busy + idle) ? (uint16_t)(busy * 1000 / (busy + idle)) : 0;
		g_cpu_flags[i] = c->online;
	}
	memcpy(g_prev, g_now, sizeof(g_now));
	g_have_prev = 1;
	g_ncpu = nc > 0 ? nc : 0;

	fw_read();
}

/* ---- logs, in CSV (RFC 4180: a header row, text fields quoted) under
 * LOGS/ on the boot partition: /b (sd0p1 on the Pi 3, usb0p1 on the Pi 5)
 * or /data (QEMU's data disk); "/" is the initrd in RAM.
 *   MONnn.CSV  every 100 ms: memory, AI cache, temperature, clock, per-core CPU
 *   PRCnn.CSV  every 1 s: one row per process (CPU %, memory, threads)
 * up_ms (first column) is the shared counter cntvct_el0 in milliseconds, the
 * same clock llmchat stamps CHATnn.CSV with: join the files on it. Rows are
 * written in batches every 2 s (a FAT write per sample would hammer the
 * card); nn is the first number not used yet, earlier logs stay ---- */

#define LOG_SAMPLE_MS 100
#define LOG_PROC_MS   1000
#define LOG_FLUSH_MS  2000
#define LOG_BUF       16384

typedef struct {
	int fd;
	size_t off;           /* bytes in the file */
	char buf[LOG_BUF];
	int len;
	uint64_t rows;
	char path[40];
} LogFile;

static LogFile g_mon = { -1 }, g_prc = { -1 };
static char g_log_status[96] = "log: off";
static XECpuStats g_lprev[MAXCPU], g_lnow[MAXCPU];
static int g_lhave;
static uint64_t g_ltemp_mc, g_lmhz, g_lthr;
static int g_lfw_count;
static XEProcessList* g_pl;
static int g_pl_cap;
static struct {
	int pid;
	uint64_t runtime_us;
} g_pprev[MAXPROC];
static int g_pprev_n;
static uint64_t g_pprev_us;

/* the counter llmchat's plat_us() reads (EL0 may read it, no syscall) */
static uint64_t up_us(void) {
	return xe_counter_us();
}

static int log_dir(char* out, int cap) {
	static const char* const roots[] = { "/b", "/data" };
	for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
		char probe[40];
		snprintf(probe, sizeof(probe), "%s/LOGS", roots[i]);
		int fd = _KeOpenDir(probe);   /* LOGS there already: never create it twice */
		if (fd >= 0)
			_KeCloseFile(fd);
		else {
			int dfd = _KeOpenDir((char*)roots[i]);
			if (dfd < 0)
				continue;   /* no such volume */
			_KeCloseFile(dfd);
			_KeCreateDir(probe);
		}
		snprintf(out, (size_t)cap, "%s", probe);
		return 0;
	}
	return -1;
}

static int log_create(LogFile* lf, const char* path, const char* header) {
	int fd = _KeOpenFile((char*)path, FILE_OPEN_WRITE | FILE_OPEN_CREAT);
	if (fd < 0)
		return -1;
	lf->fd = fd;
	lf->off = 0;
	lf->rows = 0;
	snprintf(lf->path, sizeof(lf->path), "%s", path);
	lf->len = snprintf(lf->buf, sizeof(lf->buf), "%s\r\n", header);
	return 0;
}

static void log_open(void) {
	char dir[40], mon[48], prc[48];
	if (log_dir(dir, (int)sizeof(dir))) {
		snprintf(g_log_status, sizeof(g_log_status), "log: off (no /b or /data volume)");
		_KePrint("[monitor] no log: no /b or /data volume \r\n");
		return;
	}
	for (int i = 0; i < 100; i++) {
		snprintf(mon, sizeof(mon), "%s/MON%02d.CSV", dir, i);
		snprintf(prc, sizeof(prc), "%s/PRC%02d.CSV", dir, i);
		int probe = _KeOpenFile(mon, FILE_OPEN_READ_ONLY);
		if (probe >= 0) {
			_KeCloseFile(probe);
			continue;   /* keep earlier logs */
		}
		if (log_create(&g_mon, mon,
				"up_ms,mem_total_mb,mem_used_mb,mem_free_mb,ai_cache_mb,ai_loaded_mb,ai_app_mb,apps_mb,kernel_mb,"
				"temp_c,arm_mhz,throttled,cpu0_pct,cpu1_pct,cpu2_pct,cpu3_pct"))
			break;
		log_create(&g_prc, prc, "up_ms,pid,name,cpu_pct,mem_mb,threads");
		snprintf(g_log_status, sizeof(g_log_status), "log: %s every %d ms", mon, LOG_SAMPLE_MS);
		_KePrint("[monitor] logging to %s and %s \r\n", mon, prc);
		return;
	}
	snprintf(g_log_status, sizeof(g_log_status), "log: off (cannot create a file in %s)", dir);
	_KePrint("[monitor] no log: cannot create a file in %s \r\n", dir);
}

static void log_write(LogFile* lf) {
	if (lf->fd < 0 || !lf->len)
		return;
	_KeFileSetOffset(lf->fd, lf->off);
	size_t w = _KeWriteFile(lf->fd, lf->buf, (size_t)lf->len);
	if (w != (size_t)lf->len) {
		_KePrint("[monitor] write to %s failed, that log stopped \r\n", lf->path);
		_KeCloseFile(lf->fd);
		lf->fd = -1;
		snprintf(g_log_status, sizeof(g_log_status), "log: stopped (write failed on %s)", lf->path);
		return;
	}
	lf->off += w;
	lf->len = 0;
}

static void log_flush(void) {
	log_write(&g_mon);
	log_write(&g_prc);
	if (g_mon.fd >= 0)
		snprintf(g_log_status, sizeof(g_log_status), "log: %s, %llu rows, %llu KB", g_mon.path,
			(unsigned long long)g_mon.rows, (unsigned long long)(g_mon.off >> 10));
}

/* room for one more row, flushing early if the batch is full */
static char* log_row(LogFile* lf, int* cap) {
	if (lf->len > LOG_BUF - 512)
		log_write(lf);
	*cap = LOG_BUF - lf->len;
	return lf->buf + lf->len;
}

static void log_sample(void) {
	if (g_mon.fd < 0)
		return;
	uint64_t up = up_us() / 1000;
	XEMemStats st;
	memset(&st, 0, sizeof(st));
	int n = _KeGetMemStats(&st, g_procs, MAXPROC);
	uint64_t ai_app = 0, apps = 0;
	for (int i = 0; i < n; i++) {
		if (is_ai(g_procs[i].name))
			ai_app += proc_bytes(&g_procs[i]);
		else
			apps += proc_bytes(&g_procs[i]);
	}
	uint64_t owned = st.wcache_bytes + ai_app + apps;
	uint64_t kern = st.used_bytes > owned ? st.used_bytes - owned : 0;
	/* the firmware temperature every 5th sample (a mailbox call); off the Pi
	 * there is no /dev/rpifw and the fields stay empty */
	if (g_lfw_count++ % 5 == 0) {
		fw_read();
		g_ltemp_mc = g_lmhz = g_lthr = 0;
		fw_field("temp_mc=", &g_ltemp_mc);
		fw_field("arm_mhz=", &g_lmhz);
		fw_field("throttled=", &g_lthr);
	}
	char cpu[4][12];
	int nc = _KeGetCPUStats(g_lnow, MAXCPU);
	for (int i = 0; i < 4; i++) {
		cpu[i][0] = 0;
		if (i >= nc || !g_lhave)
			continue;
		uint64_t busy = g_lnow[i].busy_ticks - g_lprev[i].busy_ticks;
		uint64_t idle = g_lnow[i].idle_ticks - g_lprev[i].idle_ticks;
		int x10 = (busy + idle) ? (int)(busy * 1000 / (busy + idle)) : 0;
		snprintf(cpu[i], sizeof(cpu[i]), "%d.%d", x10 / 10, x10 % 10);
	}
	if (nc > 0) {
		memcpy(g_lprev, g_lnow, sizeof(g_lnow));
		g_lhave = 1;
	}
	char temp[16] = "", mhz[16] = "", thr[16] = "";
	if (g_ltemp_mc) {
		snprintf(temp, sizeof(temp), "%d.%d", (int)(g_ltemp_mc / 1000), (int)(g_ltemp_mc % 1000 / 100));
		snprintf(mhz, sizeof(mhz), "%d", (int)g_lmhz);
		snprintf(thr, sizeof(thr), "0x%x", (unsigned)g_lthr);
	}
	int cap;
	char* r = log_row(&g_mon, &cap);
	g_mon.len += snprintf(r, (size_t)cap, "%llu,%d,%d,%d,%d,%d,%d,%d,%d,%s,%s,%s,%s,%s,%s,%s\r\n",
		(unsigned long long)up, mb(st.total_bytes), mb(st.used_bytes), mb(st.free_bytes), mb(st.wcache_bytes),
		mb(st.wcache_resident_bytes), mb(ai_app), mb(apps), mb(kern), temp, mhz, thr, cpu[0], cpu[1], cpu[2],
		cpu[3]);
	g_mon.rows++;
}

/* every second: each process's CPU over that second (runtime it gained;
 * above 100 when its threads ran on several cores) and its memory */
static void log_procs(void) {
	if (g_prc.fd < 0)
		return;
	uint64_t now_us = up_us();
	int count = _KeGetNumProcessCount();
	if (count <= 0)
		return;
	if (count > g_pl_cap) {
		XEProcessList* grown = (XEProcessList*)realloc(g_pl, sizeof(XEProcessList) * (size_t)count);
		if (!grown)
			return;
		g_pl = grown;
		g_pl_cap = count;
	}
	memset(g_pl, 0, sizeof(XEProcessList) * (size_t)count);
	if (_KeProcessFetch(g_pl, count) != 0)
		return;
	XEMemStats st;
	int nm = _KeGetMemStats(&st, g_procs, MAXPROC);
	uint64_t dt = g_pprev_us ? now_us - g_pprev_us : 0;
	for (int i = 0; i < count; i++) {
		const XEProcessList* p = &g_pl[i];
		if (!p->name[0])
			continue;
		char pct[16] = "";
		for (int j = 0; j < g_pprev_n && dt; j++)
			if (g_pprev[j].pid == p->proc_id && p->total_runtime_us >= g_pprev[j].runtime_us) {
				uint64_t x10 = (p->total_runtime_us - g_pprev[j].runtime_us) * 1000 / dt;
				snprintf(pct, sizeof(pct), "%llu.%llu", (unsigned long long)(x10 / 10), (unsigned long long)(x10 % 10));
				break;
			}
		uint64_t bytes = 0;
		for (int j = 0; j < nm; j++)
			if (g_procs[j].pid == p->proc_id)
				bytes = proc_bytes(&g_procs[j]);
		/* the name quoted (RFC 4180): it is the only text field */
		char name[40];
		int k = 0;
		name[k++] = '"';
		for (int c = 0; p->name[c] && c < 15 && k < (int)sizeof(name) - 3; c++) {
			if (p->name[c] == '"')
				name[k++] = '"';
			name[k++] = p->name[c];
		}
		name[k++] = '"';
		name[k] = 0;
		int cap;
		char* r = log_row(&g_prc, &cap);
		g_prc.len += snprintf(r, (size_t)cap, "%llu,%d,%s,%s,%d.%d,%u\r\n", (unsigned long long)(now_us / 1000),
			p->proc_id, name, pct, (int)(bytes >> 20), (int)(((bytes & 0xFFFFF) * 10) >> 20), p->num_threads);
		g_prc.rows++;
	}
	g_pprev_n = 0;
	for (int i = 0; i < count && g_pprev_n < MAXPROC; i++) {
		g_pprev[g_pprev_n].pid = g_pl[i].proc_id;
		g_pprev[g_pprev_n].runtime_us = g_pl[i].total_runtime_us;
		g_pprev_n++;
	}
	g_pprev_us = now_us;
}

/* ---- drawing ---- */


static void text(ChWindow* w, const char* s, int x, int y, int size, uint32_t col) {
	if (!font || !s[0])
		return;
	ChFontSetSize(font, size);
	ChFontDrawText(w->canv, font, (char*)s, x, y, size, col);
}

static void text_right(ChWindow* w, const char* s, int xr, int y, int size, uint32_t col) {
	if (!font || !s[0])
		return;
	ChFontSetSize(font, size);
	int tw = (int)ChFontGetWidth(font, (char*)s);
	ChFontDrawText(w->canv, font, (char*)s, xr - tw, y, size, col);
}

static uint32_t cpu_col(int x10) {
	return x10 >= 700 ? COL_HOT : x10 >= 300 ? COL_WARN : COL_OK;
}

static void legend(ChWindow* w, int x, int xr, int y, uint32_t col, const char* label, uint64_t bytes) {
	char buf[24];
	ChDrawRect(w->canv, x, y - 8, 8, 8, col);
	text(w, label, x + 13, y, 11, COL_FG);
	snprintf(buf, sizeof(buf), "%d MB", mb(bytes));
	text_right(w, buf, xr, y, 11, COL_MUTED);
}

static void MonitorPaint(ChWindow* w) {
	int W = w->info->width, H = w->info->height;
	char buf[96];
	ChDrawRect(w->canv, 0, 0, W, H, COL_BG);
	ChWindowPaintTitlebar(w);
	int x0 = PAD, gw = W - 2 * PAD, half = x0 + gw / 2;
	int y = 52;

	/* memory: one bar, AI first */
	const MemSample* m = &g_mem;
	text(w, "Memory", x0, y, 14, COL_FG);
	/* cache a model gave back (it now runs on another device) counts as
	 * free: the frames are idle, the RAM is not handed to apps yet */
	uint64_t idle = m->cache > m->cache_res ? m->cache - m->cache_res : 0;
	uint64_t used_eff = m->used > idle ? m->used - idle : 0;
	snprintf(buf, sizeof(buf), "%d / %d MB used", mb(used_eff), mb(m->total));
	text_right(w, buf, W - PAD, y, 11, COL_MUTED);
	y += 6;
	ChDrawRect(w->canv, x0, y, gw, 14, COL_FREE);
	if (m->total) {
		uint64_t seg[4] = { m->cache_res, m->ai_app, m->apps, m->kern };
		uint32_t col[4] = { COL_AI, COL_AIAPP, COL_APP, COL_KERN };
		int x = x0;
		for (int i = 0; i < 4; i++) {
			int sw = (int)((seg[i] * (uint64_t)gw) / m->total);
			if (x + sw > x0 + gw)
				sw = x0 + gw - x;
			if (sw > 0)
				ChDrawRect(w->canv, x, y, sw, 14, col[i]);
			x += sw;
		}
	}
	y += 30;
	/* the cache is reserved at boot: "unused" is cache the model gave back
	 * (it ran elsewhere), not yet RAM for apps */
	legend(w, x0, half - 10, y, COL_AI, "AI weights loaded", m->cache_res);
	legend(w, half + 6, W - PAD, y, COL_APP, "Apps & desktop", m->apps);
	y += 16;
	legend(w, x0, half - 10, y, COL_AIIDLE, "  of it idle AI cache", idle);
	legend(w, half + 6, W - PAD, y, COL_KERN, "Kernel & other", m->kern);
	y += 16;
	legend(w, x0, half - 10, y, COL_AIAPP, "AI app (llmchat)", m->ai_app);
	legend(w, half + 6, W - PAD, y, COL_FREE, "Free", m->free + idle);
	y += 16;
	text(w, g_log_status, x0, y, 10, COL_MUTED);
	y += 26;

	/* cpu: chip temperature and clock (one sensor, one ARM clock on the Pi), a bar per core */
	text(w, "CPU", x0, y, 14, COL_FG);
	uint64_t mc = 0, mhz = 0, thr = 0;
	if (fw_field("temp_mc=", &mc) && fw_field("arm_mhz=", &mhz)) {
		int hot = fw_field("throttled=", &thr) && (thr & 0x6);
		snprintf(buf, sizeof(buf), "%d.%d C  %d MHz%s", (int)(mc / 1000), (int)(mc % 1000 / 100), (int)mhz,
				 hot ? "  throttled" : "");
		uint32_t tc = mc >= 80000 ? COL_HOT : mc >= 65000 ? COL_WARN : COL_OK;
		text_right(w, buf, W - PAD, y, 12, hot ? COL_HOT : tc);
	}
	y += 8;
	int lw = 44, pw = 92, bh = 12;
	int bw = gw - lw - pw;
	for (int c = 0; c < g_ncpu; c++) {
		int x10 = g_pct[c];
		snprintf(buf, sizeof(buf), "cpu %d", c);
		text(w, buf, x0, y + 11, 11, COL_FG);
		ChDrawRect(w->canv, x0 + lw, y + 1, bw, bh, COL_PANEL);
		int fill = x10 * bw / 1000;
		if (fill > 0)
			ChDrawRect(w->canv, x0 + lw, y + 1, fill, bh, cpu_col(x10));
		if (!(g_cpu_flags[c] & XE_CPU_ONLINE))
			snprintf(buf, sizeof(buf), "off");
		else
			snprintf(buf, sizeof(buf), "%d.%d%%", x10 / 10, x10 % 10);
		text_right(w, buf, x0 + lw + bw + 44, y + 11, 11, cpu_col(x10));
		if (g_cpu_flags[c] & XE_CPU_ISOLATED)
			text_right(w, "reserved", W - PAD, y + 11, 10, COL_AI);
		y += 18;
	}
	y += 16;

	/* the processes using the most memory */
	text(w, "Top memory", x0, y, 14, COL_FG);
	y += 16;
	int used[MAXPROC];
	memset(used, 0, sizeof(used));
	for (int row = 0; row < 5 && y < H - 6; row++) {
		int best = -1;
		for (int i = 0; i < g_nproc; i++)
			if (!used[i] && (best < 0 || proc_bytes(&g_procs[i]) > proc_bytes(&g_procs[best])))
				best = i;
		if (best < 0)
			break;
		used[best] = 1;
		const XEProcMem* p = &g_procs[best];
		uint64_t b = proc_bytes(p);
		ChDrawRect(w->canv, x0, y - 8, 8, 8, is_ai(p->name) ? COL_AIAPP : COL_APP);
		text(w, p->name, x0 + 13, y, 11, COL_FG);
		snprintf(buf, sizeof(buf), "%d.%d MB", (int)(b >> 20), (int)(((b & 0xFFFFF) * 10) >> 20));
		text_right(w, buf, W - PAD, y, 11, COL_MUTED);
		y += 15;
	}

	ChWindowPaintMainActivity(w);
	ChWindowUpdate(w, 0, 0, w->info->width, w->info->height, 1, 0);
}

static void HandleMessage(PostEvent* e) {
	switch (e->type) {
	case DEODHAI_REPLY_MOUSE_EVENT: {
		int handle = e->dword4;
		if (e->dword5 == WINDOW_HANDLE_TYPE_NORMAL) {
			ChWindow* mw = ChGetWindowByHandle(mainWin, handle);
			ChWindowHandleMouse(mw, e->dword, e->dword2, e->dword3);
		} else if (e->dword5 == WINDOW_HANDLE_TYPE_POPUP) {
			ChWindow* pw = ChGetPopupWindowByHandle(mainWin, handle);
			ChPopupWindowHandleMouse(pw, e->dword, e->dword2, e->dword3);
		}
		break;
	}
	case DEODHAI_REPLY_KEY_EVENT:
		ChitralekhaProcessKey(e->dword);
		break;
	case DEODHAI_REPLY_FOCUS_CHANGED: {
		ChWindow* fw = ChGetWindowByHandle(mainWin, e->dword2);
		ChWindowHandleFocus(fw, e->dword, e->dword2);
		break;
	}
	case DEODHAI_REPLY_DESTROY_BUFFER:
		ChWindowHandleDestroyBuffer(mainWin);
		break;
	case DEODHAI_REPLY_REINIT_BUFFER:
		ChWindowHandleReinitBuffer(mainWin, e->dword);
		break;
	default:
		break;
	}
	memset(e, 0, sizeof(PostEvent));
}

int MonitorGui(int argc, char* argv[]) {
	app = ChitralekhaStartApp(argc, argv);
	mainWin = ChCreateWindow(app, WINDOW_FLAG_MOVABLE | WINDOW_FLAG_STYLE_KNOT, (char*)"System Monitor", 60, 30,
							 WIN_W, WIN_H);
	mainWin->ChWinPaint = MonitorPaint;
	font = ChInitialiseFont((char*)XENEVA_DEFAULT_FONT);
	int want_log = 1;
	for (int i = 0; i < argc; i++)
		if (argv[i] && !strcmp(argv[i], "--no-log"))
			want_log = 0;
	if (want_log)
		log_open();
	sample();
	ChWindowPaint(mainWin);

	PostEvent e;
	memset(&e, 0, sizeof(PostEvent));
	uint64_t next = _KeGetCurrentMS() + 1000;
	uint64_t next_log = _KeGetCurrentMS() + LOG_SAMPLE_MS, next_flush = _KeGetCurrentMS() + LOG_FLUSH_MS;
	uint64_t next_proc = _KeGetCurrentMS() + LOG_PROC_MS;
	setjmp(mainWin->jump);
	while (1) {
		int err = _KeFileIoControl(app->postboxfd, POSTBOX_GET_EVENT, &e);
		HandleMessage(&e);
		uint64_t now = _KeGetCurrentMS();
		if (now >= next_log) {
			next_log += LOG_SAMPLE_MS;
			if (next_log <= now)   /* fell behind: no burst of catch-up samples */
				next_log = now + LOG_SAMPLE_MS;
			log_sample();
		}
		if (now >= next_proc) {
			next_proc = now + LOG_PROC_MS;
			log_procs();
		}
		if (now >= next_flush) {
			next_flush = now + LOG_FLUSH_MS;
			log_flush();
		}
		if (now >= next) {
			next = now + 1000;
			sample();
			ChWindowPaint(mainWin);
		}
		if (err == POSTBOX_NO_EVENT)
			_KeProcessSleep(20);
	}
	return 0;
}
