/*
 * model.c -- llama forward pass over GGUF tensors.
 *
 *   x = embed(token)
 *   per layer: x += Wo * attn(rope(Wq n(x)), rope(Wk n(x)), Wv n(x))
 *              x += Wdown * (silu(Wgate n(x)) * Wup n(x))
 *   logits = Wout * n(x)                    n = RMSNorm, rope on pairs
 *
 * Tokens are processed in batches of up to MODEL_MAX_BATCH (the prompt):
 * every weight row is fetched, unpacked and then dotted with all of the
 * batch's activations, and only the last token goes through the output
 * head. Generation is a batch of one.
 *
 * Weight access (one pointer function, mat_ptr):
 *  ACC_MAPPED  the kernel weight cache's frames are mapped read only into
 *              this process (WSTORE_IOC_MAP): no copy, no memory of ours;
 *              used when the whole model fits the cache's pin budget
 *  ACC_WINDOW  same, but layer by layer: a pinned prefix stays mapped, the
 *              layer being computed is mapped around its use, the next one
 *              is prefetched and the finished one marked cold
 *  ACC_RESIDENT one copy in this process (files, or -r)
 *  ACC_STREAM  rows copied through a 1 MiB stage on every use (files too
 *              big for memory)
 *
 * Threads: a fork-join pool runs matmul row slices and attention
 * (token, head) slices. Each slice writes only its own outputs and its own
 * scratch; everything else is read only during a job.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include "llm.h"
#if defined(__aarch64__)
#include <arm_neon.h>
#define KV_NEON 1
#endif

#define STAGE_BYTES     (1u << 20)
#define MAX_THREADS     8
#define PAR_MIN_WORK    (1u << 16)   /* below this a fork-join costs more than it saves */
#define RESIDENT_MAX    (64ull << 20)
#define MAX_B           MODEL_MAX_BATCH
/* a worker spins this long without a job before it sleeps 1 ms at a
 * time: longer than any gap inside a reply (norms, sampling, output), so
 * workers only sleep while the user types */
#define IDLE_US         200000u

enum { ACC_RESIDENT, ACC_MAPPED, ACC_WINDOW, ACC_STREAM };

#define KV_ROW_MAX 1024   /* largest head size (gguf.c checks it) */

/* ---- the KV cache holds fp16: half the bytes attention reads per token ---- */

static uint16_t f2h(float f) {
	union { float f; uint32_t u; } v = { f };
	uint32_t sign = (v.u >> 16) & 0x8000u, e = (v.u >> 23) & 0xFFu, man = v.u & 0x7FFFFFu;
	if (e == 0xFF)
		return (uint16_t)(sign | 0x7C00u | (man ? 0x200u : 0));
	int ne = (int)e - 127 + 15;
	if (ne >= 31)
		return (uint16_t)(sign | 0x7C00u);
	if (ne <= 0) {
		if (ne < -10)
			return (uint16_t)sign;
		man |= 0x800000u;
		uint32_t shift = (uint32_t)(14 - ne), h = man >> shift, rem = man & ((1u << shift) - 1), half = 1u << (shift - 1);
		if (rem > half || (rem == half && (h & 1)))
			h++;
		return (uint16_t)(sign | h);
	}
	uint32_t h = ((uint32_t)ne << 10) | (man >> 13), rem = man & 0x1FFFu;
	if (rem > 0x1000u || (rem == 0x1000u && (h & 1)))
		h++;
	return (uint16_t)(sign | h);
}

static void kv_store(uint16_t* dst, const float* src, uint32_t n) {
	uint32_t i = 0;
#ifdef KV_NEON
	for (; i + 4 <= n; i += 4)
		vst1_u16(dst + i, vreinterpret_u16_f16(vcvt_f16_f32(vld1q_f32(src + i))));
#endif
	for (; i < n; i++)
		dst[i] = f2h(src[i]);
}

static float kv_dot(const float* q, const uint16_t* k, uint32_t n) {
	uint32_t i = 0;
	float d = 0.0f;
#ifdef KV_NEON
	float32x4_t a0 = vdupq_n_f32(0), a1 = vdupq_n_f32(0);
	for (; i + 8 <= n; i += 8) {
		float16x8_t h = vreinterpretq_f16_u16(vld1q_u16(k + i));
		a0 = vfmaq_f32(a0, vld1q_f32(q + i), vcvt_f32_f16(vget_low_f16(h)));
		a1 = vfmaq_f32(a1, vld1q_f32(q + i + 4), vcvt_high_f32_f16(h));
	}
	d = vaddvq_f32(vaddq_f32(a0, a1));
#endif
	for (; i < n; i++)
		d += q[i] * g_h2f[k[i]];
	return d;
}

/* one fp16 row as floats, for rows several query heads read */
static void kv_load(float* dst, const uint16_t* src, uint32_t n) {
	uint32_t i = 0;
#ifdef KV_NEON
	for (; i + 8 <= n; i += 8) {
		float16x8_t h = vreinterpretq_f16_u16(vld1q_u16(src + i));
		vst1q_f32(dst + i, vcvt_f32_f16(vget_low_f16(h)));
		vst1q_f32(dst + i + 4, vcvt_high_f32_f16(h));
	}
#endif
	for (; i < n; i++)
		dst[i] = g_h2f[src[i]];
}

/* kv_dot and kv_axpy on a row kv_load converted: same order of operations,
 * same results */
static float kvf_dot(const float* q, const float* k, uint32_t n) {
	uint32_t i = 0;
	float d = 0.0f;
#ifdef KV_NEON
	float32x4_t a0 = vdupq_n_f32(0), a1 = vdupq_n_f32(0);
	for (; i + 8 <= n; i += 8) {
		a0 = vfmaq_f32(a0, vld1q_f32(q + i), vld1q_f32(k + i));
		a1 = vfmaq_f32(a1, vld1q_f32(q + i + 4), vld1q_f32(k + i + 4));
	}
	d = vaddvq_f32(vaddq_f32(a0, a1));
#endif
	for (; i < n; i++)
		d += q[i] * k[i];
	return d;
}

static void kvf_axpy(float* o, float w, const float* v, uint32_t n) {
	uint32_t i = 0;
#ifdef KV_NEON
	for (; i + 8 <= n; i += 8) {
		vst1q_f32(o + i, vfmaq_n_f32(vld1q_f32(o + i), vld1q_f32(v + i), w));
		vst1q_f32(o + i + 4, vfmaq_n_f32(vld1q_f32(o + i + 4), vld1q_f32(v + i + 4), w));
	}
#endif
	for (; i < n; i++)
		o[i] += w * v[i];
}

/* o += w * v */
static void kv_axpy(float* o, float w, const uint16_t* v, uint32_t n) {
	uint32_t i = 0;
#ifdef KV_NEON
	for (; i + 8 <= n; i += 8) {
		float16x8_t h = vreinterpretq_f16_u16(vld1q_u16(v + i));
		vst1q_f32(o + i, vfmaq_n_f32(vld1q_f32(o + i), vcvt_f32_f16(vget_low_f16(h)), w));
		vst1q_f32(o + i + 4, vfmaq_n_f32(vld1q_f32(o + i + 4), vcvt_high_f32_f16(h), w));
	}
#endif
	for (; i < n; i++)
		o[i] += w * g_h2f[v[i]];
}

/* --profile: where forward time goes (microseconds) */
int g_profile;
int g_prefetch;
#define PREFETCH_ROWS 4
static uint64_t g_t_quant, g_t_matmul, g_t_attn, g_t_total;
#define PROF_START() uint64_t _pt = g_profile ? plat_us() : 0
#define PROF_ADD(v) do { if (g_profile) (v) += plat_us() - _pt; } while (0)

