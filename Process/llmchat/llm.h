/**
* @file llm.h
*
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

#ifndef LLM_H
#define LLM_H

/*
 * llmchat -- a small llama-architecture inference engine for GGUF models
 * (in the spirit of llama2.c), with a terminal chat front end.
 *
 * Portable C: the same sources build for Xeneva (plat_xeneva.c, weights
 * through /dev/wstoreN or a file) and for a Linux host (plat_posix.c),
 * which is how the engine is tested against real model files.
 *
 * Supported: architecture "llama"; tensor types F32, F16, Q4_0, Q8_0;
 * tokenizers "llama" (SentencePiece BPE with scores) and "gpt2" (byte
 * level BPE with merges); ChatML chat models (<|im_start|>/<|im_end|>).
 *
 * Weights are either read once into memory ("resident") or streamed from
 * the source a block of rows at a time ("streaming"), so a model larger
 * than the process's memory budget still runs: in streaming mode the
 * kernel's weight cache is the only copy of the weights in RAM.
 */

#include <stdint.h>
#include <stddef.h>

/* ---- platform layer ---- */

typedef struct Src Src;

/* a model source: "/dev/wstoreN" (kernel weight store) or a file */
Src* src_open(const char* path, char* err, int errlen);
void src_close(Src* s);
uint64_t src_size(Src* s);
int src_read(Src* s, uint64_t off, void* dst, uint64_t len);   /* 0 = ok */
int src_is_store(Src* s);
/* hints for the kernel weight cache, no-ops for files */
void src_prefetch(Src* s, uint64_t off, uint64_t len);
void src_cold(Src* s, uint64_t off, uint64_t len);
int src_pin(Src* s, uint64_t off, uint64_t len, int pin);
/* zero copy: map [off, off + len) of a weight store read only into this
 * process; returns the address of byte `off` (NULL: unsupported or failed).
 * Undo with src_unmap of exactly the same range */
const uint8_t* src_map(Src* s, uint64_t off, uint64_t len);
int src_unmap(Src* s, uint64_t off, uint64_t len);
/* free the kernel cache frames of this model that nothing maps (the model
 * moved to another device); frames still mapped stay. Count, or -1 */
int src_drop(Src* s);
/* bytes the store will let one process map at once (0: no mapping) */
uint64_t src_pin_budget(Src* s);
/* kernel weight cache capacity and chunk size (0 for files) */
int src_cache_info(Src* s, uint64_t* cache_bytes, uint64_t* chunk_bytes);
void src_print_info(Src* s);
void src_print_stats(Src* s);
/* bytes the kernel loader read from storage so far and the time it waited
 * on the device; -1 off a weight store */
int src_io_stats(Src* s, uint64_t* bytes, uint64_t* wait_us);
/* MAP so far: bytes behind 2 MiB block entries and behind 4 KiB pages; -1 off a store */
int src_map_layout(Src* s, uint64_t* block_bytes, uint64_t* page_bytes);
/* API conformance checks for /dev/wstoreN (llmchat --apitest) */
int src_apitest(Src* s);
uint64_t src_leases_reclaimed(Src* s);
int src_maptest_write(Src* s);
/* --verify: map the whole store and compare every byte with READ */
int src_verify_map(Src* s);
/* run this program again as a child process with one extra argument and
 * wait for it (--selftest); -1 where unsupported */
int plat_run_self(const char* model, const char* arg, const char* arg2);

/* all program output goes through these: stdout, plus the serial log
 * when --serial is given (headless runs) */
void out_printf(const char* fmt, ...);
void out_write(const char* buf, size_t n);
void plat_mirror(const char* buf, size_t n);
extern int g_out_mirror;

