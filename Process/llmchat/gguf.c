/*
 * gguf.c -- GGUF v2/v3 reader: metadata, tokenizer arrays, tensor table.
 *
 * The file is untrusted input: every count, length and offset is checked
 * against the source size before it is used, and allocations are bounded
 * by what the file can actually contain.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "llm.h"

#define RD_BUF (1u << 20)   /* = WSTORE_READ_MAX: one ioctl per refill */

typedef struct Rd {
	Src* s;
	uint64_t size;
	uint64_t pos;          /* next byte to hand out */
	uint8_t* buf;
	uint64_t buf_off;      /* source offset of buf[0] */
	uint64_t buf_len;
	int err;
} Rd;

static int rd_fill(Rd* r) {
	if (r->pos >= r->size) {
		r->err = 1;
		return -1;
	}
	uint64_t n = r->size - r->pos;
	if (n > RD_BUF)
		n = RD_BUF;
	if (src_read(r->s, r->pos, r->buf, n)) {
		r->err = 1;
		return -1;
	}
	r->buf_off = r->pos;
	r->buf_len = n;
	return 0;
}

static int rd_bytes(Rd* r, void* dst, uint64_t n) {
	uint8_t* d = (uint8_t*)dst;
	while (n && !r->err) {
		if (r->pos < r->buf_off || r->pos >= r->buf_off + r->buf_len)
			if (rd_fill(r))
				break;
		uint64_t at = r->pos - r->buf_off;
		uint64_t k = r->buf_len - at;
		if (k > n)
			k = n;
		if (d) {
			__builtin_memcpy(d, r->buf + at, k);
			d += k;
		}
		r->pos += k;
		n -= k;
	}
	return r->err ? -1 : 0;
}

static int rd_skip(Rd* r, uint64_t n) {
	if (n > r->size - r->pos) {
		r->err = 1;
		return -1;
	}
	r->pos += n;
	return 0;
}

static uint32_t rd_u32(Rd* r) { uint32_t v = 0; rd_bytes(r, &v, 4); return v; }
static uint64_t rd_u64(Rd* r) { uint64_t v = 0; rd_bytes(r, &v, 8); return v; }

/* a string into buf (truncated, NUL terminated); the rest is skipped */
static int rd_str(Rd* r, char* buf, uint64_t cap) {
	uint64_t n = rd_u64(r);
	if (r->err || n > r->size - r->pos) {
		r->err = 1;
		return -1;
	}
	uint64_t k = n < cap - 1 ? n : cap - 1;
	rd_bytes(r, buf, k);
	buf[k] = 0;
	return rd_skip(r, n - k);
}

enum {
	GV_U8, GV_I8, GV_U16, GV_I16, GV_U32, GV_I32, GV_F32, GV_BOOL,
	GV_STR, GV_ARR, GV_U64, GV_I64, GV_F64,
};

static uint64_t gv_size(uint32_t t) {
	switch (t) {
	case GV_U8: case GV_I8: case GV_BOOL: return 1;
	case GV_U16: case GV_I16: return 2;
	case GV_U32: case GV_I32: case GV_F32: return 4;
	case GV_U64: case GV_I64: case GV_F64: return 8;
	default: return 0;
	}
}

/* a scalar of any numeric type, as double */
static double rd_num(Rd* r, uint32_t t) {
	union { uint8_t u8; int8_t i8; uint16_t u16; int16_t i16; uint32_t u32; int32_t i32;
		float f32; uint64_t u64; int64_t i64; double f64; } v;
	memset(&v, 0, sizeof(v));
	uint64_t n = gv_size(t);
	if (!n) {
		r->err = 1;
		return 0;
	}
	rd_bytes(r, &v, n);
	switch (t) {
	case GV_U8: case GV_BOOL: return v.u8;
	case GV_I8: return v.i8;
	case GV_U16: return v.u16;
	case GV_I16: return v.i16;
	case GV_U32: return v.u32;
	case GV_I32: return v.i32;
	case GV_F32: return v.f32;
	case GV_U64: return (double)v.u64;
	case GV_I64: return (double)v.i64;
	default: return v.f64;
	}
}