void model_profile_print(void) {
	if (!g_profile || !g_t_total)
		return;
	uint64_t other = g_t_total - g_t_quant - g_t_matmul - g_t_attn;
	out_printf("[profile] forward %llu ms: matmul %llu%%, attention %llu%%, quantize x %llu%%, other %llu%%\n",
		(unsigned long long)(g_t_total / 1000), (unsigned long long)(g_t_matmul * 100 / g_t_total),
		(unsigned long long)(g_t_attn * 100 / g_t_total), (unsigned long long)(g_t_quant * 100 / g_t_total),
		(unsigned long long)(other * 100 / g_t_total));
}

/* the generic counter is readable at EL0: no syscall in the spin loop */
static inline uint64_t idle_now_us(void) {
#if defined(__aarch64__)
	uint64_t c, f;
	__asm__ volatile("mrs %0, cntvct_el0" : "=r"(c));
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return c / f * 1000000u + c % f * 1000000u / f;
#else
	return plat_us();
#endif
}

static inline void cpu_relax(void) {
#if defined(__aarch64__)
	__asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#endif
}

typedef struct Mat {
	uint32_t type;
	uint64_t off, rows, cols, rb;
} Mat;

typedef struct Layer {
	Mat q, k, v, o, gate, up, down;
	float* attn_norm;
	float* ffn_norm;
	float *bq, *bk, *bv;   /* qwen2 attention biases, NULL otherwise */
	float *qn, *kn;        /* qwen3 per-head q/k norms [hs], NULL otherwise */
	uint64_t lo, hi;     /* byte range of the layer's tensors */
	int pinned;          /* inside the permanently pinned/mapped prefix */
} Layer;

struct Model;
typedef void (*JobFn)(struct Model* m, int part, int parts);

typedef struct Pool {
	int workers;
	pthread_t th[MAX_THREADS];
	uint32_t gen;
	uint32_t done;
	int quit;
	JobFn fn;
	uint64_t next;   /* matmul: next unclaimed row */
	uint64_t chunk;  /* matmul: rows per claim */
} Pool;

struct Model {
	Src* src;
	const GGUF* g;
	uint32_t dim, hidden, nh, nkv, hs, kvd, qd, nl, vocab, ctx, rope_dim, max_in;
	int rope_neox;
	float eps;
	Layer* L;
	Mat emb, out;
	float* out_norm;
	uint64_t out_lo, out_hi;

	int acc;
	uint8_t* data;            /* ACC_RESIDENT: tensor data from data_off */
	uint64_t data_off, data_len;
	const uint8_t* map_base;  /* mapped modes: byte X of the file at map_base + X */
	uint64_t pin_lo, pin_hi;  /* permanent prefix (mapped in ACC_WINDOW, pinned in ACC_STREAM) */
	uint64_t win_lo, win_hi;  /* ACC_WINDOW: currently mapped layer range */
	int hints;                /* store smaller than the model: prefetch/cold hints */
	int head_stage;           /* ACC_WINDOW: the output head can't be pinned next to the prefix */
	uint8_t* stage;
	uint64_t stage_cap;

	/* activations, [MAX_B][...] */
	float *x, *xb, *xb2, *hb, *hb2, *q, *k, *v, *xl, *logits;
	uint16_t *kc, *vc;
	float *inv_freq, *rc, *rs, *att;
	int8_t* xq;
	float *xd, *xs;
	uint8_t* row;
	QScratch scr[MAX_THREADS + 1];

	/* a part of the model (split across devices): layers [l0, l1), plus the
	 * token embedding and output head when ends is set. Only those file
	 * ranges are mapped (runs[], merged), and the KV cache holds only
	 * those layers. A whole model is l0 = 0, l1 = nl, ends = 1, part = 0 */
	uint32_t l0, l1;
	int ends, part;
	uint64_t* runs;   /* [nruns][2]: lo, hi */
	uint32_t nruns;
	/* the head of a split: after its own layers the hidden states go to
	 * the next device and come back processed (stage.c) */
	int (*remote)(void* ctx, float* x, int n, int pos);
	void* remote_ctx;

	/* the current job (written by the main thread before publishing) */
	const Mat* jW;
	const uint8_t* jp;
	uint64_t jrows, jr0, jn;
	const float* jx;
	float* jout;
	int jpos;

	Pool pool;
};

/* ---- weight access ---- */

static int in_range(uint64_t lo, uint64_t hi, uint64_t a, uint64_t b) { return hi > lo && a >= lo && b <= hi; }

/* the whole matrix, if it is addressable without a copy */
static const uint8_t* mat_direct(Model* m, const Mat* W) {
	uint64_t a = W->off, b = W->off + W->rows * W->rb;
	switch (m->acc) {
	case ACC_RESIDENT: return m->data + (a - m->data_off);
	case ACC_MAPPED: return m->map_base + a;
	case ACC_WINDOW:
		if (in_range(m->pin_lo, m->pin_hi, a, b) || in_range(m->win_lo, m->win_hi, a, b))
			return m->map_base + a;
		return NULL;
	default: return NULL;
	}
}

static const uint8_t* row_ptr(Model* m, const Mat* W, uint64_t r, uint8_t* buf) {
	const uint8_t* d = mat_direct(m, W);
	if (d)
		return d + r * W->rb;
	return src_read(m->src, W->off + r * W->rb, buf, W->rb) ? NULL : buf;
}

/* ACC_WINDOW: map [lo, hi) for the layer about to run (falls back to the
 * stage if the cache can't take it right now) */
int g_trace;
static uint64_t g_trace_t0;
#define TRACE_S() ((unsigned long long)((plat_us() - g_trace_t0) / 1000000))

static void window_open(Model* m, uint64_t lo, uint64_t hi) {
	if (m->acc != ACC_WINDOW || in_range(m->pin_lo, m->pin_hi, lo, hi))
		return;
	uint64_t t0 = g_trace ? plat_us() : 0;
	if (src_map(m->src, lo, hi - lo)) {
		m->win_lo = lo;
		m->win_hi = hi;
	}
	if (g_trace)
		out_printf("[trace %llus] map %llu MiB at %llu MiB: %s in %llu ms\n", TRACE_S(), (unsigned long long)((hi - lo) >> 20),
			(unsigned long long)(lo >> 20), m->win_hi ? "mapped" : "FAILED (stage)", (unsigned long long)((plat_us() - t0) / 1000));
}

static void window_close(Model* m) {
	if (m->win_hi) {
		src_unmap(m->src, m->win_lo, m->win_hi - m->win_lo);
		src_cold(m->src, m->win_lo, m->win_hi - m->win_lo);
		m->win_lo = m->win_hi = 0;
	}
}

/* ---- the pool ---- */

typedef struct WorkerArg {
	Model* m;
	int part;
} WorkerArg;

static WorkerArg g_wargs[MAX_THREADS];

static void* pool_worker(void* arg) {
	WorkerArg* wa = (WorkerArg*)arg;
	Pool* pl = &wa->m->pool;
	/* not a load of gen: the first job may already be published when this
	 * thread first runs, and reading it here would skip that job and leave
	 * the main thread waiting forever. No job exists before the pool
	 * starts, so every worker begins at generation 0 */
	uint32_t seen = 0;
	plat_bind_thread(wa->part);
	for (;;) {
		uint32_t spins = 0, g;
		uint64_t idle0 = idle_now_us();
		while ((g = __atomic_load_n(&pl->gen, __ATOMIC_ACQUIRE)) == seen) {
			cpu_relax();
			if ((++spins & 1023u) == 0 && idle_now_us() - idle0 > IDLE_US)
				plat_sleep_ms(1);
		}
		seen = g;
		if (__atomic_load_n(&pl->quit, __ATOMIC_ACQUIRE))
			break;
		pl->fn(wa->m, wa->part, pl->workers + 1);
		__atomic_fetch_add(&pl->done, 1, __ATOMIC_RELEASE);
	}
	return NULL;
}