uint64_t plat_us(void);
/* a whole small file into buf; bytes read or -1 */
int plat_read_file(const char* path, char* buf, int cap);
void plat_sleep_ms(uint32_t ms);
int plat_default_threads(void);
/* cores reserved for bound threads (/cores.cnf), 0 when none */
int plat_isolated_cores(void);
/* bind the calling thread to isolated core (index mod count); -1 if none */
int plat_bind_thread(int index);
/* one line of board state (clock, temperature, throttling), -1 if none */
int plat_fw_status(char* buf, int cap);
/* HTTPS GET into buf (NUL terminated); bytes read, -1 on failure */
int plat_http_get(const char* url, char* buf, int cap);
/* web.c: Wikipedia lookup for a question; 0 with a title and plain text */
int web_lookup(const char* question, char* title, int tcap, char* text, int cap);
/* serve.c: the phone asked for a web lookup on the message being answered */
extern int g_serve_web;
/* serve.c: the page's device id for the message being answered (or "") */
extern char g_serve_client[40];
/* CSV logs (plat_*): a new PREFIXnn.CSV (first unused nn) with its header
 * row, in LOGS/ on the boot partition (/b, or /data on QEMU) on Xeneva, in
 * the current directory on the host. Returns a handle or -1; append writes
 * one line straight away */
int plat_log_open(const char* prefix, const char* header, char* path_out, int cap);
int plat_log_append(int h, const char* line);
/* per isolated core: timer interrupts and context switches since the last
 * plat_iso_mark, -1 without isolated cores */
void plat_iso_mark(void);
int plat_iso_report(char* buf, int cap);
/* one line of terminal input, echoed, without the newline; -1 at EOF */
int plat_readline(char* buf, int cap);
const char* plat_default_model(void);

/* --serve: non-blocking TCP sockets (serve.c). recv/send return the bytes
 * moved, 0 when the peer closed (recv), PLAT_AGAIN when nothing can move
 * yet, another negative value on error */
#define PLAT_AGAIN (-1000)
int plat_tcp_listen(int port);
int plat_tcp_accept(int lfd);   /* -1: nobody waiting */
long plat_tcp_recv(int fd, void* buf, size_t n);
long plat_tcp_send(int fd, const void* buf, size_t n);
void plat_tcp_close(int fd);
/* this device's IPv4 address as text ("192.168.1.20"); 0 if it has none yet */
int plat_ipv4(char* buf, int cap);
/* addresses are sin_addr.s_addr values (network byte order). connect:
 * a connected non-blocking TCP socket, or -1 after timeout_ms */
int plat_tcp_connect(uint32_t ip, int port, uint32_t timeout_ms);
/* a non-blocking UDP socket bound to port (0: any), broadcasts allowed */
int plat_udp_open(int port);
long plat_udp_send(int fd, uint32_t ip, int port, const void* buf, size_t n);
/* PLAT_AGAIN when nothing waits; *from_ip gets the sender */
long plat_udp_recv(int fd, void* buf, size_t n, uint32_t* from_ip);

/* ---- math (xmath.c): deterministic, no libm dependency ---- */

double xm_exp(double x);
double xm_log(double x);
void xm_sincos(double x, double* s, double* c);
float xm_sqrtf(float x);
float xm_fexpf(float x);                                 /* single precision, ~1e-7 */
void xm_silu_mul(float* g, const float* up, uint64_t n); /* g = silu(g) * up */
void xm_softmax(float* x, uint32_t n);

static inline float xm_expf(float x) { return (float)xm_exp((double)x); }

/* ---- GGUF (gguf.c) ---- */

enum {
	GT_F32 = 0, GT_F16 = 1, GT_Q4_0 = 2, GT_Q4_1 = 3, GT_Q5_0 = 6, GT_Q5_1 = 7,
	GT_Q8_0 = 8, GT_Q4_K = 12, GT_Q5_K = 13, GT_Q6_K = 14, GT_BF16 = 30,
};

typedef struct GTensor {
	char name[64];
	uint32_t type;
	uint32_t n_dims;
	uint64_t ne[4];
	uint64_t off;        /* absolute offset in the source */
	uint64_t bytes;
} GTensor;

enum { TOK_NONE = 0, TOK_SPM = 1, TOK_BPE = 2 };

