/*
 * plat_posix.c -- host build of llmchat (Linux): models are files.
 * Used to test the engine against real GGUF files before running it on
 * Xeneva. The weight cache hints are no-ops here.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <time.h>
#include <sched.h>
#include <pthread.h>
#include <sys/mman.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include "llm.h"

/* host builds: the system curl does the HTTPS (the URL is percent-encoded,
 * no quotes in it) */
int plat_http_get(const char* url, char* buf, int cap) {
	char cmd[1600];
	if (strchr(url, '\'') || snprintf(cmd, sizeof(cmd), "curl -s -L --max-time 15 -A 'llmchat/xeneva' '%s'", url) >= (int)sizeof(cmd))
		return -1;
	FILE* f = popen(cmd, "r");
	if (!f)
		return -1;
	int n = (int)fread(buf, 1, (size_t)(cap - 1), f);
	pclose(f);
	if (n <= 0)
		return -1;
	buf[n] = 0;
	return n;
}

/* the same engine on Linux for an OS to OS comparison: models are mmap()ed
 * read only (zero copy, as on Xeneva), threads pinned one per core */
struct Src {
	int fd;
	uint64_t size;
	uint8_t* map;
};

Src* src_open(const char* path, char* err, int errlen) {
	int fd = open(path, O_RDONLY);
	if (fd < 0) {
		snprintf(err, (size_t)errlen, "cannot open");
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st)) {
		close(fd);
		snprintf(err, (size_t)errlen, "cannot stat");
		return NULL;
	}
	Src* s = (Src*)calloc(1, sizeof(Src));
	s->fd = fd;
	s->size = (uint64_t)st.st_size;
	return s;
}

void src_close(Src* s) {
	if (s) {
		if (s->map)
			munmap(s->map, s->size);
		close(s->fd);
		free(s);
	}
}

uint64_t src_size(Src* s) { return s->size; }
int src_is_store(Src* s) { (void)s; return 0; }

int src_read(Src* s, uint64_t off, void* dst, uint64_t len) {
	if (off > s->size || len > s->size - off)
		return -1;
	uint8_t* d = (uint8_t*)dst;
	while (len) {
		ssize_t n = pread(s->fd, d, len, (off_t)off);
		if (n <= 0)
			return -1;
		d += n;
		off += (uint64_t)n;
		len -= (uint64_t)n;
	}
	return 0;
}

void src_prefetch(Src* s, uint64_t off, uint64_t len) { (void)s; (void)off; (void)len; }
void src_cold(Src* s, uint64_t off, uint64_t len) { (void)s; (void)off; (void)len; }
int src_pin(Src* s, uint64_t off, uint64_t len, int pin) { (void)s; (void)off; (void)len; (void)pin; return -1; }
int src_cache_info(Src* s, uint64_t* c, uint64_t* k) { (void)s; *c = 0; *k = 0; return -1; }
/* LLMCHAT_NO_MMAP=1 keeps the old streamed path */
const uint8_t* src_map(Src* s, uint64_t off, uint64_t len) {
	if (getenv("LLMCHAT_NO_MMAP") || off > s->size || len > s->size - off)
		return NULL;
	if (!s->map) {
		void* p = mmap(NULL, s->size, PROT_READ, MAP_SHARED | MAP_POPULATE, s->fd, 0);
		if (p == MAP_FAILED)
			return NULL;
		s->map = (uint8_t*)p;
	}
	return s->map + off;
}
/* ---- CSV logs: in the current directory on the host ---- */
static FILE* g_logf[2];

int plat_log_open(const char* prefix, const char* header, char* path_out, int cap) {
	int h = !g_logf[0] ? 0 : !g_logf[1] ? 1 : -1;
	if (h < 0)
		return -1;
	for (int n = 0; n < 100; n++) {
		char path[64];
		snprintf(path, sizeof(path), "%s%02d.CSV", prefix, n);
		if (access(path, F_OK) == 0)
			continue;
		g_logf[h] = fopen(path, "wb");
		if (!g_logf[h])
			return -1;
		snprintf(path_out, (size_t)cap, "%s", path);
		fprintf(g_logf[h], "%s\r\n", header);
		fflush(g_logf[h]);
		return h;
	}
	return -1;
}