static void run_job(Model* m, JobFn fn, uint64_t work) {
	Pool* pl = &m->pool;
	if (!pl->workers || work < PAR_MIN_WORK) {
		fn(m, 0, 1);
		return;
	}
	pl->fn = fn;
	__atomic_store_n(&pl->done, 0, __ATOMIC_RELAXED);
	__atomic_fetch_add(&pl->gen, 1, __ATOMIC_RELEASE);
	fn(m, 0, pl->workers + 1);
	while (__atomic_load_n(&pl->done, __ATOMIC_ACQUIRE) < (uint32_t)pl->workers)
		cpu_relax();
}

static void pool_start(Model* m, int threads) {
	Pool* pl = &m->pool;
	pl->gen = 0;   /* workers assume it */
	int want = threads - 1;
	if (want > MAX_THREADS)
		want = MAX_THREADS;
	for (int i = 0; i < want; i++) {
		g_wargs[i].m = m;
		g_wargs[i].part = i + 1;
		if (pthread_create(&pl->th[i], NULL, pool_worker, &g_wargs[i]) != 0)
			break;
		pl->workers++;
	}
}

static void pool_stop(Model* m) {
	Pool* pl = &m->pool;
	if (!pl->workers)
		return;
	__atomic_store_n(&pl->quit, 1, __ATOMIC_RELEASE);
	__atomic_fetch_add(&pl->gen, 1, __ATOMIC_RELEASE);
	for (int i = 0; i < pl->workers; i++)
		pthread_join(pl->th[i], NULL);
	pl->workers = 0;
}

/* ---- matmul: out[b][r0 + i] = W[r0 + i] . x[b] for one block of rows ---- */

/* threads claim blocks of rows: a core that is interrupted or slower
 * takes fewer blocks instead of holding the join up */
static void job_matmul(Model* m, int part, int parts) {
	(void)parts;
	const Mat* W = m->jW;
	Pool* pl = &m->pool;
	QScratch* sc = &m->scr[part];
	uint64_t xs_stride = m->max_in / 32;
	int fused = m->jn == 1 ? quant_fused(W->type) : -1;
	for (;;) {
		uint64_t a = __atomic_fetch_add(&pl->next, pl->chunk, __ATOMIC_RELAXED);
		if (a >= m->jrows)
			break;
		uint64_t b = a + pl->chunk < m->jrows ? a + pl->chunk : m->jrows;
		for (uint64_t i = a; i < b; i++) {
			const uint8_t* w = m->jp + i * W->rb;
			if (g_prefetch && i + PREFETCH_ROWS < m->jrows) {
				const uint8_t* f = w + PREFETCH_ROWS * W->rb;
				for (uint64_t o = 0; o < W->rb; o += 64)
					__builtin_prefetch(f + o, 0, 0);
			}
			/* one token: read the packed row in place; a batch unpacks it once */
			int mode = fused >= 0 ? fused : quant_prepare(W->type, w, W->cols, sc);
			for (uint64_t t = 0; t < m->jn; t++) {
				QVec v = { m->jx + t * W->cols, m->xq + t * m->max_in, m->xd + t * xs_stride, m->xs + t * xs_stride };
				m->jout[t * W->rows + m->jr0 + i] = quant_dot(mode, w, sc, &v, W->cols);
			}
		}
	}
}

/* ---- --bench: memory bandwidth ---- */

/* reads the output projection where it already sits in RAM: the same
 * memory, mapping and page size generation reads, and no extra allocation */
static const uint8_t* g_bw;
static uint64_t g_bw_len;
static uint64_t g_bw_sink;   /* keeps the reads from being optimised away */

static void job_bw(Model* m, int part, int parts) {
	(void)m;
	uint64_t a = g_bw_len * (uint64_t)part / (uint64_t)parts / 64 * 64;
	uint64_t b = g_bw_len * (uint64_t)(part + 1) / (uint64_t)parts / 64 * 64;
	const uint64_t* p = (const uint64_t*)(const void*)(g_bw + a);
	uint64_t n = (b - a) / 8, s0 = 0, s1 = 0, s2 = 0, s3 = 0;
	for (uint64_t i = 0; i + 8 <= n; i += 8) {
		s0 += p[i] + p[i + 4];
		s1 += p[i + 1] + p[i + 5];
		s2 += p[i + 2] + p[i + 6];
		s3 += p[i + 3] + p[i + 7];
	}
	__atomic_fetch_add(&g_bw_sink, s0 + s1 + s2 + s3, __ATOMIC_RELAXED);
}

int model_bw_probe(Model* m, uint64_t* mbs_one, uint64_t* mbs_all) {
	if (!m->ends)
		return -1;   /* a worker has no output head mapped */
	g_bw = mat_direct(m, &m->out);
	g_bw_len = m->out.rows * m->out.rb / 64 * 64;
	if (!g_bw || g_bw_len < (1u << 20))
		return -1;
	for (int pass = 0; pass < 2; pass++) {
		uint64_t best = (uint64_t)-1;
		for (int r = 0; r < 3; r++) {
			uint64_t t0 = plat_us();
			if (pass == 0)
				job_bw(m, 0, 1);
			else
				run_job(m, job_bw, (uint64_t)-1);
			uint64_t dt = plat_us() - t0;
			if (dt < best)
				best = dt;
		}
		uint64_t mbs = best ? (g_bw_len >> 10) * 1000000ull / best >> 10 : 0;
		*(pass == 0 ? mbs_one : mbs_all) = mbs;
	}
	return 0;
}

uint64_t model_token_bytes(Model* m) {
	uint64_t b = m->ends ? m->out.rows * m->out.rb : 0;
	for (uint32_t l = m->l0; l < m->l1; l++) {
		const Layer* L = &m->L[l];
		b += L->q.rows * L->q.rb + L->k.rows * L->k.rb + L->v.rows * L->v.rb + L->o.rows * L->o.rb +
			L->gate.rows * L->gate.rb + L->up.rows * L->up.rb + L->down.rows * L->down.rb;
	}
	return b;
}

/* out[t][rows] = W . x[t][cols] for t < n */
static int matmul(Model* m, float* out, const float* x, const Mat* W, uint64_t n) {
	PROF_START();
	if (W->type != GT_F32 && W->type != GT_F16 && W->type != GT_BF16)
		for (uint64_t t = 0; t < n; t++)
			quant_x(x + t * W->cols, W->cols, m->xq + t * m->max_in, m->xd + t * (m->max_in / 32),
				m->xs + t * (m->max_in / 32));
	PROF_ADD(g_t_quant);
	if (g_profile)
		_pt = plat_us();
	const uint8_t* direct = mat_direct(m, W);
	uint64_t per = direct ? W->rows : m->stage_cap / W->rb;
	for (uint64_t r0 = 0; r0 < W->rows; r0 += per) {
		uint64_t rows = W->rows - r0 < per ? W->rows - r0 : per;
		const uint8_t* p = direct ? direct + r0 * W->rb : NULL;
		if (!p) {
			if (src_read(m->src, W->off + r0 * W->rb, m->stage, rows * W->rb))
				return -1;
			p = m->stage;
			if (g_trace && !(r0 % (per * 32)))
				out_printf("[trace %llus] stage at row %llu of %llu\n", TRACE_S(), (unsigned long long)r0,
					(unsigned long long)W->rows);
		}
		m->jW = W;
		m->jp = p;
		m->jrows = rows;
		m->jr0 = r0;
		m->jn = n;
		m->jx = x;
		m->jout = out;
		/* about 8 claims per thread, at least 16 rows (64 B of output) */
		uint64_t ch = rows / ((uint64_t)(m->pool.workers + 1) * 8);
		m->pool.chunk = ch < 16 ? 16 : ch;
		m->pool.next = 0;
		run_job(m, job_matmul, rows * W->cols * n);
	}
	PROF_ADD(g_t_matmul);
	return 0;
}