typedef struct GGUF {
	char arch[32];
	char name[64];
	uint32_t n_layers, dim, hidden, n_heads, n_kv_heads, ctx, rope_dim, vocab;
	float eps, rope_base;
	int rope_neox;       /* qwen2/3: rotate i with i + rope_dim/2, llama: adjacent pairs */
	uint32_t head_dim;   /* attention.key_length, else dim / n_heads */
	uint32_t value_dim;  /* attention.value_length, must equal head_dim */
	uint32_t alignment;
	uint64_t data_off, data_end;

	/* tokenizer */
	int tok_kind;
	char tok_pre[32];   /* tokenizer.ggml.pre */
	uint32_t n_tokens;
	char* tok_arena;
	uint32_t* tok_off;
	uint32_t* tok_len;
	float* scores;
	int32_t* types;
	uint32_t n_merges;
	char* merge_arena;
	uint32_t* merge_off;
	int bos, eos, unk;
	int add_bos, add_space_prefix;
	int chat_template_chatml;

	GTensor* t;
	uint32_t n_tensors;
} GGUF;

/* ---- tensor formats (quant.c) ---- */

/* activations of one token, ready for every dot mode */
typedef struct QVec {
	const float* f;      /* float values */
	const int8_t* q;     /* int8 per 32-block */
	const float* d;      /* block scales */
	const float* s;      /* block sums (exact, float) */
} QVec;

/* one unpacked row: w[i] = d16[i/16] * v[i] + m32[i/32], or floats */
typedef struct QScratch {
	int8_t* v;
	float* d16;
	float* m32;
	float* f;
} QScratch;

enum { QM_Q8_0, QM_Q4_0, QM_F32, QM_FLOAT, QM_INT, QM_INT_MIN, QM_INT16, QM_Q4_K, QM_Q5_K, QM_Q6_K };

void quant_init(void);
extern float g_h2f[65536];   /* fp16 -> float, filled by quant_init */
uint64_t quant_row_bytes(uint32_t type, uint64_t cols);   /* 0: unsupported */
const char* quant_name(uint32_t type);
void quant_x(const float* x, uint64_t n, int8_t* q, float* d, float* s);
int quant_prepare(uint32_t type, const uint8_t* w, uint64_t n, QScratch* s);
/* dot mode that reads the packed row directly, -1 when the type needs quant_prepare */
int quant_fused(uint32_t type);
float quant_dot(int mode, const uint8_t* w, const QScratch* s, const QVec* x, uint64_t n);
void quant_dequant(uint32_t type, const uint8_t* w, float* out, uint64_t n, QScratch* s);
int quant_scratch_init(QScratch* s, uint64_t n);
void quant_scratch_free(QScratch* s);

int gguf_load(Src* s, GGUF* g, char* err, int errlen);
void gguf_free(GGUF* g);
const GTensor* gguf_find(const GGUF* g, const char* name);
/* bytes per row for a type, 0 if unsupported or cols not a block multiple */
uint64_t gguf_row_bytes(uint32_t type, uint64_t cols);
const char* gguf_type_name(uint32_t type);

/* ---- tokenizer (tok.c) ---- */

typedef struct Tok Tok;
Tok* tok_build(const GGUF* g, char* err, int errlen);
void tok_free(Tok* t);
/* encode text, appending ids to out (cap entries); returns count or -1 */
int tok_encode(Tok* t, const char* text, int* out, int cap);
/* decode one token into buf (bytes, not NUL terminated); returns length */
int tok_decode(Tok* t, int prev, int token, char* buf, int cap);
int tok_find(Tok* t, const char* piece);   /* exact vocab lookup, -1 if absent */
int tok_is_control(Tok* t, int id);

/* ---- model (model.c) ---- */

typedef struct Model Model;
Model* model_open(Src* src, GGUF* g, int mode, uint32_t ctx, int threads, char* err, int errlen);
void model_close(Model* m);
/* run one token at position pos; returns the logits (vocab floats) */
float* model_forward(Model* m, int token, int pos);
/* run n prompt tokens at positions pos..pos+n-1 in one pass (each weight
 * row is read once for all of them); returns the last token's logits */
