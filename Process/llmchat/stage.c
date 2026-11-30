/*
 * stage.c -- one model across two devices: a pipeline split by layers.
 *
 * The head (llmchat --serve, the device the phone talks to) holds the
 * token embedding, layers [0, k) and the output head; a worker (llmchat
 * --worker) holds layers [k, n). For every forward pass the head sends the
 * hidden states after its layers (n_tokens x dim floats, 8 KiB a token for
 * Qwen3-1.7B) and gets them back after the worker's; sampling stays on the
 * head. Each device maps only its own layers from its own copy of the
 * model (its weight store): no weights cross the network.
 *
 * Discovery is maibrad's (Process/maibrad): a UDP beacon to the broadcast
 * address every 2 s, here on port ST_DISC_PORT, with the device's name,
 * model, free weight cache and memory bandwidth. The link is one TCP
 * connection with small typed frames:
 *
 *   head                          worker
 *                            <-   HELLO (name, model, layers, dim, cache, MB/s)
 *   LOAD (l0, l1, ctx)       ->   maps layers [l0, l1)
 *                            <-   LOADED (status, message)
 *   FWD (pos; n x dim floats)->   its layers at positions pos..pos+n-1
 *                            <-   FWD_R (status; n x dim floats)
 *
 * The planner (stage_plan) decides who holds what: "auto" keeps the model
 * on the head when it fits (one device is fastest: a split adds the other
 * device's time and two network hops to every token) and splits only when
 * it does not; "split" always splits, the worker taking a share by memory
 * bandwidth within its cache; "local" never splits.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "llm.h"
#include "stage.h"

#define ST_MAGIC		0x57494158u /* "XAIW" */
#define ST_BEACON_MAGIC 0x42494158u /* "XAIB" */
#define ST_VERSION		1
#define ST_BEACON_MS	2000
#define ST_EXPIRE_MS	10000
#define ST_LOAD_MS		600000 /* a Pi 3 reading its layers from an SD card */
#define ST_FWD_MS		60000

enum { ST_HELLO = 1, ST_LOAD, ST_LOADED, ST_FWD, ST_FWD_R, ST_UNLOAD };

typedef struct {
	uint32_t magic;
	uint16_t type, flags;
	uint32_t len; /* payload bytes */
	uint32_t arg; /* FWD: position; LOADED, FWD_R: status (0 ok) */
} StHdr;

typedef struct {
	uint32_t version, n_layers, dim, bw_mbs;
	uint64_t model_bytes, budget;
	char name[32];
	char model[64];
} StHello;

typedef struct {
	uint32_t l0, l1, ctx, reserved;
} StLoad;

typedef struct {
	uint32_t magic, version, port, busy;
	uint32_t n_layers, dim, bw_mbs, reserved;
	uint64_t budget;
	char name[32];
	char model[64];
} StBeacon;

/* ---- helpers ---- */

static uint64_t now_ms(void) { return plat_us() / 1000u; }

/* "a.b.c.d" -> sin_addr.s_addr (network order); 0 when not an address */
uint32_t stage_parse_ip(const char* s, int* port) {
	uint32_t b[4] = { 0, 0, 0, 0 };
	for (int i = 0; i < 4; i++) {
		if (*s < '0' || *s > '9')
			return 0;
		while (*s >= '0' && *s <= '9')
			b[i] = b[i] * 10 + (uint32_t)(*s++ - '0');
		if (b[i] > 255 || (i < 3 && *s++ != '.'))
			return 0;
	}
	if (port && *s == ':')
		*port = atoi(s + 1);
	return b[0] | b[1] << 8 | b[2] << 16 | b[3] << 24;
}

void stage_ip_text(uint32_t ip, char* out, int cap) {
	snprintf(out, (size_t)cap, "%u.%u.%u.%u", ip & 0xFF, (ip >> 8) & 0xFF, (ip >> 16) & 0xFF, ip >> 24);
}