/* ---- attention over (token, head) pairs ---- */

/* layer l's attention: token t (position jpos + t) attends 0..jpos + t,
 * output head h into xb[t] */
/* work goes out per (token, kv head): the query heads sharing a kv head
 * (grouped query attention) run together, so each K and V row is read from
 * memory once instead of once per query head */
static void job_attention(Model* m, int part, int parts) {
	uint64_t pairs = m->jn * m->nkv;
	uint64_t a = pairs * (uint64_t)part / (uint64_t)parts, b = pairs * (uint64_t)(part + 1) / (uint64_t)parts;
	uint32_t hs = m->hs, kvd = m->kvd, kv_mul = m->nh / m->nkv;
	uint64_t loff = m->jr0;   /* layer offset into the KV cache */
	float inv = 1.0f / xm_sqrtf((float)hs);
	float* att = m->att + (uint64_t)part * m->ctx * kv_mul;
	for (uint64_t p = a; p < b; p++) {
		uint64_t t = p / m->nkv;
		uint32_t g = (uint32_t)(p % m->nkv);
		int pos = m->jpos + (int)t;
		const float* q = m->q + t * m->qd + (uint64_t)g * kv_mul * hs;
		uint64_t kvh = (uint64_t)g * hs;
		float row[KV_ROW_MAX];
		for (int s = 0; s <= pos; s++) {
			const uint16_t* k = m->kc + loff + (uint64_t)s * kvd + kvh;
			if (kv_mul == 1) {
				att[s] = kv_dot(q, k, hs) * inv;
				continue;
			}
			kv_load(row, k, hs);
			for (uint32_t j = 0; j < kv_mul; j++)
				att[(uint64_t)j * m->ctx + s] = kvf_dot(q + j * hs, row, hs) * inv;
		}
		for (uint32_t j = 0; j < kv_mul; j++)
			xm_softmax(att + (uint64_t)j * m->ctx, (uint32_t)pos + 1);
		float* o = m->xb + t * m->qd + (uint64_t)g * kv_mul * hs;
		memset(o, 0, (uint64_t)kv_mul * hs * 4);
		for (int s = 0; s <= pos; s++) {
			const uint16_t* v = m->vc + loff + (uint64_t)s * kvd + kvh;
			if (kv_mul == 1) {
				kv_axpy(o, att[s], v, hs);
				continue;
			}
			kv_load(row, v, hs);
			for (uint32_t j = 0; j < kv_mul; j++)
				kvf_axpy(o + j * hs, att[(uint64_t)j * m->ctx + s], row, hs);
		}
	}
}

/* ---- small ops ---- */

static void rmsnorm(float* o, const float* x, const float* w, uint32_t n, float eps) {
	float ss = 0.0f;
	for (uint32_t i = 0; i < n; i++)
		ss += x[i] * x[i];
	float scale = 1.0f / xm_sqrtf(ss / (float)n + eps);
	for (uint32_t i = 0; i < n; i++)
		o[i] = x[i] * scale * w[i];
}

/* adjacent pairs (llama.cpp rope type NORM) over the first rope_dim dims */
static void rope(Model* m, float* v, uint32_t heads, uint64_t t) {
	const float* c = m->rc + t * (m->rope_dim / 2);
	const float* s = m->rs + t * (m->rope_dim / 2);
	for (uint32_t h = 0; h < heads; h++) {
		float* p = v + h * m->hs;
		if (m->rope_neox) {
			uint32_t hr = m->rope_dim / 2;
			for (uint32_t i = 0; i < hr; i++) {
				float a = p[i], b = p[i + hr];
				p[i] = a * c[i] - b * s[i];
				p[i + hr] = a * s[i] + b * c[i];
			}
			continue;
		}
		for (uint32_t i = 0; i < m->rope_dim; i += 2) {
			float a = p[i], b = p[i + 1];
			p[i] = a * c[i / 2] - b * s[i / 2];
			p[i + 1] = a * s[i / 2] + b * c[i / 2];
		}
	}
}

static void add_bias(float* x, const float* b, uint32_t n) {
	for (uint32_t i = 0; i < n; i++)
		x[i] += b[i];
}

/* ---- setup ---- */

#define FAIL(...) do { snprintf(err, (size_t)errlen, __VA_ARGS__); goto fail; } while (0)

static int map_mat(const GGUF* g, const char* name, uint64_t rows, uint64_t cols, Mat* M, char* err, int errlen) {
	const GTensor* t = gguf_find(g, name);
	if (!t) {
		snprintf(err, (size_t)errlen, "missing tensor %s", name);
		return -1;
	}
	if (t->ne[0] != cols || t->ne[1] != rows || t->ne[2] != 1 || t->ne[3] != 1) {
		snprintf(err, (size_t)errlen, "tensor %s has shape %llux%llu, expected %llux%llu", name,
			(unsigned long long)t->ne[0], (unsigned long long)t->ne[1],
			(unsigned long long)cols, (unsigned long long)rows);
		return -1;
	}
	uint64_t rb = quant_row_bytes(t->type, cols);
	if (!rb) {
		snprintf(err, (size_t)errlen, "tensor %s: type %s is not supported", name, quant_name(t->type));
		return -1;
	}
	M->type = t->type;
	M->off = t->off;
	M->rows = rows;
	M->cols = cols;
	M->rb = rb;
	return 0;
}

static float* load_vec(Model* m, const char* name, uint64_t n, char* err, int errlen) {
	const GTensor* t = gguf_find(m->g, name);
	uint64_t bytes = t ? quant_row_bytes(t->type, n) : 0;
	if (!t || t->ne[0] != n || t->ne[1] != 1 || !bytes) {
		snprintf(err, (size_t)errlen, "missing or unsupported vector %s", name);
		return NULL;
	}
	uint8_t* raw = (uint8_t*)malloc(bytes);
	float* v = (float*)malloc(n * sizeof(float));
	if (!raw || !v || src_read(m->src, t->off, raw, bytes)) {
		snprintf(err, (size_t)errlen, "cannot read %s", name);
		free(raw);
		free(v);
		return NULL;
	}
	quant_dequant(t->type, raw, v, n, &m->scr[0]);
	free(raw);
	return v;
}

static void span(uint64_t* lo, uint64_t* hi, const Mat* M) {
	if (M->off < *lo)
		*lo = M->off;
	if (M->off + M->rows * M->rb > *hi)
		*hi = M->off + M->rows * M->rb;
}

static void* zalloc(uint64_t n, uint64_t* total) {
	*total += n;
	return calloc(1, n ? n : 1);
}

/* the layers that come first in the file, up to `budget` bytes, as one
 * range. File order, not layer order: converters may sort tensor names
 * (blk.10 before blk.2). Insertion sort: a few dozen layers */
static uint32_t prefix_layers(Model* m, uint64_t budget, uint64_t* lo_out, uint64_t* hi_out, uint32_t* ord) {
	for (uint32_t i = 0; i < m->nl; i++) {
		uint32_t j = i;
		while (j && m->L[ord[j - 1]].lo > m->L[i].lo) {
			ord[j] = ord[j - 1];
			j--;
		}
		ord[j] = i;
	}
	uint64_t lo = m->L[ord[0]].lo, hi = lo;
	uint32_t k = 0;
	while (k < m->nl && m->L[ord[k]].hi - lo <= budget) {
		if (m->L[ord[k]].hi > hi)
			hi = m->L[ord[k]].hi;
		k++;
	}
	*lo_out = lo;
	*hi_out = hi;
	return k;
}

/* a part: map the file ranges of layers [l0, l1) (and the ends), merged
 * where they touch, all at the store's one base address */