int plat_log_append(int h, const char* line) {
	if (h < 0 || h > 1 || !g_logf[h])
		return -1;
	fputs(line, g_logf[h]);
	fflush(g_logf[h]);
	return 0;
}

/* no kernel weight cache on the host */
int src_drop(Src* s) {
	(void)s;
	return 0;
}

int src_unmap(Src* s, uint64_t off, uint64_t len) { (void)s; (void)off; (void)len; return 0; }
uint64_t src_pin_budget(Src* s) { return getenv("LLMCHAT_NO_MMAP") ? 0 : s->size; }
void src_print_info(Src* s) { out_printf("[llm] file, %llu MiB\n", (unsigned long long)(s->size >> 20)); }
void src_print_stats(Src* s) { (void)s; }
int src_io_stats(Src* s, uint64_t* b, uint64_t* w) { (void)s; (void)b; (void)w; return -1; }

int src_verify_map(Src* s) {
	(void)s;
	out_printf("--verify needs /dev/wstoreN\n");
	return 2;
}

int src_map_layout(Src* s, uint64_t* block_bytes, uint64_t* page_bytes) {
	(void)s;
	(void)block_bytes;
	(void)page_bytes;
	return -1;
}
int src_apitest(Src* s) { (void)s; out_printf("--apitest needs /dev/wstoreN on Xeneva\n"); return 2; }

uint64_t plat_us(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000;
}

int plat_readline(char* buf, int cap) {
	if (!fgets(buf, cap, stdin))
		return -1;
	size_t n = strlen(buf);
	while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
		buf[--n] = 0;
	return (int)n;
}

const char* plat_default_model(void) { return NULL; }
uint64_t src_leases_reclaimed(Src* s) { (void)s; return 0; }
int src_maptest_write(Src* s) { (void)s; return 2; }
int plat_run_self(const char* model, const char* arg, const char* arg2) {
	(void)model; (void)arg; (void)arg2;
	return -1;
}

void plat_mirror(const char* buf, size_t n) { fwrite(buf, 1, n, stderr); }

void plat_sleep_ms(uint32_t ms) { usleep(ms * 1000u); }

int plat_tcp_listen(int port) {
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);
	if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0 || listen(fd, 8) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int plat_tcp_accept(int lfd) {
	int fd = accept4(lfd, NULL, NULL, SOCK_NONBLOCK);
	if (fd < 0)
		return -1;
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

long plat_tcp_recv(int fd, void* buf, size_t n) {
	long r = (long)recv(fd, buf, n, 0);
	return (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) ? PLAT_AGAIN : r;
}

long plat_tcp_send(int fd, const void* buf, size_t n) {
	long r = (long)send(fd, buf, n, MSG_NOSIGNAL);
	return (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) ? PLAT_AGAIN : r;
}

void plat_tcp_close(int fd) { close(fd); }

int plat_tcp_connect(uint32_t ip, int port, uint32_t timeout_ms) {
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	struct sockaddr_in a;
	memset(&a, 0, sizeof(a));
	a.sin_family = AF_INET;
	a.sin_port = htons((uint16_t)port);
	a.sin_addr.s_addr = ip;
	if (connect(fd, (struct sockaddr*)&a, sizeof(a)) != 0 && errno != EINPROGRESS) {
		close(fd);
		return -1;
	}
	uint64_t t0 = plat_us();
	for (;;) {
		int err = 0;
		socklen_t el = sizeof(err);
		struct sockaddr_in peer;
		socklen_t pl = sizeof(peer);
		if (getpeername(fd, (struct sockaddr*)&peer, &pl) == 0)
			break;
		getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el);
		if ((err && err != EINPROGRESS) || plat_us() - t0 > (uint64_t)timeout_ms * 1000u) {
			close(fd);
			return -1;
		}
		usleep(2000);
	}
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	return fd;
}