static int rd_skip_value(Rd* r, uint32_t t, int depth) {
	if (depth > 2) {
		r->err = 1;
		return -1;
	}
	if (t == GV_STR)
		return rd_skip(r, rd_u64(r));
	if (t == GV_ARR) {
		uint32_t et = rd_u32(r);
		uint64_t n = rd_u64(r);
		if (r->err)
			return -1;
		if (gv_size(et)) {
			if (n > (r->size - r->pos) / gv_size(et)) {
				r->err = 1;
				return -1;
			}
			return rd_skip(r, n * gv_size(et));
		}
		for (uint64_t i = 0; i < n && !r->err; i++)
			rd_skip_value(r, et, depth + 1);
		return r->err ? -1 : 0;
	}
	if (!gv_size(t)) {
		r->err = 1;
		return -1;
	}
	return rd_skip(r, gv_size(t));
}

/* an array of strings into one arena + offsets (+ lengths) */
static int rd_str_array(Rd* r, uint64_t n, char** arena_out, uint32_t** off_out, uint32_t** len_out) {
	/* each string costs at least its 8 byte length prefix */
	if (n > (r->size - r->pos) / 8 || n > 0x1000000) {
		r->err = 1;
		return -1;
	}
	uint64_t cap = n * 8 + 64, used = 0;
	char* arena = (char*)malloc(cap);
	uint32_t* off = (uint32_t*)malloc((n + 1) * sizeof(uint32_t));
	uint32_t* len = len_out ? (uint32_t*)malloc((n + 1) * sizeof(uint32_t)) : NULL;
	if (!arena || !off || (len_out && !len))
		goto fail;
	for (uint64_t i = 0; i < n; i++) {
		uint64_t l = rd_u64(r);
		if (r->err || l > r->size - r->pos || l > 0xFFFF)
			goto fail;
		if (used + l + 1 > cap) {
			uint64_t nc = cap * 2 > used + l + 1 ? cap * 2 : used + l + 1;
			char* na = (char*)realloc(arena, nc);
			if (!na)
				goto fail;
			arena = na;
			cap = nc;
		}
		if (rd_bytes(r, arena + used, l))
			goto fail;
		arena[used + l] = 0;
		off[i] = (uint32_t)used;
		if (len)
			len[i] = (uint32_t)l;
		used += l + 1;
		if (used > 0xFFFFFFF0u)
			goto fail;
	}
	*arena_out = arena;
	*off_out = off;
	if (len_out)
		*len_out = len;
	return 0;
fail:
	free(arena);
	free(off);
	free(len);
	r->err = 1;
	return -1;
}

static int rd_num_array(Rd* r, uint32_t et, uint64_t n, void** out, int as_float) {
	uint64_t es = gv_size(et);
	if (!es || n > (r->size - r->pos) / es || n > 0x1000000) {
		r->err = 1;
		return -1;
	}
	void* a = malloc((n ? n : 1) * 4);
	if (!a) {
		r->err = 1;
		return -1;
	}
	for (uint64_t i = 0; i < n && !r->err; i++) {
		double v = rd_num(r, et);
		if (as_float)
			((float*)a)[i] = (float)v;
		else
			((int32_t*)a)[i] = (int32_t)v;
	}
	*out = a;
	return r->err ? -1 : 0;
}

uint64_t gguf_row_bytes(uint32_t type, uint64_t cols) { return quant_row_bytes(type, cols); }
const char* gguf_type_name(uint32_t type) { return quant_name(type); }

const GTensor* gguf_find(const GGUF* g, const char* name) {
	for (uint32_t i = 0; i < g->n_tensors; i++)
		if (!strcmp(g->t[i].name, name))
			return &g->t[i];
	return NULL;
}

#define ERR(...) do { snprintf(err, (size_t)errlen, __VA_ARGS__); goto fail; } while (0)