static int send_all(int fd, const void* buf, size_t n, uint32_t timeout_ms) {
	const uint8_t* p = (const uint8_t*)buf;
	uint64_t t0 = now_ms();
	while (n) {
		long r = plat_tcp_send(fd, p, n);
		if (r == PLAT_AGAIN) {
			if (now_ms() - t0 > timeout_ms)
				return -1;
			plat_sleep_ms(1);
			continue;
		}
		if (r <= 0)
			return -1;
		p += r;
		n -= (size_t)r;
	}
	return 0;
}

/* exactly n bytes; -1 on close, error or timeout */
static int recv_all(int fd, void* buf, size_t n, uint32_t timeout_ms) {
	uint8_t* p = (uint8_t*)buf;
	uint64_t t0 = now_ms();
	while (n) {
		long r = plat_tcp_recv(fd, p, n);
		if (r == PLAT_AGAIN) {
			if (now_ms() - t0 > timeout_ms)
				return -1;
			plat_sleep_ms(1);
			continue;
		}
		if (r <= 0)
			return -1;
		p += r;
		n -= (size_t)r;
		t0 = now_ms();   /* data is moving: the timeout is for silence */
	}
	return 0;
}

static int send_msg(int fd, uint16_t type, uint32_t arg, const void* payload, uint32_t len) {
	StHdr h = { ST_MAGIC, type, 0, len, arg };
	if (send_all(fd, &h, sizeof(h), 10000))
		return -1;
	return len ? send_all(fd, payload, len, 30000) : 0;
}

/* one frame header; the payload follows on the socket */
static int recv_hdr(int fd, StHdr* h, uint32_t timeout_ms) {
	if (recv_all(fd, h, sizeof(*h), timeout_ms) || h->magic != ST_MAGIC)
		return -1;
	return 0;
}

static void skip_bytes(int fd, uint32_t n) {
	uint8_t junk[512];
	while (n) {
		uint32_t k = n > sizeof(junk) ? (uint32_t)sizeof(junk) : n;
		if (recv_all(fd, junk, k, 5000))
			return;
		n -= k;
	}
}

/* single thread read bandwidth over 32 MiB, MB/s: what the planner weighs
 * devices by (generation reads every weight once per token) */
uint32_t stage_bw_probe(void) {
	size_t len = 32u << 20;
	uint64_t* p = (uint64_t*)malloc(len);
	if (!p)
		return 0;
	size_t n = len / 8;
	for (size_t i = 0; i < n; i++)
		p[i] = i;
	uint64_t best = (uint64_t)-1;
	volatile uint64_t sink = 0;
	for (int r = 0; r < 3; r++) {
		uint64_t t0 = plat_us(), s0 = 0, s1 = 0, s2 = 0, s3 = 0;
		for (size_t i = 0; i + 4 <= n; i += 4) {
			s0 += p[i];
			s1 += p[i + 1];
			s2 += p[i + 2];
			s3 += p[i + 3];
		}
		sink += s0 + s1 + s2 + s3;
		uint64_t dt = plat_us() - t0;
		if (dt < best)
			best = dt;
	}
	(void)sink;
	free(p);
	return best ? (uint32_t)((uint64_t)(len >> 20) * 1000000u / best) : 0;
}

/* ---- worker ---- */

static void beacon_fill(StBeacon* b, const char* name, const GGUF* g, int port, int busy, uint64_t budget,
						uint32_t bw) {
	memset(b, 0, sizeof(*b));
	b->magic = ST_BEACON_MAGIC;
	b->version = ST_VERSION;
	b->port = (uint32_t)port;
	b->busy = (uint32_t)busy;
	b->n_layers = g->n_layers;
	b->dim = g->dim;
	b->bw_mbs = bw;
	b->budget = budget;
	snprintf(b->name, sizeof(b->name), "%s", name);
	snprintf(b->model, sizeof(b->model), "%s", g->name[0] ? g->name : g->arch);
}