int plat_udp_open(int port) {
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
	if (port) {
		struct sockaddr_in a;
		memset(&a, 0, sizeof(a));
		a.sin_family = AF_INET;
		a.sin_port = htons((uint16_t)port);
		a.sin_addr.s_addr = htonl(INADDR_ANY);
		if (bind(fd, (struct sockaddr*)&a, sizeof(a)) != 0) {
			close(fd);
			return -1;
		}
	}
	return fd;
}

long plat_udp_send(int fd, uint32_t ip, int port, const void* buf, size_t n) {
	struct sockaddr_in to;
	memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = htons((uint16_t)port);
	to.sin_addr.s_addr = ip;
	return (long)sendto(fd, buf, n, 0, (struct sockaddr*)&to, sizeof(to));
}

long plat_udp_recv(int fd, void* buf, size_t n, uint32_t* from_ip) {
	struct sockaddr_in from;
	socklen_t fl = sizeof(from);
	long r = (long)recvfrom(fd, buf, n, 0, (struct sockaddr*)&from, &fl);
	if (r < 0)
		return (errno == EAGAIN || errno == EWOULDBLOCK) ? PLAT_AGAIN : r;
	if (from_ip)
		*from_ip = from.sin_addr.s_addr;
	return r;
}

int plat_ipv4(char* buf, int cap) {
	struct ifaddrs* list;
	int found = 0;
	if (getifaddrs(&list) != 0)
		return 0;
	for (struct ifaddrs* i = list; i && !found; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || (i->ifa_flags & IFF_LOOPBACK))
			continue;
		found = inet_ntop(AF_INET, &((struct sockaddr_in*)i->ifa_addr)->sin_addr, buf, (socklen_t)cap) != NULL;
	}
	freeifaddrs(list);
	return found;
}

int plat_read_file(const char* path, char* buf, int cap) {
	FILE* f = fopen(path, "rb");
	if (!f)
		return -1;
	size_t n = fread(buf, 1, (size_t)cap, f);
	fclose(f);
	return (int)n;
}

int plat_default_threads(void) {
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n > 4 ? 4 : n > 0 ? (int)n : 1;
}

int plat_isolated_cores(void) { return 0; }

/* thread i on core i: the same placement Xeneva uses (there with core 0
 * last, here all cores are general purpose) */
int plat_bind_thread(int index) {
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	if (n <= 0 || getenv("LLMCHAT_NO_PIN"))
		return -1;
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET((int)(index % n), &set);
	return pthread_setaffinity_np(pthread_self(), sizeof(set), &set) ? -1 : 0;
}

void plat_iso_mark(void) {}

int plat_iso_report(char* buf, int cap) {
	(void)buf;
	(void)cap;
	return -1;
}

/* Raspberry Pi OS: the same three numbers /dev/rpifw gives on Xeneva */
static long read_long(const char* path, int base) {
	char t[64] = { 0 };
	FILE* f = fopen(path, "r");
	if (!f)
		return -1;
	if (!fgets(t, sizeof(t), f))
		t[0] = 0;
	fclose(f);
	return t[0] ? strtol(t, NULL, base) : -1;
}

int plat_fw_status(char* buf, int cap) {
	long khz = read_long("/sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq", 10);
	long mc = read_long("/sys/class/thermal/thermal_zone0/temp", 10);
	long thr = read_long("/sys/devices/platform/soc/soc:firmware/get_throttled", 16);
	if (khz < 0 || mc < 0)
		return -1;
	return snprintf(buf, (size_t)cap, "arm_mhz=%ld temp_mc=%ld throttled=0x%lx", khz / 1000, mc, thr < 0 ? 0 : thr);
}
