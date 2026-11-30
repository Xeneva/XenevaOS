/*
 * stage.h -- one model across devices (stage.c): discovery, the head's
 * link to a worker, and the planner that decides who holds which layers.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */
#ifndef __LLM_STAGE_H__
#define __LLM_STAGE_H__

#include <stdint.h>
#include "llm.h"

#define ST_PORT			47900 /* a worker's TCP port */
#define ST_DISC_PORT	47902 /* UDP beacons (maibrad uses 47801) */
#define STAGE_MAX_PEERS 4

/* where the next model runs (the page's "Run on" choice) */
/* REMOTE: the worker runs every layer; this device keeps only the embedding
 * and output head (tokens in, text out) */
enum { STAGE_AUTO = 0, STAGE_SPLIT = 1, STAGE_LOCAL = 2, STAGE_REMOTE = 3 };

typedef struct {
	uint32_t ip; /* sin_addr.s_addr */
	int port;
	char name[32];
	char model[64];
	uint64_t budget; /* bytes its weight cache can map */
	uint32_t bw_mbs;
	int usable;		 /* same model as ours */
	int busy;		 /* another head has it */
	int is_static;	 /* from the configuration, never expires */
	uint64_t seen_ms;
} StagePeer;

typedef struct {
	const GGUF* g;
	int udp;
	uint64_t next_udp_try;
	StagePeer peers[STAGE_MAX_PEERS];
	int npeers;
	/* the connected worker */
	int fd;
	int link;	 /* index into peers, -1 */
	int loaded;	 /* it holds layers [l0, l1) */
	uint32_t l0, l1;
	int lost;	 /* the link broke during a pass */
	/* time spent waiting for the worker (per reply, reset by the caller) */
	uint64_t remote_us, remote_passes;
} Stage;

typedef struct {
	int split;
	uint32_t k; /* the head runs [0, k), the worker [k, n) */
	uint64_t head_bytes, worker_bytes;
} StagePlan;

uint32_t stage_parse_ip(const char* s, int* port);
void stage_ip_text(uint32_t ip, char* out, int cap);
uint32_t stage_bw_probe(void);

/* llmchat --worker: serve a head, forever */
int stage_worker_run(int port, const char* name, Src* src, GGUF* g, int threads);

Stage* stage_head_new(const GGUF* g);
int stage_head_add_static(Stage* s, const char* ip_port);
/* beacons in, silent workers out; cheap, call often */
void stage_head_poll(Stage* s);
StagePeer* stage_head_pick(Stage* s);
int stage_head_connect(Stage* s, StagePeer* p, char* err, int cap);
int stage_head_load(Stage* s, uint32_t l0, uint32_t l1, uint32_t ctx, char* err, int cap);
void stage_head_disconnect(Stage* s);
int stage_remote(void* ctx, float* x, int n, int pos);

/* who holds what; why gets the reason in words. 0 = a plan, -1 = none */
int stage_plan(const GGUF* g, int mode, uint64_t local_budget, uint32_t local_bw, const StagePeer* w, StagePlan* out,
			   char* why, int cap);

#endif