int stage_worker_run(int port, const char* name, Src* src, GGUF* g, int threads) {
	uint32_t bw = stage_bw_probe();
	/* start-up done on an ordinary core: now the reserved one, where the
	 * passes run (main.c holds the binding back until here) */
	if (plat_bind_thread(0) == 0)
		out_printf("[stage] main thread on a reserved core\n");
	uint64_t budget = src_pin_budget(src);
	int lfd = plat_tcp_listen(port);
	if (lfd < 0) {
		out_printf("[stage] cannot listen on port %d\n", port);
		return 1;
	}
	out_printf("[stage] worker '%s' on port %d: %s, %u layers, cache can map %llu MiB, %u MB/s\n", name, port,
		g->name[0] ? g->name : g->arch, g->n_layers, (unsigned long long)(budget >> 20), bw);
	int udp = -1;
	uint64_t next_beacon = 0;
	float* x = (float*)malloc((size_t)MODEL_MAX_BATCH * g->dim * sizeof(float));
	if (!x)
		return 1;
	for (;;) {
		/* idle: beacon, wait for a head */
		int fd = -1;
		while (fd < 0) {
			if (now_ms() >= next_beacon) {
				next_beacon = now_ms() + ST_BEACON_MS;
				if (udp < 0)
					udp = plat_udp_open(0);   /* fails until the network is up */
				if (udp >= 0) {
					StBeacon b;
					beacon_fill(&b, name, g, port, 0, budget, bw);
					plat_udp_send(udp, 0xFFFFFFFFu, ST_DISC_PORT, &b, sizeof(b));
				}
			}
			fd = plat_tcp_accept(lfd);
			if (fd < 0)
				plat_sleep_ms(20);
		}
		out_printf("[stage] a head connected\n");
		StHello hello;
		memset(&hello, 0, sizeof(hello));
		hello.version = ST_VERSION;
		hello.n_layers = g->n_layers;
		hello.dim = g->dim;
		hello.bw_mbs = bw;
		hello.model_bytes = g->data_end - g->data_off;
		hello.budget = budget;
		snprintf(hello.name, sizeof(hello.name), "%s", name);
		snprintf(hello.model, sizeof(hello.model), "%s", g->name[0] ? g->name : g->arch);
		Model* m = NULL;
		uint64_t fwd_n = 0, fwd_us = 0, stat_t = now_ms();
		int fwd_logged = 0;
		if (send_msg(fd, ST_HELLO, 0, &hello, sizeof(hello)) == 0) {
			for (;;) {
				/* keep the beacon going: "busy" tells other heads */
				if (udp >= 0 && now_ms() >= next_beacon) {
					next_beacon = now_ms() + ST_BEACON_MS;
					StBeacon b;
					beacon_fill(&b, name, g, port, 1, budget, bw);
					plat_udp_send(udp, 0xFFFFFFFFu, ST_DISC_PORT, &b, sizeof(b));
				}
				StHdr h;
				if (recv_hdr(fd, &h, 3600000u))
					break;
				if (h.type == ST_LOAD && h.len == sizeof(StLoad)) {
					StLoad ld;
					if (recv_all(fd, &ld, sizeof(ld), 5000))
						break;
					if (m)
						model_close(m);
					char err[160] = "";
					uint64_t t0 = plat_us();
					m = model_open_part(src, g, ld.ctx, threads, ld.l0, ld.l1, 0, err, (int)sizeof(err));
					fwd_logged = 0;
					src_drop(src);   /* layers this part no longer holds */
					char msg[160];
					if (m)
						snprintf(msg, sizeof(msg), "layers %u-%u ready in %llu ms", ld.l0, ld.l1 - 1,
							(unsigned long long)((plat_us() - t0) / 1000));
					else
						snprintf(msg, sizeof(msg), "%s", err);
					out_printf("[stage] %s\n", msg);
					if (send_msg(fd, ST_LOADED, m ? 0 : 1, msg, (uint32_t)strlen(msg) + 1))
						break;
				} else if (h.type == ST_FWD) {
					uint32_t row = g->dim * (uint32_t)sizeof(float);
					uint32_t n = h.len / row;
					if (!n || n > MODEL_MAX_BATCH || h.len != n * row) {
						skip_bytes(fd, h.len);
						if (send_msg(fd, ST_FWD_R, 2, NULL, 0))
							break;
						continue;
					}
					/* the first pass after a load, step by step: what a stuck
					 * link or a stuck model looks like on the serial console */
					int first = !fwd_n && !fwd_logged;
					if (first)
						out_printf("[stage] first pass: %u tokens at %u, receiving %u bytes\n", n, h.arg, h.len);
					if (recv_all(fd, x, h.len, 30000)) {
						out_printf("[stage] the pass's data did not arrive\n");
						break;
					}
					uint64_t t0 = plat_us();
					float* out = m ? model_forward_hidden(m, x, (int)n, (int)h.arg) : NULL;
					fwd_us += plat_us() - t0;
					fwd_n += n;
					if (first)
						out_printf("[stage] first pass computed in %llu ms (%s), sending\n",
							(unsigned long long)((plat_us() - t0) / 1000), out ? "ok" : "FAILED");
					if (send_msg(fd, ST_FWD_R, out ? 0 : 1, out, out ? h.len : 0)) {
						out_printf("[stage] could not send the pass back\n");
						break;
					}
					if (first) {
						out_printf("[stage] first pass sent\n");
						fwd_logged = 1;
					}
					if (now_ms() - stat_t > 30000 && fwd_n) {
						out_printf("[stage] %llu tokens through layers, %llu ms per token here\n",
							(unsigned long long)fwd_n, (unsigned long long)(fwd_us / fwd_n / 1000));
						stat_t = now_ms();
						fwd_n = fwd_us = 0;
					}
				} else if (h.type == ST_UNLOAD) {
					skip_bytes(fd, h.len);
					if (m)
						model_close(m);
					m = NULL;
					int dropped = src_drop(src);
					out_printf("[stage] the head unloaded this device; layers released (%d cache chunks freed)\n", dropped);
					break;   /* the head closes the link next */
				} else {
					skip_bytes(fd, h.len);
				}
			}
		}
		/* the head left (or the link broke): give the cache back */
		if (m)
			model_close(m);
		m = NULL;
		int dropped = src_drop(src);
		plat_tcp_close(fd);
		out_printf("[stage] the head left; layers released (%d cache chunks freed)\n", dropped);
	}
	return 0;
}