static int map_part(Model* m, uint64_t budget, char* err, int errlen) {
	uint32_t cap = (m->l1 - m->l0) + 2;
	uint64_t* r = (uint64_t*)calloc((size_t)cap * 2, sizeof(uint64_t));
	if (!r) {
		snprintf(err, (size_t)errlen, "out of memory");
		return -1;
	}
	uint32_t n = 0;
	for (uint32_t l = m->l0; l < m->l1; l++) {
		r[n * 2] = m->L[l].lo;
		r[n * 2 + 1] = m->L[l].hi;
		n++;
	}
	if (m->ends) {
		uint64_t lo = m->emb.off, hi = m->emb.off + m->emb.rows * m->emb.rb;
		r[n * 2] = lo;
		r[n * 2 + 1] = hi;
		n++;
		if (m->out.off != m->emb.off) {   /* not tied */
			r[n * 2] = m->out_lo;
			r[n * 2 + 1] = m->out_hi;
			n++;
		}
	}
	/* sort by start, then merge ranges that touch or nearly touch (the
	 * small norm vectors between two layers come along) */
	for (uint32_t i = 1; i < n; i++)
		for (uint32_t j = i; j > 0 && r[(j - 1) * 2] > r[j * 2]; j--) {
			uint64_t a = r[j * 2], b = r[j * 2 + 1];
			r[j * 2] = r[(j - 1) * 2];
			r[j * 2 + 1] = r[(j - 1) * 2 + 1];
			r[(j - 1) * 2] = a;
			r[(j - 1) * 2 + 1] = b;
		}
	uint32_t k = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (k && r[i * 2] <= r[(k - 1) * 2 + 1] + (1u << 20)) {
			if (r[i * 2 + 1] > r[(k - 1) * 2 + 1])
				r[(k - 1) * 2 + 1] = r[i * 2 + 1];
			continue;
		}
		r[k * 2] = r[i * 2];
		r[k * 2 + 1] = r[i * 2 + 1];
		k++;
	}
	uint64_t total = 0;
	for (uint32_t i = 0; i < k; i++)
		total += r[i * 2 + 1] - r[i * 2];
	if (!budget || total > budget) {
		snprintf(err, (size_t)errlen, budget ? "layers %u-%u need %llu MiB, the weight cache can map %llu MiB"
											 : "a split needs the weight store's zero copy mapping",
			m->l0, m->l1 - 1, (unsigned long long)(total >> 20), (unsigned long long)(budget >> 20));
		free(r);
		return -1;
	}
	for (uint32_t i = 0; i < k; i++) {
		const uint8_t* p = src_map(m->src, r[i * 2], r[i * 2 + 1] - r[i * 2]);
		if (!p) {
			for (uint32_t j = 0; j < i; j++)
				src_unmap(m->src, r[j * 2], r[j * 2 + 1] - r[j * 2]);
			snprintf(err, (size_t)errlen, "could not map layers %u-%u", m->l0, m->l1 - 1);
			free(r);
			return -1;
		}
		m->map_base = p - r[i * 2];
	}
	m->runs = r;
	m->nruns = k;
	m->acc = ACC_MAPPED;
	m->data_len = total;
	return 0;
}

static Model* model_open_impl(Src* src, GGUF* g, int mode, uint32_t ctx, int threads, uint32_t l0, uint32_t l1,
							  int ends, char* err, int errlen);

Model* model_open(Src* src, GGUF* g, int mode, uint32_t ctx, int threads, char* err, int errlen) {
	return model_open_impl(src, g, mode, ctx, threads, 0, g->n_layers, 1, err, errlen);
}

Model* model_open_part(Src* src, GGUF* g, uint32_t ctx, int threads, uint32_t l0, uint32_t l1, int ends, char* err,
					   int errlen) {
	/* l0 == l1 with ends: no layers here, only the embedding and output
	 * head (another device runs every layer, STAGE_REMOTE) */
	if (l0 > l1 || (l0 == l1 && !ends) || l1 > g->n_layers) {
		snprintf(err, (size_t)errlen, "bad layer range %u-%u of %u", l0, l1, g->n_layers);
		return NULL;
	}
	return model_open_impl(src, g, MODE_MAP, ctx, threads, l0, l1, ends, err, errlen);
}