int gguf_load(Src* s, GGUF* g, char* err, int errlen) {
	memset(g, 0, sizeof(*g));
	g->bos = g->eos = g->unk = -1;
	g->add_bos = -1;
	g->add_space_prefix = -1;
	g->alignment = 32;
	g->rope_base = 10000.0f;
	g->eps = 1e-5f;

	Rd r;
	memset(&r, 0, sizeof(r));
	r.s = s;
	r.size = src_size(s);
	r.buf = (uint8_t*)malloc(RD_BUF);
	if (!r.buf)
		ERR("out of memory");

	char magic[4];
	if (rd_bytes(&r, magic, 4) || memcmp(magic, "GGUF", 4))
		ERR("not a GGUF file");
	uint32_t version = rd_u32(&r);
	if (version < 2 || version > 3)
		ERR("unsupported GGUF version %u", version);
	uint64_t n_tensors = rd_u64(&r);
	uint64_t n_kv = rd_u64(&r);
	if (r.err || n_tensors > 65536 || n_kv > 65536)
		ERR("implausible GGUF header");

	char key[256];
	for (uint64_t i = 0; i < n_kv; i++) {
		if (rd_str(&r, key, sizeof(key)))
			ERR("truncated metadata");
		uint32_t t = rd_u32(&r);
		const char* k = key;
		/* hyperparameters live under the architecture's prefix */
		if (!strncmp(k, "llama.", 6) || !strncmp(k, "qwen2.", 6) || !strncmp(k, "qwen3.", 6)) {
			k += 6;
			if (t == GV_ARR) {   /* per-layer values: take the first */
				uint32_t et = rd_u32(&r);
				uint64_t n = rd_u64(&r);
				if (!n || !gv_size(et))
					ERR("bad array for %s", key);
				double v = rd_num(&r, et);
				rd_skip(&r, (n - 1) * gv_size(et));
				if (!strcmp(k, "attention.head_count_kv")) g->n_kv_heads = (uint32_t)v;
				else if (!strcmp(k, "attention.head_count")) g->n_heads = (uint32_t)v;
				else if (!strcmp(k, "feed_forward_length")) g->hidden = (uint32_t)v;
				continue;
			}
			if (t == GV_STR) {
				rd_skip_value(&r, t, 0);
				continue;
			}
			double v = rd_num(&r, t);
			if (!strcmp(k, "block_count")) g->n_layers = (uint32_t)v;
			else if (!strcmp(k, "embedding_length")) g->dim = (uint32_t)v;
			else if (!strcmp(k, "feed_forward_length")) g->hidden = (uint32_t)v;
			else if (!strcmp(k, "attention.head_count")) g->n_heads = (uint32_t)v;
			else if (!strcmp(k, "attention.head_count_kv")) g->n_kv_heads = (uint32_t)v;
			else if (!strcmp(k, "context_length")) g->ctx = (uint32_t)v;
			else if (!strcmp(k, "rope.dimension_count")) g->rope_dim = (uint32_t)v;
			else if (!strcmp(k, "attention.key_length")) g->head_dim = (uint32_t)v;
			else if (!strcmp(k, "attention.value_length")) g->value_dim = (uint32_t)v;
			else if (!strcmp(k, "attention.layer_norm_rms_epsilon")) g->eps = (float)v;
			else if (!strcmp(k, "rope.freq_base")) g->rope_base = (float)v;
			else if (!strcmp(k, "vocab_size")) g->vocab = (uint32_t)v;
			continue;
		}
		if (!strcmp(k, "general.architecture") && t == GV_STR) {
			rd_str(&r, g->arch, sizeof(g->arch));
		} else if (!strcmp(k, "general.name") && t == GV_STR) {
			rd_str(&r, g->name, sizeof(g->name));
		} else if (!strcmp(k, "general.alignment") && t != GV_STR && t != GV_ARR) {
			g->alignment = (uint32_t)rd_num(&r, t);
		} else if (!strcmp(k, "tokenizer.ggml.model") && t == GV_STR) {
			char m[32];
			rd_str(&r, m, sizeof(m));
			g->tok_kind = !strcmp(m, "llama") ? TOK_SPM : !strcmp(m, "gpt2") ? TOK_BPE : TOK_NONE;
			if (g->tok_kind == TOK_NONE)
				ERR("unsupported tokenizer \"%s\"", m);
		} else if (!strcmp(k, "tokenizer.ggml.pre") && t == GV_STR) {
			rd_str(&r, g->tok_pre, sizeof(g->tok_pre));
		} else if (!strcmp(k, "tokenizer.ggml.tokens") && t == GV_ARR) {
			uint32_t et = rd_u32(&r);
			uint64_t n = rd_u64(&r);
			if (et != GV_STR || g->tok_arena)
				ERR("bad token array");
			if (rd_str_array(&r, n, &g->tok_arena, &g->tok_off, &g->tok_len))
				ERR("bad token array");
			g->n_tokens = (uint32_t)n;
		} else if (!strcmp(k, "tokenizer.ggml.scores") && t == GV_ARR) {
			uint32_t et = rd_u32(&r);
			uint64_t n = rd_u64(&r);
			if (g->scores || rd_num_array(&r, et, n, (void**)&g->scores, 1) || (g->n_tokens && n != g->n_tokens))
				ERR("bad scores array");
		} else if (!strcmp(k, "tokenizer.ggml.token_type") && t == GV_ARR) {
			uint32_t et = rd_u32(&r);
			uint64_t n = rd_u64(&r);
			if (g->types || rd_num_array(&r, et, n, (void**)&g->types, 0) || (g->n_tokens && n != g->n_tokens))
				ERR("bad token_type array");
		} else if (!strcmp(k, "tokenizer.ggml.merges") && t == GV_ARR) {
			uint32_t et = rd_u32(&r);
			uint64_t n = rd_u64(&r);
			if (et != GV_STR || g->merge_arena || rd_str_array(&r, n, &g->merge_arena, &g->merge_off, NULL))
				ERR("bad merges array");
			g->n_merges = (uint32_t)n;
		} else if (!strcmp(k, "tokenizer.ggml.bos_token_id") && t != GV_STR && t != GV_ARR) {
			g->bos = (int)rd_num(&r, t);
		} else if (!strcmp(k, "tokenizer.ggml.eos_token_id") && t != GV_STR && t != GV_ARR) {
			g->eos = (int)rd_num(&r, t);
		} else if (!strcmp(k, "tokenizer.ggml.unknown_token_id") && t != GV_STR && t != GV_ARR) {
			g->unk = (int)rd_num(&r, t);
		} else if (!strcmp(k, "tokenizer.ggml.add_bos_token") && t == GV_BOOL) {
			g->add_bos = (int)rd_num(&r, t);
		} else if (!strcmp(k, "tokenizer.ggml.add_space_prefix") && t == GV_BOOL) {
			g->add_space_prefix = (int)rd_num(&r, t);
		} else if (!strcmp(k, "tokenizer.chat_template") && t == GV_STR) {
			/* only whether it is ChatML matters here */
			uint64_t n = rd_u64(&r);
			if (r.err || n > r.size - r.pos)
				ERR("truncated metadata");
			uint64_t end = r.pos + n;
			char window[16];
			int matched = 0;
			memset(window, 0, sizeof(window));
			while (r.pos < end && !r.err && !matched) {
				__builtin_memmove(window, window + 1, sizeof(window) - 2);
				rd_bytes(&r, &window[sizeof(window) - 2], 1);
				matched = strstr(window, "<|im_start|>") != NULL;
			}
			r.pos = end;
			g->chat_template_chatml = matched;
		} else {
			if (rd_skip_value(&r, t, 0))
				ERR("truncated metadata at %s", key);
		}
		if (r.err)
			ERR("truncated metadata at %s", key);
	}

	if (strcmp(g->arch, "llama") && strcmp(g->arch, "qwen2") && strcmp(g->arch, "qwen3"))
		ERR("unsupported architecture \"%s\" (llama, qwen2, qwen3)", g->arch);
	g->rope_neox = strcmp(g->arch, "llama") != 0;
	if (!g->n_tokens || !g->tok_kind)
		ERR("no tokenizer in the file");
	if (g->tok_kind == TOK_SPM && !g->scores)
		ERR("llama tokenizer without scores");
	if (g->tok_kind == TOK_BPE && !g->n_merges)
		ERR("gpt2 tokenizer without merges");
	if (!g->n_kv_heads)
		g->n_kv_heads = g->n_heads;
	if (!g->vocab)
		g->vocab = g->n_tokens;
	if (!g->n_layers || !g->dim || !g->hidden || !g->n_heads ||
		g->n_heads % g->n_kv_heads || g->vocab != g->n_tokens)
		ERR("inconsistent hyperparameters");
	if (!g->head_dim) {
		if (g->dim % g->n_heads)
			ERR("inconsistent hyperparameters");
		g->head_dim = g->dim / g->n_heads;
	}
	if (g->value_dim && g->value_dim != g->head_dim)
		ERR("key and value head sizes differ");
	if (g->head_dim > 1024 || (uint64_t)g->head_dim * g->n_heads > 65536)
		ERR("implausible head size");
	if (!g->rope_dim)
		g->rope_dim = g->head_dim;
	if (g->rope_dim > g->head_dim || g->rope_dim % 2)
		ERR("bad rope dimension");
	if (!g->alignment || (g->alignment & (g->alignment - 1)) || g->alignment > 4096)
		ERR("bad alignment");
	if (g->bos >= (int)g->n_tokens || g->eos >= (int)g->n_tokens)
		ERR("bad special token ids");

	g->t = (GTensor*)calloc(n_tensors ? n_tensors : 1, sizeof(GTensor));
	if (!g->t)
		ERR("out of memory");
	for (uint64_t i = 0; i < n_tensors; i++) {
		GTensor* t = &g->t[i];
		rd_str(&r, t->name, sizeof(t->name));
		t->n_dims = rd_u32(&r);
		if (r.err || t->n_dims < 1 || t->n_dims > 4)
			ERR("bad tensor info");
		for (uint32_t d = 0; d < 4; d++)
			t->ne[d] = 1;
		for (uint32_t d = 0; d < t->n_dims; d++)
			t->ne[d] = rd_u64(&r);
		t->type = rd_u32(&r);
		t->off = rd_u64(&r);
		if (r.err)
			ERR("truncated tensor table");
	}
	g->n_tensors = (uint32_t)n_tensors;
	g->data_off = (r.pos + g->alignment - 1) / g->alignment * g->alignment;
	g->data_end = r.size;

	for (uint32_t i = 0; i < g->n_tensors; i++) {
		GTensor* t = &g->t[i];
		uint64_t rows = t->ne[1] * t->ne[2] * t->ne[3];
		uint64_t rb = gguf_row_bytes(t->type, t->ne[0]);
		/* sizes only matter for tensors the model uses: unsupported types
		 * are rejected when the model maps them */
		t->bytes = rb && rows <= (uint64_t)-1 / rb ? rb * rows : 0;
		if (t->off > r.size - g->data_off)
			ERR("tensor %s outside the file", t->name);
		t->off += g->data_off;
		if (t->bytes > r.size - t->off)
			ERR("tensor %s outside the file", t->name);
	}
	free(r.buf);
	return 0;
fail:
	free(r.buf);
	gguf_free(g);
	return -1;
}

void gguf_free(GGUF* g) {
	free(g->tok_arena);
	free(g->tok_off);
	free(g->tok_len);
	free(g->scores);
	free(g->types);
	free(g->merge_arena);
	free(g->merge_off);
	free(g->t);
	memset(g, 0, sizeof(*g));
}