/* ---- head ---- */

Stage* stage_head_new(const GGUF* g) {
	Stage* s = (Stage*)calloc(1, sizeof(Stage));
	if (!s)
		return NULL;
	s->g = g;
	s->fd = -1;
	s->udp = -1;
	s->link = -1;
	return s;
}

static StagePeer* peer_find(Stage* s, uint32_t ip, int port) {
	for (int i = 0; i < s->npeers; i++)
		if (s->peers[i].ip == ip && s->peers[i].port == port)
			return &s->peers[i];
	return NULL;
}

static StagePeer* peer_add(Stage* s, uint32_t ip, int port) {
	StagePeer* p = peer_find(s, ip, port);
	if (p || s->npeers >= STAGE_MAX_PEERS)
		return p;
	p = &s->peers[s->npeers++];
	memset(p, 0, sizeof(*p));
	p->ip = ip;
	p->port = port;
	snprintf(p->name, sizeof(p->name), "worker");
	return p;
}

int stage_head_add_static(Stage* s, const char* spec) {
	int port = ST_PORT;
	uint32_t ip = stage_parse_ip(spec, &port);
	if (!ip || port <= 0)
		return -1;
	StagePeer* p = peer_add(s, ip, port);
	if (!p)
		return -1;
	p->is_static = 1;
	return 0;
}

static int same_model(const Stage* s, const char* model, uint32_t n_layers, uint32_t dim) {
	const char* mine = s->g->name[0] ? s->g->name : s->g->arch;
	return n_layers == s->g->n_layers && dim == s->g->dim && !strncmp(model, mine, 63);
}