static Model* model_open_impl(Src* src, GGUF* g, int mode, uint32_t ctx, int threads, uint32_t l0, uint32_t l1,
							  int ends, char* err, int errlen) {
	quant_init();
	Model* m = (Model*)calloc(1, sizeof(Model));
	if (!m) {
		snprintf(err, (size_t)errlen, "out of memory");
		return NULL;
	}
	m->src = src;
	m->g = g;
	m->dim = g->dim;
	m->hidden = g->hidden;
	m->nh = g->n_heads;
	m->nkv = g->n_kv_heads;
	m->hs = g->head_dim;
	m->kvd = m->nkv * m->hs;
	m->qd = m->nh * m->hs;   /* query / attention output width, dim for llama */
	m->nl = g->n_layers;
	m->l0 = l0;
	m->l1 = l1;
	m->ends = ends;
	m->part = l0 > 0 || l1 < m->nl || !ends;
	m->vocab = g->vocab;
	m->rope_dim = g->rope_dim;
	m->rope_neox = g->rope_neox;
	m->eps = g->eps;
	m->max_in = m->hidden > m->dim ? m->hidden : m->dim;
	if (m->qd > m->max_in)
		m->max_in = m->qd;
	m->ctx = ctx && ctx < g->ctx ? ctx : g->ctx;
	if (!m->ctx)
		m->ctx = ctx ? ctx : 512;
	if (m->hs % 2)
		FAIL("head size must be even");
	/* block sizes are checked per tensor (map_mat): quantized tensors need
	 * their width to be a multiple of the block, F32/F16 do not */

	for (int i = 0; i <= MAX_THREADS; i++)
		if (quant_scratch_init(&m->scr[i], m->max_in > m->dim ? m->max_in : m->dim))
			FAIL("out of memory");

	char name[64];
	if (map_mat(g, "token_embd.weight", m->vocab, m->dim, &m->emb, err, errlen))
		goto fail;
	if (gguf_find(g, "output.weight")) {
		if (map_mat(g, "output.weight", m->vocab, m->dim, &m->out, err, errlen))
			goto fail;
	} else {
		m->out = m->emb;   /* tied embeddings */
	}
	if (!(m->out_norm = load_vec(m, "output_norm.weight", m->dim, err, errlen)))
		goto fail;
	m->L = (Layer*)calloc(m->nl, sizeof(Layer));
	if (!m->L)
		FAIL("out of memory");
	for (uint32_t l = 0; l < m->nl; l++) {
		Layer* L = &m->L[l];
#define MAT(field, nm, r, c) \
		snprintf(name, sizeof(name), "blk.%u." nm ".weight", l); \
		if (map_mat(g, name, r, c, &L->field, err, errlen)) goto fail;
		MAT(q, "attn_q", m->qd, m->dim)
		MAT(k, "attn_k", m->kvd, m->dim)
		MAT(v, "attn_v", m->kvd, m->dim)
		MAT(o, "attn_output", m->dim, m->qd)
		MAT(gate, "ffn_gate", m->hidden, m->dim)
		MAT(up, "ffn_up", m->hidden, m->dim)
		MAT(down, "ffn_down", m->dim, m->hidden)
#undef MAT
		/* another device's layer: its norms would pull its chunks in here */
		if (l < m->l0 || l >= m->l1)
			continue;
		snprintf(name, sizeof(name), "blk.%u.attn_norm.weight", l);
		if (!(L->attn_norm = load_vec(m, name, m->dim, err, errlen)))
			goto fail;
		snprintf(name, sizeof(name), "blk.%u.ffn_norm.weight", l);
		if (!(L->ffn_norm = load_vec(m, name, m->dim, err, errlen)))
			goto fail;
		snprintf(name, sizeof(name), "blk.%u.attn_q.bias", l);
		if (gguf_find(g, name)) {
			if (!(L->bq = load_vec(m, name, m->qd, err, errlen)))
				goto fail;
			snprintf(name, sizeof(name), "blk.%u.attn_k.bias", l);
			if (!(L->bk = load_vec(m, name, m->kvd, err, errlen)))
				goto fail;
			snprintf(name, sizeof(name), "blk.%u.attn_v.bias", l);
			if (!(L->bv = load_vec(m, name, m->kvd, err, errlen)))
				goto fail;
		}
		snprintf(name, sizeof(name), "blk.%u.attn_q_norm.weight", l);
		if (gguf_find(g, name)) {
			if (!(L->qn = load_vec(m, name, m->hs, err, errlen)))
				goto fail;
			snprintf(name, sizeof(name), "blk.%u.attn_k_norm.weight", l);
			if (!(L->kn = load_vec(m, name, m->hs, err, errlen)))
				goto fail;
		}
		L->lo = (uint64_t)-1;
		L->hi = 0;
		span(&L->lo, &L->hi, &L->q);
		span(&L->lo, &L->hi, &L->k);
		span(&L->lo, &L->hi, &L->v);
		span(&L->lo, &L->hi, &L->o);
		span(&L->lo, &L->hi, &L->gate);
		span(&L->lo, &L->hi, &L->up);
		span(&L->lo, &L->hi, &L->down);
	}
	m->out_lo = (uint64_t)-1;
	m->out_hi = 0;
	span(&m->out_lo, &m->out_hi, &m->out);

	/* activations and the KV cache */
	uint64_t act = 0, half = m->rope_dim / 2 + 1;
	uint64_t kv = (uint64_t)(m->l1 - m->l0) * m->ctx * m->kvd;
	m->x = (float*)zalloc((uint64_t)MAX_B * m->dim * 4, &act);
	m->xb = (float*)zalloc((uint64_t)MAX_B * (m->qd > m->dim ? m->qd : m->dim) * 4, &act);
	m->xb2 = (float*)zalloc((uint64_t)MAX_B * m->dim * 4, &act);
	m->q = (float*)zalloc((uint64_t)MAX_B * m->qd * 4, &act);
	m->k = (float*)zalloc((uint64_t)MAX_B * m->kvd * 4, &act);
	m->v = (float*)zalloc((uint64_t)MAX_B * m->kvd * 4, &act);
	m->hb = (float*)zalloc((uint64_t)MAX_B * m->hidden * 4, &act);
	m->hb2 = (float*)zalloc((uint64_t)MAX_B * m->hidden * 4, &act);
	m->xl = (float*)zalloc((uint64_t)MODEL_SPEC_BATCH * m->dim * 4, &act);
	m->logits = (float*)zalloc((uint64_t)MODEL_SPEC_BATCH * m->vocab * 4, &act);
	m->att = (float*)zalloc((uint64_t)(MAX_THREADS + 1) * m->ctx * (m->nh / m->nkv) * 4, &act);
	m->inv_freq = (float*)zalloc(half * 4, &act);
	m->rc = (float*)zalloc((uint64_t)MAX_B * half * 4, &act);
	m->rs = (float*)zalloc((uint64_t)MAX_B * half * 4, &act);
	m->xq = (int8_t*)zalloc((uint64_t)MAX_B * m->max_in, &act);
	m->xd = (float*)zalloc((uint64_t)MAX_B * (m->max_in / 32) * 4, &act);
	m->xs = (float*)zalloc((uint64_t)MAX_B * (m->max_in / 32) * 4, &act);
	m->row = (uint8_t*)zalloc(m->emb.rb, &act);
	m->kc = (uint16_t*)zalloc(kv * 2, &act);
	m->vc = (uint16_t*)zalloc(kv * 2, &act);
	if (!m->x || !m->xb || !m->xb2 || !m->q || !m->k || !m->v || !m->hb || !m->hb2 || !m->xl ||
		!m->logits || !m->att || !m->inv_freq || !m->rc || !m->rs || !m->xq || !m->xd || !m->xs ||
		!m->row || !m->kc || !m->vc)
		FAIL("out of memory for activations/KV cache (%llu KiB); try a smaller -c",
			(unsigned long long)(act >> 10));
	double lb = xm_log((double)g->rope_base);
	for (uint32_t j = 0; j < m->rope_dim / 2; j++)
		m->inv_freq[j] = (float)xm_exp(-(2.0 * j / m->rope_dim) * lb);
	/* Llama 3.1/3.2 long-context rope scaling: one factor per frequency */
	if (gguf_find(g, "rope_freqs.weight")) {
		float* ff = load_vec(m, "rope_freqs.weight", m->rope_dim / 2, err, errlen);
		if (!ff)
			goto fail;
		for (uint32_t j = 0; j < m->rope_dim / 2; j++)
			if (ff[j] > 0)
				m->inv_freq[j] /= ff[j];
		free(ff);
	}

	/* ---- how the weights are reached ---- */
	m->data_off = g->data_off;
	m->data_len = g->data_end - g->data_off;
	uint64_t budget = src_pin_budget(src);   /* 0: no zero copy (files, old kernels) */
	int want_map = budget && (mode == MODE_AUTO || mode == MODE_MAP);
	if (mode == MODE_MAP && !budget)
		FAIL("-m needs a weight store (/dev/wstoreN) that supports mapping");
	m->acc = -1;
	if (m->part) {
		/* only this part's layers, mapped zero copy */
		if (map_part(m, budget, err, errlen))
			goto fail;
		if (m->l1 > m->l0)
			out_printf("[llm] layers %u-%u%s mapped from the kernel weight cache (zero copy): %llu MiB\n", m->l0,
				m->l1 - 1, m->ends ? " + embedding and output head" : "", (unsigned long long)(m->data_len >> 20));
		else
			out_printf("[llm] embedding and output head only (another device runs the layers): %llu MiB\n",
				(unsigned long long)(m->data_len >> 20));
	}
	if (m->acc < 0 && want_map && m->data_len <= budget) {
		const uint8_t* p = src_map(src, m->data_off, m->data_len);
		if (p) {
			m->acc = ACC_MAPPED;
			m->map_base = p - m->data_off;
			uint64_t blk = 0, pg = 0;
			if (src_map_layout(src, &blk, &pg) == 0)
				out_printf("[llm] weights mapped from the kernel weight cache (zero copy): %llu MiB in 2 MiB blocks, "
						   "%llu MiB in pages\n", (unsigned long long)(blk >> 20), (unsigned long long)(pg >> 20));
			else
				out_printf("[llm] weights mapped %s (zero copy)\n",
					src_is_store(src) ? "from the kernel weight cache" : "from the file with mmap");
		}
	}
	if (m->acc < 0 && want_map) {
		/* window: a prefix stays mapped, the rest one layer at a time */
		uint32_t* ord = (uint32_t*)malloc(m->nl * sizeof(uint32_t));
		if (!ord)
			FAIL("out of memory");
		uint64_t lo, hi;
		uint32_t k = prefix_layers(m, budget / 2, &lo, &hi, ord);
		const uint8_t* p = k ? src_map(src, lo, hi - lo) : NULL;
		if (!p && !k) {
			/* no prefix fits: probe that mapping works at all */
			lo = m->L[0].lo;
			hi = m->L[0].hi;
			p = src_map(src, lo, hi - lo);
		}
		if (p) {
			m->acc = ACC_WINDOW;
			m->map_base = p - lo;
			if (k) {
				m->pin_lo = lo;
				m->pin_hi = hi;
				for (uint32_t i = 0; i < k; i++)
					m->L[ord[i]].pinned = 1;
				out_printf("[llm] layers mapped from the kernel weight cache one at a time; %u of %u stay mapped (%llu MiB)\n",
					k, m->nl, (unsigned long long)((hi - lo) >> 20));
			} else {
				src_unmap(src, lo, hi - lo);
			}
			m->hints = 1;
			/* the output head is read whole for every token; if mapping it
			 * would pass the pin budget next to the pinned prefix, read it
			 * through the stage instead of asking for a mapping that fails */
			uint64_t head = m->out_hi - m->out_lo, pinned = k ? hi - lo : 0;
			if (head + pinned > budget) {
				m->head_stage = 1;
				out_printf("[llm] output head (%llu MiB) read through a stage: it does not fit the pin budget\n",
					(unsigned long long)(head >> 20));
			}
		}
		free(ord);
	}
	if (m->acc < 0 && mode == MODE_MAP)
		FAIL("could not map the weights");
	if (m->acc < 0 && (mode == MODE_RESIDENT || (mode != MODE_STREAM && m->data_len <= RESIDENT_MAX))) {
		m->data = (uint8_t*)malloc(m->data_len);
		if (!m->data)
			FAIL("out of memory for %llu MiB of weights; use -s to stream",
				(unsigned long long)(m->data_len >> 20));
		uint64_t t0 = plat_us();
		for (uint64_t o = 0; o < m->data_len; o += STAGE_BYTES) {
			uint64_t n = m->data_len - o < STAGE_BYTES ? m->data_len - o : STAGE_BYTES;
			if (src_read(src, m->data_off + o, m->data + o, n))
				FAIL("read error loading weights at %llu", (unsigned long long)(m->data_off + o));
		}
		m->acc = ACC_RESIDENT;
		out_printf("[llm] loaded %llu MiB of weights in %llu ms\n", (unsigned long long)(m->data_len >> 20),
			(unsigned long long)((plat_us() - t0) / 1000));
	}
	if (m->acc < 0) {
		m->acc = ACC_STREAM;
		/* a store that cannot hold the model: pin a prefix, hint the rest */
		uint64_t cache = 0, chunk = 0;
		if (src_is_store(src) && src_cache_info(src, &cache, &chunk) == 0 && cache && m->data_len + 4 * chunk > cache) {
			uint32_t* ord = (uint32_t*)malloc(m->nl * sizeof(uint32_t));
			if (!ord)
				FAIL("out of memory");
			uint64_t lo, hi;
			uint32_t k = prefix_layers(m, cache / 2, &lo, &hi, ord);
			if (k && src_pin(src, lo, hi - lo, 1) == 0) {
				m->pin_lo = lo;
				m->pin_hi = hi;
				for (uint32_t i = 0; i < k; i++)
					m->L[ord[i]].pinned = 1;
			}
			free(ord);
			m->hints = 1;
		}
	}
	if (m->acc == ACC_STREAM || m->acc == ACC_WINDOW) {
		m->stage_cap = STAGE_BYTES;
		uint64_t widest = m->emb.rb;
		if (m->out.rb > widest) widest = m->out.rb;
		if (m->L[0].down.rb > widest) widest = m->L[0].down.rb;
		if (widest > m->stage_cap)
			m->stage_cap = widest;
		if (!(m->stage = (uint8_t*)malloc(m->stage_cap)))
			FAIL("out of memory for the stage");
	}
	pool_start(m, threads);
	return m;
fail:
	model_close(m);
	return NULL;
}