float* model_forward_batch(Model* m, const int* tokens, int n, int pos);
/* speculative decoding: the same pass for n <= MODEL_SPEC_BATCH tokens, with
 * the logits of every token: row t (vocab floats) follows tokens[t] */
float* model_forward_batch_all(Model* m, const int* tokens, int n, int pos);
#define MODEL_SPEC_BATCH 8

/* ---- split across devices (stage.c) ----
 * model_open_part: only layers [l0, l1), plus the embedding and output
 * head when ends is set (the device that talks to the user), mapped zero
 * copy from the weight store. On a worker (ends 0), model_forward_hidden
 * runs n hidden states (n x dim floats) through its layers. On the head,
 * model_set_remote hands the hidden states after its own layers to the
 * next device, which returns them processed in place (0 = ok). */
Model* model_open_part(Src* src, GGUF* g, uint32_t ctx, int threads, uint32_t l0, uint32_t l1, int ends, char* err,
					   int errlen);
float* model_forward_hidden(Model* m, const float* x, int n, int pos);
void model_set_remote(Model* m, int (*fn)(void* ctx, float* x, int n, int pos), void* ctx);
uint32_t model_dim(Model* m);
/* total layers; this part's range in *l0, *l1 */
uint32_t model_layers(Model* m, uint32_t* l0, uint32_t* l1);
/* weight bytes per layer (n_layers entries) and of the embedding + head */
int model_plan_sizes(const GGUF* g, uint64_t* layer_bytes, uint64_t* ends_bytes);
/* --bench: memory read bandwidth in MB/s with one thread / the whole pool,
 * and the bytes of weights one token reads */
int model_bw_probe(Model* m, uint64_t* mbs_one, uint64_t* mbs_all);
uint64_t model_token_bytes(Model* m);
/* software prefetch of upcoming weight rows in matmul (A53: in-order core) */
extern int g_prefetch;
extern int g_trace;   /* --trace: window mapping steps */
#define MODEL_MAX_BATCH 16
extern int g_profile;
void model_profile_print(void);
uint32_t model_ctx(Model* m);
int model_is_resident(Model* m);
void model_print(Model* m);

#define MODE_AUTO       0
#define MODE_RESIDENT   1
#define MODE_STREAM     2
#define MODE_MAP        3

/* ---- sampler (sample.c) ---- */

typedef struct Sampler Sampler;
Sampler* sampler_new(int vocab, float temperature, float topp, uint64_t seed);
void sampler_free(Sampler* s);
int sampler_sample(Sampler* s, float* logits);

/* ---- serve.c: the chat page and API for phones (llmchat --serve) ---- */

typedef struct {
	void* ctx;
	/* run one chat turn; tokens arrive through serve_token() meanwhile.
	 * fresh: start a new conversation first. Returns <0 on a fatal error */
	int (*turn)(void* ctx, const char* text, int fresh);
	/* JSON object fields for /api/status and the end of a reply, without
	 * braces: "\"model\":\"...\",..." */
	int (*status)(void* ctx, char* buf, int cap);
	/* "auto", "split" or "local": where the model runs from now on; msg
	 * says what happened. 0 = done. May be NULL */
	int (*set_run)(void* ctx, const char* mode, char* msg, int cap);
	/* every turn of the server loop (discovery). May be NULL */
	void (*tick)(void* ctx);
	/* a device by address ("192.168.0.12"); msg says what happened. May be NULL */
	int (*add_peer)(void* ctx, const char* ip, char* msg, int cap);
	const char* name;   /* this device, shown on the page */
} ServeHooks;
int serve_run(int port, const ServeHooks* h);
/* generate() hands every piece of reply text here (no-op outside --serve);
 * returns 0 once the phone has gone away, so the reply can stop */
int serve_token(const char* buf, size_t n);

#endif