void stage_head_poll(Stage* s) {
	if (s->udp < 0 && now_ms() >= s->next_udp_try) {
		s->next_udp_try = now_ms() + 3000;
		s->udp = plat_udp_open(ST_DISC_PORT);
	}
	for (int k = 0; s->udp >= 0 && k < 16; k++) {
		StBeacon b;
		uint32_t from = 0;
		long r = plat_udp_recv(s->udp, &b, sizeof(b), &from);
		if (r == PLAT_AGAIN || r <= 0)
			break;
		if (r < (long)sizeof(b) || b.magic != ST_BEACON_MAGIC || b.version != ST_VERSION)
			continue;
		b.name[sizeof(b.name) - 1] = 0;
		b.model[sizeof(b.model) - 1] = 0;
		StagePeer* p = peer_add(s, from, (int)b.port);
		if (!p)
			continue;
		if (!p->seen_ms) {
			char ip[20];
			stage_ip_text(from, ip, sizeof(ip));
			out_printf("[stage] found worker '%s' at %s: %s, cache %llu MiB, %u MB/s%s\n", b.name, ip, b.model,
				(unsigned long long)(b.budget >> 20), b.bw_mbs,
				same_model(s, b.model, b.n_layers, b.dim) ? "" : " (a different model: not usable)");
		}
		snprintf(p->name, sizeof(p->name), "%s", b.name);
		snprintf(p->model, sizeof(p->model), "%s", b.model);
		p->budget = b.budget;
		p->bw_mbs = b.bw_mbs;
		p->usable = same_model(s, b.model, b.n_layers, b.dim);
		p->busy = (int)b.busy;
		p->seen_ms = now_ms();
	}
	/* a worker that went quiet is gone, unless we are talking to it */
	for (int i = 0; i < s->npeers; i++) {
		StagePeer* p = &s->peers[i];
		if (!p->is_static && i != s->link && p->seen_ms && now_ms() - p->seen_ms > ST_EXPIRE_MS) {
			out_printf("[stage] worker '%s' went away\n", p->name);
			s->peers[i] = s->peers[--s->npeers];
			if (s->link == s->npeers)
				s->link = i;
			i--;
		}
	}
}

/* the best worker for this model: connected first, then the largest cache */
StagePeer* stage_head_pick(Stage* s) {
	if (s->link >= 0 && s->fd >= 0)
		return &s->peers[s->link];
	StagePeer* best = NULL;
	for (int i = 0; i < s->npeers; i++) {
		StagePeer* p = &s->peers[i];
		if ((p->usable || p->is_static) && !p->busy && (!best || p->budget > best->budget))
			best = p;
	}
	return best;
}

void stage_head_disconnect(Stage* s) {
	/* say it, not only close: a FIN lost on Wi-Fi would leave the worker
	 * holding its layers (and their RAM) until its hour-long read gives up */
	if (s->fd >= 0 && s->loaded && !s->lost) {
		StHdr h = { ST_MAGIC, ST_UNLOAD, 0, 0, 0 };
		send_all(s->fd, &h, sizeof(h), 500);
	}
	if (s->fd >= 0)
		plat_tcp_close(s->fd);
	s->fd = -1;
	s->link = -1;
	s->loaded = 0;
}

int stage_head_connect(Stage* s, StagePeer* p, char* err, int cap) {
	if (s->fd >= 0 && s->link >= 0 && &s->peers[s->link] == p)
		return 0;
	stage_head_disconnect(s);
	int fd = plat_tcp_connect(p->ip, p->port, 5000);
	if (fd < 0) {
		snprintf(err, (size_t)cap, "cannot reach worker '%s'", p->name);
		return -1;
	}
	StHdr h;
	StHello hello;
	if (recv_hdr(fd, &h, 10000) || h.type != ST_HELLO || h.len != sizeof(hello) ||
		recv_all(fd, &hello, sizeof(hello), 5000)) {
		plat_tcp_close(fd);
		snprintf(err, (size_t)cap, "worker '%s' did not say hello", p->name);
		return -1;
	}
	hello.name[sizeof(hello.name) - 1] = 0;
	hello.model[sizeof(hello.model) - 1] = 0;
	if (!same_model(s, hello.model, hello.n_layers, hello.dim)) {
		plat_tcp_close(fd);
		snprintf(err, (size_t)cap, "worker '%s' has another model (%s)", hello.name, hello.model);
		return -1;
	}
	snprintf(p->name, sizeof(p->name), "%s", hello.name);
	snprintf(p->model, sizeof(p->model), "%s", hello.model);
	p->budget = hello.budget;
	p->bw_mbs = hello.bw_mbs;
	p->usable = 1;
	p->seen_ms = now_ms();
	s->fd = fd;
	s->link = (int)(p - s->peers);
	return 0;
}