void model_close(Model* m) {
	if (!m)
		return;
	pool_stop(m);
	window_close(m);
	if (m->part && m->runs) {
		for (uint32_t i = 0; i < m->nruns; i++)
			src_unmap(m->src, m->runs[i * 2], m->runs[i * 2 + 1] - m->runs[i * 2]);
		free(m->runs);
	} else if (m->acc == ACC_MAPPED)
		src_unmap(m->src, m->data_off, m->data_len);
	else if (m->acc == ACC_WINDOW && m->pin_hi)
		src_unmap(m->src, m->pin_lo, m->pin_hi - m->pin_lo);
	else if (m->acc == ACC_STREAM && m->pin_hi)
		src_pin(m->src, m->pin_lo, m->pin_hi - m->pin_lo, 0);
	if (m->L) {
		for (uint32_t l = 0; l < m->nl; l++) {
			free(m->L[l].attn_norm);
			free(m->L[l].ffn_norm);
			free(m->L[l].bq);
			free(m->L[l].bk);
			free(m->L[l].bv);
			free(m->L[l].qn);
			free(m->L[l].kn);
		}
		free(m->L);
	}
	free(m->out_norm);
	free(m->data);
	free(m->stage);
	free(m->x); free(m->xb); free(m->xb2); free(m->q); free(m->k); free(m->v);
	free(m->hb); free(m->hb2); free(m->xl); free(m->logits); free(m->att);
	free(m->inv_freq); free(m->rc); free(m->rs); free(m->xq); free(m->xd); free(m->xs);
	free(m->row); free(m->kc); free(m->vc);
	for (int i = 0; i <= MAX_THREADS; i++)
		quant_scratch_free(&m->scr[i]);
	free(m);
}

uint32_t model_ctx(Model* m) { return m->ctx; }
int model_is_resident(Model* m) { return m->acc == ACC_RESIDENT || m->acc == ACC_MAPPED; }

void model_print(Model* m) {
	static const char* how[] = {
		"resident in this process", "mapped from the kernel cache (zero copy)",
		"mapped layer by layer from the kernel cache", "streamed through a stage",
	};
	const GGUF* g = m->g;
	out_printf("[llm] %s: %u layers, dim %u, ffn %u, heads %u/%u (kv), vocab %u, ctx %u (of %u)\n",
		g->name[0] ? g->name : "model", m->nl, m->dim, m->hidden, m->nh, m->nkv, m->vocab, m->ctx, g->ctx);
	out_printf("[llm] %d thread%s, prompt batches of %d\n", m->pool.workers + 1, m->pool.workers ? "s" : "", MAX_B);
	out_printf("[llm] weights %s/%s/%s: %llu MiB %s, KV cache %llu KiB\n",
		quant_name(m->L[0].q.type), quant_name(m->L[0].down.type), quant_name(m->out.type),
		(unsigned long long)(m->data_len >> 20),
		m->acc == ACC_MAPPED && !src_is_store(m->src) ? "mapped from the file (mmap, zero copy)" : how[m->acc],
		(unsigned long long)((uint64_t)(m->l1 - m->l0) * m->ctx * m->kvd * 4 >> 10));
}

/* ---- forward ---- */

static float* forward_impl(Model* m, const int* tok, int n, int pos, int all_logits);
float* model_forward_batch(Model* m, const int* tok, int n, int pos) {
	if (!g_profile)
		return forward_impl(m, tok, n, pos, 0);
	uint64_t t0 = plat_us();
	float* r = forward_impl(m, tok, n, pos, 0);
	g_t_total += plat_us() - t0;
	return r;
}

float* model_forward_batch_all(Model* m, const int* tok, int n, int pos) {
	if (n < 1 || n > MODEL_SPEC_BATCH)
		return NULL;
	uint64_t t0 = g_profile ? plat_us() : 0;
	float* r = forward_impl(m, tok, n, pos, 1);
	if (g_profile)
		g_t_total += plat_us() - t0;
	return r;
}

static float* forward_impl(Model* m, const int* tok, int n, int pos, int all_logits) {
	if (n < 1 || n > MAX_B || pos < 0 || (uint64_t)pos + (uint64_t)n > m->ctx)
		return NULL;
	uint32_t dim = m->dim, kvd = m->kvd, qd = m->qd, half = m->rope_dim / 2;

	/* tok NULL: a worker, the hidden states are already in m->x */
	if (tok && !m->ends)
		return NULL;
	for (int t = 0; tok && t < n; t++) {
		if (tok[t] < 0 || (uint32_t)tok[t] >= m->vocab)
			return NULL;
		const uint8_t* er = row_ptr(m, &m->emb, (uint64_t)tok[t], m->row);
		if (!er)
			return NULL;
		quant_dequant(m->emb.type, er, m->x + (uint64_t)t * dim, dim, &m->scr[0]);
	}
	for (int t = 0; t < n; t++) {
		for (uint32_t j = 0; j < half; j++) {
			double s, c;
			xm_sincos((double)(pos + t) * (double)m->inv_freq[j], &s, &c);
			m->rc[(uint64_t)t * half + j] = (float)c;
			m->rs[(uint64_t)t * half + j] = (float)s;
		}
	}

	for (uint32_t l = m->l0; l < m->l1; l++) {
		Layer* L = &m->L[l];
		window_open(m, L->lo, L->hi);
		if (m->hints) {
			/* "I will need the next layer" while this one computes */
			if (l + 1 < m->nl) {
				if (!m->L[l + 1].pinned)
					src_prefetch(m->src, m->L[l + 1].lo, m->L[l + 1].hi - m->L[l + 1].lo);
			} else {
				src_prefetch(m->src, m->out_lo, m->out_hi - m->out_lo);
			}
		}
		for (int t = 0; t < n; t++)
			rmsnorm(m->xb + (uint64_t)t * dim, m->x + (uint64_t)t * dim, L->attn_norm, dim, m->eps);
		if (matmul(m, m->q, m->xb, &L->q, (uint64_t)n) || matmul(m, m->k, m->xb, &L->k, (uint64_t)n) ||
			matmul(m, m->v, m->xb, &L->v, (uint64_t)n))
			return NULL;
		uint64_t loff = (uint64_t)(l - m->l0) * m->ctx * kvd;
		if (L->bq)
			for (int t = 0; t < n; t++) {
				add_bias(m->q + (uint64_t)t * qd, L->bq, qd);
				add_bias(m->k + (uint64_t)t * kvd, L->bk, kvd);
				add_bias(m->v + (uint64_t)t * kvd, L->bv, kvd);
			}
		if (L->qn)
			for (int t = 0; t < n; t++) {
				for (uint32_t h = 0; h < m->nh; h++) {
					float* p = m->q + (uint64_t)t * qd + h * m->hs;
					rmsnorm(p, p, L->qn, m->hs, m->eps);
				}
				for (uint32_t h = 0; h < m->nkv; h++) {
					float* p = m->k + (uint64_t)t * kvd + h * m->hs;
					rmsnorm(p, p, L->kn, m->hs, m->eps);
				}
			}
		for (int t = 0; t < n; t++) {
			rope(m, m->q + (uint64_t)t * qd, m->nh, (uint64_t)t);
			rope(m, m->k + (uint64_t)t * kvd, m->nkv, (uint64_t)t);
			kv_store(m->kc + loff + (uint64_t)(pos + t) * kvd, m->k + (uint64_t)t * kvd, kvd);
			kv_store(m->vc + loff + (uint64_t)(pos + t) * kvd, m->v + (uint64_t)t * kvd, kvd);
		}
		/* every token's K/V is in the cache before any token attends */
		m->jn = (uint64_t)n;
		m->jr0 = loff;
		m->jpos = pos;
		{
			PROF_START();
			run_job(m, job_attention, (uint64_t)n * m->nh * (uint64_t)(pos + n) * m->hs);
			PROF_ADD(g_t_attn);
		}
		if (matmul(m, m->xb2, m->xb, &L->o, (uint64_t)n))
			return NULL;
		for (uint64_t i = 0; i < (uint64_t)n * dim; i++)
			m->x[i] += m->xb2[i];

		for (int t = 0; t < n; t++)
			rmsnorm(m->xb + (uint64_t)t * dim, m->x + (uint64_t)t * dim, L->ffn_norm, dim, m->eps);
		if (matmul(m, m->hb, m->xb, &L->gate, (uint64_t)n) || matmul(m, m->hb2, m->xb, &L->up, (uint64_t)n))
			return NULL;
		xm_silu_mul(m->hb, m->hb2, (uint64_t)n * m->hidden);
		if (matmul(m, m->xb, m->hb, &L->down, (uint64_t)n))
			return NULL;
		for (uint64_t i = 0; i < (uint64_t)n * dim; i++)
			m->x[i] += m->xb[i];
		window_close(m);
		if (m->hints && !L->pinned && m->acc == ACC_STREAM)
			src_cold(m->src, L->lo, L->hi - L->lo);
	}

	/* a split: the next device's layers, in place on m->x */
	if (m->remote && m->remote(m->remote_ctx, m->x, n, pos))
		return NULL;
	/* a worker hands its hidden states back */
	if (!m->ends)
		return m->x;

	/* normally only the last token needs logits; speculative decoding
	 * verifies every token of the batch, so it asks for all of them */
	int nl = all_logits ? n : 1;
	for (int t = 0; t < nl; t++)
		rmsnorm(m->xl + (uint64_t)t * dim, m->x + (uint64_t)(n - nl + t) * dim, m->out_norm, dim, m->eps);
	if (m->hints && !m->L[0].pinned)
		src_prefetch(m->src, m->L[0].lo, m->L[0].hi - m->L[0].lo);
	if (g_trace) {
		if (!g_trace_t0)
			g_trace_t0 = plat_us();
		out_printf("[trace %llus] output head\n", TRACE_S());
	}
	if (!m->head_stage)
		window_open(m, m->out_lo, m->out_hi);
	int r = matmul(m, m->logits, m->xl, &m->out, (uint64_t)nl);
	window_close(m);
	if (m->hints && m->acc == ACC_STREAM)
		src_cold(m->src, m->out_lo, m->out_hi - m->out_lo);
	return r ? NULL : m->logits;
}

float* model_forward(Model* m, int token, int pos) {
	return model_forward_batch(m, &token, 1, pos);
}

/* a worker: n hidden states (n x dim floats) through this part's layers,
 * at positions pos..pos+n-1; returns them, processed, or NULL */
float* model_forward_hidden(Model* m, const float* x, int n, int pos) {
	if (n < 1 || n > MAX_B)
		return NULL;
	memcpy(m->x, (void*)(uintptr_t)x, (size_t)n * m->dim * sizeof(float));   /* XEClib: non-const src */
	return forward_impl(m, NULL, n, pos, 0);
}

void model_set_remote(Model* m, int (*fn)(void* ctx, float* x, int n, int pos), void* ctx) {
	m->remote = fn;
	m->remote_ctx = ctx;
}

uint32_t model_dim(Model* m) { return m->dim; }
uint32_t model_layers(Model* m, uint32_t* l0, uint32_t* l1) {
	if (l0)
		*l0 = m->l0;
	if (l1)
		*l1 = m->l1;
	return m->nl;
}

/* bytes of each layer's weights and of the embedding + output head, from
 * the tensor table alone (no weights read): what a plan splits */
int model_plan_sizes(const GGUF* g, uint64_t* layer_bytes, uint64_t* ends_bytes) {
	for (uint32_t l = 0; l < g->n_layers; l++)
		layer_bytes[l] = 0;
	*ends_bytes = 0;
	for (uint32_t i = 0; i < g->n_tensors; i++) {
		const GTensor* t = &g->t[i];
		if (!strncmp(t->name, "blk.", 4)) {
			uint32_t l = 0;
			const char* p = t->name + 4;
			while (*p >= '0' && *p <= '9')
				l = l * 10 + (uint32_t)(*p++ - '0');
			if (l < g->n_layers)
				layer_bytes[l] += t->bytes;
		} else {
			*ends_bytes += t->bytes;
		}
	}
	return 0;
}