int stage_head_load(Stage* s, uint32_t l0, uint32_t l1, uint32_t ctx, char* err, int cap) {
	StLoad ld = { l0, l1, ctx, 0 };
	StHdr h;
	char msg[160];
	s->loaded = 0;
	if (s->fd < 0 || send_msg(s->fd, ST_LOAD, 0, &ld, sizeof(ld)) || recv_hdr(s->fd, &h, ST_LOAD_MS) ||
		h.type != ST_LOADED || h.len > sizeof(msg) || recv_all(s->fd, msg, h.len, 5000)) {
		stage_head_disconnect(s);
		snprintf(err, (size_t)cap, "the worker stopped answering while loading");
		return -1;
	}
	msg[sizeof(msg) - 1] = 0;
	if (h.arg) {
		snprintf(err, (size_t)cap, "worker: %s", msg);
		return -1;
	}
	out_printf("[stage] worker '%s': %s\n", s->peers[s->link].name, msg);
	s->loaded = 1;
	s->l0 = l0;
	s->l1 = l1;
	return 0;
}

/* model_set_remote's hook: the worker's layers, in place on x */
int stage_remote(void* ctx, float* x, int n, int pos) {
	Stage* s = (Stage*)ctx;
	uint32_t len = (uint32_t)n * s->g->dim * (uint32_t)sizeof(float);
	StHdr h;
	uint64_t t0 = plat_us();
	const char* why = NULL;
	if (s->fd < 0 || !s->loaded)
		why = "no link";
	else if (send_msg(s->fd, ST_FWD, (uint32_t)pos, x, len))
		why = "sending the pass failed";
	else if (recv_hdr(s->fd, &h, ST_FWD_MS))
		why = "no answer to the pass";
	else if (h.type != ST_FWD_R)
		why = "an unexpected answer";
	if (why) {
		out_printf("\n[stage] lost the worker: %s after %llu ms (%u tokens, %u bytes)\n", why,
			(unsigned long long)((plat_us() - t0) / 1000), (unsigned)n, len);
		stage_head_disconnect(s);
		s->lost = 1;
		return -1;
	}
	if (h.arg || h.len != len) {
		skip_bytes(s->fd, h.len);
		out_printf("\n[stage] the worker failed a pass (%u)\n", h.arg);
		return -1;
	}
	if (recv_all(s->fd, x, len, 30000)) {
		stage_head_disconnect(s);
		s->lost = 1;
		return -1;
	}
	s->remote_us += plat_us() - t0;
	s->remote_passes++;
	return 0;
}

/* ---- planner ---- */

int stage_plan(const GGUF* g, int mode, uint64_t local_budget, uint32_t local_bw, const StagePeer* w, StagePlan* out,
			   char* why, int cap) {
	uint32_t nl = g->n_layers;
	uint64_t* lb = (uint64_t*)calloc(nl, sizeof(uint64_t));
	uint64_t ends = 0, layers = 0;
	if (!lb) {
		snprintf(why, (size_t)cap, "out of memory");
		return -1;
	}
	model_plan_sizes(g, lb, &ends);
	for (uint32_t l = 0; l < nl; l++)
		layers += lb[l];
	/* one device maps the model's data range exactly (model_open); a part
	 * maps its layers' ranges merged with the small gaps between them and
	 * rounded to chunks: a few MiB of room for those */
	uint64_t slack = 8u << 20;
	uint64_t lcap = local_budget > slack ? local_budget - slack : 0;
	uint64_t wcap = w && w->budget > slack ? w->budget - slack : 0;
	uint64_t total = g->data_end - g->data_off;
	memset(out, 0, sizeof(*out));
	out->k = nl;
	int rc = 0;

	if (mode == STAGE_LOCAL || (mode == STAGE_AUTO && total <= local_budget)) {
		if (total > local_budget) {
			snprintf(why, (size_t)cap, "the model (%llu MiB) does not fit this device (%llu MiB)",
				(unsigned long long)(total >> 20), (unsigned long long)(local_budget >> 20));
			rc = -1;
		} else {
			snprintf(why, (size_t)cap, "%s", mode == STAGE_AUTO ? "fits this device: one device is fastest" : "this device only");
		}
	} else if (mode == STAGE_REMOTE) {
		/* the other device runs every layer; this one only turns tokens into
		 * vectors and the last vector into the next token */
		if (!w) {
			snprintf(why, (size_t)cap, "no other device found");
			rc = -1;
		} else if (layers > wcap || ends > lcap) {
			snprintf(why, (size_t)cap, "the model's layers (%llu MiB) do not fit '%s' (%llu MiB)",
				(unsigned long long)(layers >> 20), w->name, (unsigned long long)(wcap >> 20));
			rc = -1;
		} else {
			out->split = 1;
			out->k = 0;
			out->head_bytes = ends;
			out->worker_bytes = layers;
			snprintf(why, (size_t)cap, "'%s' runs all %u layers (%llu MiB); this device only the embedding and output head (%llu MiB)",
				w->name, nl, (unsigned long long)(layers >> 20), (unsigned long long)(ends >> 20));
		}
	} else if (!w) {
		snprintf(why, (size_t)cap, mode == STAGE_SPLIT ? "no worker found to split with"
													   : "the model does not fit this device and no worker was found");
		rc = -1;
	} else {
		/* how much the worker should take */
		uint64_t target;
		if (mode == STAGE_SPLIT) {
			uint64_t share = local_bw + w->bw_mbs ? layers * w->bw_mbs / (local_bw + w->bw_mbs) : layers / 2;
			target = share < wcap ? share : wcap;
		} else {
			target = wcap;   /* auto, too big: the head keeps all it can */
		}
		/* the worker takes layers from the end while they stay in target */
		uint32_t k = nl;
		uint64_t wb = 0;
		while (k > 1 && wb + lb[k - 1] <= target) {
			wb += lb[k - 1];
			k--;
		}
		if (k == nl && nl > 1 && lb[nl - 1] <= wcap) {   /* split asked for: at least one layer */
			k--;
			wb = lb[nl - 1];
		}
		/* auto: the head fills up first, the worker gets only what is left */
		if (mode == STAGE_AUTO) {
			uint64_t hb = ends;
			uint32_t kk = 0;
			while (kk < nl && hb + lb[kk] <= lcap) {
				hb += lb[kk];
				kk++;
			}
			k = kk;
			wb = 0;
			for (uint32_t l = k; l < nl; l++)
				wb += lb[l];
		}
		uint64_t hb = ends;
		for (uint32_t l = 0; l < k; l++)
			hb += lb[l];
		if (k == nl || k == 0 || wb > wcap || hb > lcap) {
			snprintf(why, (size_t)cap, "no split fits: this device %llu of %llu MiB, '%s' %llu of %llu MiB",
				(unsigned long long)(hb >> 20), (unsigned long long)(lcap >> 20), w->name,
				(unsigned long long)(wb >> 20), (unsigned long long)(wcap >> 20));
			rc = -1;
		} else {
			out->split = 1;
			out->k = k;
			out->head_bytes = hb;
			out->worker_bytes = wb;
			snprintf(why, (size_t)cap, "%s: this device layers 0-%u (%llu MiB), '%s' layers %u-%u (%llu MiB)",
				mode == STAGE_SPLIT ? "split by memory speed" : "too big for this device", k - 1,
				(unsigned long long)(hb >> 20), w->name, k, nl - 1, (unsigned long long)(wb >> 20));
		}
	}
	free(lb);
	return rc;
}
