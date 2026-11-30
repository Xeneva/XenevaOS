/*
 * main.c -- llmchat: terminal chat / completion over a GGUF model.
 *
 *   llmchat [MODEL] [options]          MODEL: /dev/wstoreN (default) or a file
 *     -t TEMP      temperature (0 = greedy)             default 0.7, 0 for stories
 *     -p TOPP      nucleus sampling cut                  default 0.9
 *     -n N         max tokens per reply                  default 256
 *     -c N         context length (KV cache)             default min(model, 1024)
 *     -m | -r | -s map weights from the kernel cache (zero copy) / keep a
 *                  copy in this process / stream through a stage
 *                  default: map when the source is a weight store
 *     -T N         compute threads                       default 3 (Xeneva)
 *     -y TEXT      system prompt (chat models)
 *     --seed N     sampling seed
 *     -i TEXT...   one shot: answer/continue the rest of the line, then exit
 *     --logits     print per-step logit summaries (engine testing)
 *     --apitest    check the /dev/wstoreN interface, then exit
 *     --serial     also write all output to the serial log (headless runs)
 *     --selftest   --apitest in a child process (checks that its pin is
 *                  released at exit), then carry on (e.g. with -i)
 *
 * Chat models (ChatML: <|im_start|> ... <|im_end|>) keep a conversation in
 * the KV cache; other models complete each line on its own.
 * Commands while chatting: /reset, /stats, /quit.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "llm.h"
#include "stage.h"

int g_out_mirror;

void out_write(const char* buf, size_t n) {
	fwrite((void*)buf, 1, n, stdout);   /* XEClib takes a non-const pointer */
	if (g_out_mirror)
		plat_mirror(buf, n);
}

void out_printf(const char* fmt, ...) {
	char buf[1024];
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n <= 0)
		return;
	if ((size_t)n >= sizeof(buf))
		n = (int)sizeof(buf) - 1;
	out_write(buf, (size_t)n);
}

#define MAX_LINE   3072   /* a message plus a web reference (web.c) */
#define MAX_TOKENS 4096
#define CONV_TURNS 8
#define REPLY_CAP  2048   /* characters of a reply kept for replay */

typedef struct Ctx {
	Model* m;
	Tok* tok;
	GGUF* g;
	Sampler* smp;
	Src* src;
	int pos;
	int max_new;
	int logits_dump;
	float* logits;
	int im_start, im_end;   /* Llama 3: <|start_header_id|>, <|eot_id|> */
	int llama3, hdr_end;    /* Llama 3 chat format, <|end_header_id|> */
	int think_open, think_close;   /* qwen3 <think> </think>, -1 otherwise */
	/* speculative decoding: every token of the context by position, the
	 * draft length, and its running counts */
	int* hist;
	int spec_max;
	uint64_t spec_passes, spec_drafted, spec_accepted;
	int spec_p;   /* recent acceptance per drafted token, in 1/256 */
	const char* system;
	uint64_t gen_tokens, gen_us, prompt_tokens, prompt_us;
	/* --serve: the reply's reader went away; the last reply's numbers */
	int gone;
	uint64_t last_n, last_us, last_prompt_n, last_prompt_us;
	int chat;
	/* --serve: where the model runs (stage.c), and what that took */
	Stage* st;
	int run_mode;
	StagePlan plan;
	int threads;
	uint32_t ctx_len;
	uint64_t local_budget;
	uint32_t local_bw;
	char where[160];
	char plan_why[200];
	uint64_t last_remote_us;
	const char* name;
	uint64_t next_replan_ms;
	/* the conversation as text (the last CONV_TURNS turns, web references
	 * left out): when the context fills up, the newest turns that fit are
	 * replayed into a fresh one instead of forgetting everything */
	char* conv[CONV_TURNS];
	char conv_role[CONV_TURNS];   /* 'U' or 'A' */
	int conv_n;
	uint64_t first_us;            /* when the reply's first model token came out */
	int chatlog;                  /* CHATnn.CSV handle, -1 */
	char* reply;                  /* the reply being generated, captured by emit() */
	int reply_len, capture;
} Ctx;

/* a piece of the reply: the console, and the phone under --serve */
static void emit(Ctx* c, const char* buf, int k) {
	if (!c->first_us && k > 0)
		c->first_us = plat_us();
	out_write(buf, (size_t)k);
	if (c->capture && c->reply) {
		int room = REPLY_CAP - 1 - c->reply_len;
		int m = k < room ? k : room;
		if (m > 0) {
			memcpy(c->reply + c->reply_len, (void*)(uintptr_t)buf, (size_t)m);
			c->reply_len += m;
			c->reply[c->reply_len] = 0;
		}
	}
	if (!serve_token(buf, (size_t)k))
		c->gone = 1;
}

static int* g_toks;

/* decimal, stops at the first non-digit (no strtoull in every libc here) */
static uint64_t parse_u64(const char* s) {
	uint64_t v = 0;
	while (*s >= '0' && *s <= '9')
		v = v * 10 + (uint64_t)(*s++ - '0');
	return v;
}

static void dump_logits(Ctx* c, int token) {
	if (!c->logits_dump || !c->logits)
		return;
	const float* l = c->logits;
	int best = 0;
	double sum = 0;
	for (uint32_t i = 0; i < c->g->vocab; i++) {
		sum += l[i];
		if (l[i] > l[best])
			best = (int)i;
	}
	out_printf("\n[logits] pos=%d tok=%d argmax=%d max=%.6f sum=%.6f l0=%.6f l1=%.6f l2=%.6f\n", c->pos - 1,
		token, best, l[best], sum, l[0], l[1], l[2]);
}

/* run tokens through the model, a batch at a time (one token at a time
 * with --logits, which reports every position); the last logits stay in
 * c->logits */
static int feed(Ctx* c, const int* t, int n) {
	uint64_t t0 = plat_us();
	int step = c->logits_dump == 1 ? 1 : MODEL_MAX_BATCH;
	for (int i = 0; i < n; i += step) {
		int k = n - i < step ? n - i : step;
		if ((uint32_t)(c->pos + k) > model_ctx(c->m))
			return -1;
		c->logits = model_forward_batch(c->m, t + i, k, c->pos);
		if (!c->logits) {
			out_printf("\n[llm] weight read failed\n");
			return -2;
		}
		for (int j = 0; j < k; j++)
			c->hist[c->pos + j] = t[i + j];
		c->pos += k;
		dump_logits(c, t[i + k - 1]);
	}
	c->prompt_tokens += (uint64_t)n;
	c->prompt_us += plat_us() - t0;
	if (n > 2) {   /* a prompt, not the <|im_end|>\n that closes a reply */
		c->last_prompt_n = (uint64_t)n;
		c->last_prompt_us = plat_us() - t0;
	}
	return 0;
}

static int encode(Ctx* c, const char* text, int* out, int cap) {
	int n = tok_encode(c->tok, text, out, cap);
	if (n < 0)
		out_printf("\n[llm] input too long\n");
	return n;
}

/* generate until stop/eos/limit, printing as it goes; returns the token
 * that stopped it (-1 for the limit) */
/* value after "key=" in the board status line (decimal or 0x hex) */
static int fw_field(const char* s, const char* key, uint64_t* v) {
	const char* p = strstr(s, key);
	if (!p)
		return 0;
	p += strlen(key);
	int base = 10;
	if (p[0] == '0' && p[1] == 'x') {
		base = 16;
		p += 2;
	}
	uint64_t r = 0;
	for (;; p++) {
		int d;
		if (*p >= '0' && *p <= '9')
			d = *p - '0';
		else if (base == 16 && *p >= 'a' && *p <= 'f')
			d = *p - 'a' + 10;
		else if (base == 16 && *p >= 'A' && *p <= 'F')
			d = *p - 'A' + 10;
		else
			break;
		r = r * (uint64_t)base + (uint64_t)d;
	}
	*v = r;
	return 1;
}

/* ", 1200 MHz, 61.2 C, throttled" from /dev/rpifw, empty off the Pi */
static void board_status(char* out, int cap) {
	char fw[128];
	uint64_t mhz, mc, thr;
	out[0] = 0;
	if (plat_fw_status(fw, (int)sizeof(fw)) <= 0 || !fw_field(fw, "arm_mhz=", &mhz) ||
		!fw_field(fw, "temp_mc=", &mc) || !fw_field(fw, "throttled=", &thr))
		return;
	/* firmware bits: 0 under-voltage, 1 clock capped, 2 throttled, 3 soft
	 * temperature limit; the same four at 16-19 mean "since boot" */
	const char* now = (thr & 0x1) ? ", LOW VOLTAGE: clock capped (power supply)"
		: (thr & 0x4) ? ", throttled: too hot"
		: (thr & 0x8) ? ", soft temp limit (1.2 GHz)"
		: (thr & 0x2) ? ", clock capped" : "";
	const char* past = (thr & 0xF) ? ""
		: (thr & 0x10000) ? ", low voltage earlier"
		: (thr & 0x40000) ? ", throttled earlier"
		: (thr & 0x80000) ? ", soft temp limit earlier" : "";
	uint64_t core = 0;
	char cs[40] = "";
	if (fw_field(fw, "core_mhz=", &core) && core)
		snprintf(cs, sizeof(cs), ", core %llu MHz", (unsigned long long)core);
	snprintf(out, (size_t)cap, ", %llu MHz%s, %llu.%llu C%s%s", (unsigned long long)mhz, cs,
		(unsigned long long)(mc / 1000), (unsigned long long)(mc % 1000 / 100), now, past);
}

static int is_stop(const Ctx* c, int t) {
	return t == c->im_end || t == c->g->eos || (c->im_end < 0 && t == c->g->bos);
}

/*
 * Lookup draft: the text so far often repeats itself (a list, code, an
 * answer that restates the question). Find the latest earlier occurrence of
 * the last 1..3 tokens, longest match first, and propose what followed it.
 * hist[0..pos] is the context including the token just chosen at pos.
 */
static int draft_tokens(const Ctx* c, int pos, int* out, int max, int* ng_out) {
	if (max <= 0 || pos < 1)
		return 0;
	for (int ng = 3; ng >= 1; ng--) {
		if (pos + 1 < ng)
			continue;
		const int* pat = c->hist + pos + 1 - ng;
		for (int i = pos - 1; i >= ng - 1; i--) {
			int ok = 1;
			for (int j = 0; j < ng && ok; j++)
				ok = c->hist[i - ng + 1 + j] == pat[j];
			if (!ok)
				continue;
			int k = 0;
			while (k < max && i + 1 + k <= pos) {
				int t = c->hist[i + 1 + k];
				if (is_stop(c, t))
					break;
				out[k++] = t;
			}
			if (k) {
				*ng_out = ng;
				return k;
			}
			break;   /* the match sits at the end: nothing follows it yet */
		}
	}
	return 0;
}

static int generate(Ctx* c, int prev) {
	char buf[256];
	plat_iso_mark();
	uint64_t io_b0 = 0, io_w0 = 0, io_b1 = 0, io_w1 = 0;
	int io = src_io_stats(c->src, &io_b0, &io_w0) == 0;
	uint64_t t0 = plat_us(), t_model = 0, t_sample = 0, t_out = 0, ta;
	int n = 0, stop = -1;
	c->gone = 0;
	ta = plat_us();
	int next = sampler_sample(c->smp, c->logits);
	t_sample += plat_us() - ta;
	while (n < c->max_new && !c->gone) {
		if (is_stop(c, next)) {
			stop = next;
			break;
		}
		ta = plat_us();
		int k = tok_decode(c->tok, prev, next, buf, (int)sizeof(buf));
		emit(c, buf, k);
		fflush(stdout);
		t_out += plat_us() - ta;
		prev = next;
		n++;
		if ((uint32_t)c->pos >= model_ctx(c->m)) {
			out_printf("\n[llm] context full");
			break;
		}
		c->hist[c->pos] = next;

		/* how many tokens may follow next: the reply's budget and the context */
		int room = c->max_new - n;
		if ((int)(model_ctx(c->m) - (uint32_t)c->pos) - 1 < room)
			room = (int)(model_ctx(c->m) - (uint32_t)c->pos) - 1;
		/* a drafted token that is rejected still costs about a quarter of a
		 * token's memory traffic on the Pi (batch 2 = 1.14x, batch 8 = 3.14x
		 * one token): draft long only while guesses keep landing, and from
		 * a one token match only when they land often */
		int d[MODEL_SPEC_BATCH], ng = 0;
		int want = room < c->spec_max ? room : c->spec_max;
		int nd = c->spec_max > 0 && !c->logits_dump ? draft_tokens(c, c->pos, d + 1, want, &ng) : 0;
		if (nd > 0) {
			int cap = ng >= 3 ? c->spec_max : ng == 2 ? 3 : 1;
			int by_p = 1 + c->spec_p * c->spec_max / 256;   /* p=0: 1, p=1: max+1 */
			if (cap > by_p)
				cap = by_p;
			if (ng == 1 && c->spec_p < 64)   /* a weak match and a cold streak: skip */
				cap = 0;
			if (nd > cap)
				nd = cap;
		}
		if (nd <= 0) {
			ta = plat_us();
			c->logits = model_forward(c->m, next, c->pos++);
			t_model += plat_us() - ta;
			if (!c->logits) {
				out_printf("\n[llm] weight read failed\n");
				break;
			}
			dump_logits(c, next);
			ta = plat_us();
			next = sampler_sample(c->smp, c->logits);
			t_sample += plat_us() - ta;
			continue;
		}

		/* one pass over next and the nd drafted tokens: every row's sample is
		 * a true sample from the model given the tokens before it, so a draft
		 * token that equals its sample was right and the next row is valid */
		d[0] = next;
		ta = plat_us();
		float* L = model_forward_batch_all(c->m, d, nd + 1, c->pos);
		t_model += plat_us() - ta;
		if (!L) {
			out_printf("\n[llm] weight read failed\n");
			break;
		}
		c->spec_passes++;
		c->spec_drafted += (uint64_t)nd;
		uint32_t vocab = c->g->vocab;
		int acc = 0;
		ta = plat_us();
		int s = sampler_sample(c->smp, L);
		t_sample += plat_us() - ta;
		while (acc < nd && s == d[1 + acc]) {
			/* the draft token was right: emit it and move to its row */
			k = tok_decode(c->tok, prev, s, buf, (int)sizeof(buf));
			emit(c, buf, k);
			prev = s;
			n++;
			c->hist[c->pos + 1 + acc] = s;
			acc++;
			ta = plat_us();
			s = sampler_sample(c->smp, L + (uint64_t)acc * vocab);
			t_sample += plat_us() - ta;
		}
		fflush(stdout);
		c->spec_accepted += (uint64_t)acc;
		/* acceptance per drafted token this pass, folded in at 1/4 */
		c->spec_p += ((acc * 256 / nd) - c->spec_p) / 4;
		/* positions past pos + acc hold the wrong guesses' K/V: the next
		 * token is written there again, and attention never reads past pos */
		c->pos += 1 + acc;
		c->logits = L + (uint64_t)acc * vocab;
		next = s;
	}
	c->gen_tokens += (uint64_t)n;
	uint64_t dt = plat_us() - t0;
	c->gen_us += dt;
	c->last_n = (uint64_t)n;
	c->last_us = dt;
	char board[128];
	board_status(board, (int)sizeof(board));
	out_printf("\n[%d tokens, %llu.%02llu tok/s, context %d/%u%s]\n", n,
		(unsigned long long)(dt ? (uint64_t)n * 1000000 / dt : 0),
		(unsigned long long)(dt ? (uint64_t)n * 100000000 / dt % 100 : 0), c->pos, model_ctx(c->m), board);
	if (n)
		out_printf("[model %llu.%02llu tok/s; per token: model %llu ms, sampling %llu.%llu ms, output %llu.%llu ms]\n",
			(unsigned long long)(t_model ? (uint64_t)n * 1000000 / t_model : 0),
			(unsigned long long)(t_model ? (uint64_t)n * 100000000 / t_model % 100 : 0),
			(unsigned long long)(t_model / n / 1000), (unsigned long long)(t_sample / n / 1000),
			(unsigned long long)(t_sample / n / 100 % 10), (unsigned long long)(t_out / n / 1000),
			(unsigned long long)(t_out / n / 100 % 10));
	if (io && n && src_io_stats(c->src, &io_b1, &io_w1) == 0)
		out_printf("[storage: %llu MiB read, %llu.%llu MiB per token, device wait %llu ms]\n",
			(unsigned long long)((io_b1 - io_b0) >> 20), (unsigned long long)((io_b1 - io_b0) / n >> 20),
			(unsigned long long)(((io_b1 - io_b0) / n % (1u << 20)) * 10 >> 20),
			(unsigned long long)((io_w1 - io_w0) / 1000));
	if (c->spec_passes)
		out_printf("[speculative: %llu passes, %llu drafted, %llu accepted (%llu%%), %llu.%02llu tokens per model pass]\n",
			(unsigned long long)c->spec_passes, (unsigned long long)c->spec_drafted, (unsigned long long)c->spec_accepted,
			(unsigned long long)(c->spec_drafted ? c->spec_accepted * 100 / c->spec_drafted : 0),
			(unsigned long long)((uint64_t)n * 100 / ((uint64_t)n - c->spec_accepted) / 100),
			(unsigned long long)((uint64_t)n * 100 / ((uint64_t)n - c->spec_accepted) % 100));
	char iso[256];
	if (plat_iso_report(iso, (int)sizeof(iso)) > 0)
		out_printf("[isolated %s]\n", iso);
	return stop;
}

/* open a turn for `role`: ChatML "<|im_start|>role\n", Llama 3
 * "<|start_header_id|>role<|end_header_id|>\n\n" */
static int role_open(Ctx* c, const char* role, int* out, int cap) {
	char text[32];
	int n = 0, k;
	out[n++] = c->im_start;
	if (c->llama3) {
		k = encode(c, role, out + n, cap - n - 4);
		if (k < 0)
			return -1;
		n += k;
		out[n++] = c->hdr_end;
		k = encode(c, "\n\n", out + n, cap - n);
	} else {
		snprintf(text, sizeof(text), "%s\n", role);
		k = encode(c, text, out + n, cap - n);
	}
	return k < 0 ? -1 : n + k;
}

/* close a turn: ChatML "<|im_end|>\n", Llama 3 "<|eot_id|>" */
static int role_close(Ctx* c, int* out, int cap) {
	out[0] = c->im_end;
	if (c->llama3)
		return 1;
	int k = encode(c, "\n", out + 1, cap - 1);
	return k < 0 ? 1 : 1 + k;
}

static int chat_system(Ctx* c) {
	int n = 0;
	char text[MAX_LINE + 16];
	c->pos = 0;
	if (c->llama3 && c->g->bos >= 0)
		g_toks[n++] = c->g->bos;   /* <|begin_of_text|> */
	int k = role_open(c, "system", g_toks + n, MAX_TOKENS - n);
	if (k < 0)
		return -1;
	n += k;
	snprintf(text, sizeof(text), "%s", c->system);
	k = encode(c, text, g_toks + n, MAX_TOKENS - n);
	if (k < 0)
		return -1;
	n += k;
	n += role_close(c, g_toks + n, MAX_TOKENS - n);
	return feed(c, g_toks, n);
}

static void conv_clear(Ctx* c) {
	for (int i = 0; i < c->conv_n; i++)
		free(c->conv[i]);
	c->conv_n = 0;
}

/* remember one turn; a message that carries a web reference is kept as
 * just its question */
static void conv_push(Ctx* c, char role, const char* text, int len) {
	if (role == 'U' && !strncmp(text, "Reference (Wikipedia", 20)) {
		const char* q = strstr(text, "\nQuestion: ");
		if (q) {
			len -= (int)(q + 11 - text);
			text = q + 11;
		}
	}
	if (len <= 0)
		return;
	if (c->conv_n == CONV_TURNS) {
		free(c->conv[0]);
		memmove(c->conv, c->conv + 1, sizeof(c->conv[0]) * (CONV_TURNS - 1));
		memmove(c->conv_role, c->conv_role + 1, CONV_TURNS - 1);
		c->conv_n--;
	}
	char* t = (char*)malloc((size_t)len + 1);
	if (!t)
		return;
	memcpy(t, (void*)(uintptr_t)text, (size_t)len);
	t[len] = 0;
	c->conv[c->conv_n] = t;
	c->conv_role[c->conv_n] = role;
	c->conv_n++;
}

static int chat_replay(Ctx* c, const char* role, const char* text, int len);

/* the context is full: a fresh conversation with the newest turns that fit
 * next to the new message and its reply */
static int conv_restart(Ctx* c, int need) {
	if (chat_system(c))
		return -1;
	/* what is left beside the system prompt, the new message and its reply;
	 * ~2.5 characters per token keeps the estimate on the safe side (each
	 * turn also costs ~6 template tokens) */
	int budget = (int)model_ctx(c->m) - c->pos - need - 16;
	int first = c->conv_n, est = 0, pin = 0;
	/* the first message often says who the user is: keep it when it fits */
	if (c->conv_n > 2 && c->conv_role[0] == 'U') {
		int t = (int)strlen(c->conv[0]) * 2 / 5 + 8;
		if (t <= budget / 3) {
			pin = 1;
			est = t;
		}
	}
	while (first > pin) {
		int t = (int)strlen(c->conv[first - 1]) * 2 / 5 + 8;
		if (est + t > budget)
			break;
		est += t;
		first--;
	}
	/* start with a user turn */
	while (first < c->conv_n && c->conv_role[first] != 'U')
		first++;
	int kept = 0;
	if (pin && first > 0 && chat_replay(c, "user", c->conv[0], (int)strlen(c->conv[0])) == 0) {
		/* a user turn needs an answer after it: an acknowledgement keeps the roles alternating */
		chat_replay(c, "assistant", "OK.", 3);
		kept++;
	}
	for (int i = first; i < c->conv_n; i++)
		if (chat_replay(c, c->conv_role[i] == 'U' ? "user" : "assistant", c->conv[i], (int)strlen(c->conv[i])) == 0)
			kept++;
	out_printf("[llm] context full: new context with the last %d turn%s\n", kept, kept == 1 ? "" : "s");
	return 0;
}

static int chat_turn(Ctx* c, const char* line) {
	char text[MAX_LINE + 16];
	int n = 0;
	int k = role_open(c, "user", g_toks + n, MAX_TOKENS - 8);
	if (k < 0)
		return 0;
	n += k;
	snprintf(text, sizeof(text), "%s", line);
	k = encode(c, text, g_toks + n, MAX_TOKENS - n - 24);
	if (k < 0)
		return 0;
	n += k;
	n += role_close(c, g_toks + n, MAX_TOKENS - n);
	k = role_open(c, "assistant", g_toks + n, MAX_TOKENS - n);
	if (k < 0)
		return 0;
	n += k;
	/* qwen3 with thinking off: the template closes an empty think block */
	if (c->think_open >= 0 && c->think_close >= 0 && n + 6 < MAX_TOKENS) {
		g_toks[n++] = c->think_open;
		n += encode(c, "\n\n", g_toks + n, MAX_TOKENS - n);
		g_toks[n++] = c->think_close;
		n += encode(c, "\n\n", g_toks + n, MAX_TOKENS - n);
	}

	/* keep room for the reply; start over when the context is spent */
	if ((uint32_t)(c->pos + n + c->max_new + 4) > model_ctx(c->m)) {
		/* the restart replays through g_toks: keep this message's tokens */
		static int saved[MAX_TOKENS];
		memcpy(saved, g_toks, sizeof(int) * (size_t)n);
		int rr = conv_restart(c, n + c->max_new + 4);
		/* the replayed turns left too little room: none */
		if (!rr && (uint32_t)(c->pos + n + c->max_new + 4) > model_ctx(c->m))
			rr = chat_system(c);
		memcpy(g_toks, saved, sizeof(int) * (size_t)n);
		if (rr)
			return -1;
		if ((uint32_t)(c->pos + n + 4) > model_ctx(c->m)) {
			out_printf("[llm] message too long for the context\n");
			return 0;
		}
	}
	int r = feed(c, g_toks, n);
	if (r)
		return r == -2 ? -1 : 0;
	c->reply_len = 0;
	if (c->reply)
		c->reply[0] = 0;
	c->capture = 1;
	int stop = generate(c, c->im_start);
	c->capture = 0;
	conv_push(c, 'U', line, (int)strlen(line));
	conv_push(c, 'A', c->reply ? c->reply : "", c->reply_len);
	/* the reply ends with <|im_end|>\n in the cache, as the template has it */
	int tail[8], t = 0;
	(void)stop;   /* a reply cut off by the limit is closed the same way */
	t += role_close(c, tail, 8);
	if ((uint32_t)(c->pos + t) <= model_ctx(c->m))
		feed(c, tail, t);
	return 0;
}

static int complete(Ctx* c, const char* line) {
	int n = 0;
	int add_bos = c->g->add_bos >= 0 ? c->g->add_bos : c->g->tok_kind == TOK_SPM;
	c->pos = 0;
	if (add_bos && c->g->bos >= 0)
		g_toks[n++] = c->g->bos;
	int k = encode(c, line, g_toks + n, MAX_TOKENS - n);
	if (k < 0)
		return 0;
	n += k;
	if (c->logits_dump) {
		out_printf("[tokens]");
		for (int i = 0; i < n; i++)
			out_printf(" %d", g_toks[i]);
		out_printf("\n");
	}
	if ((uint32_t)n >= model_ctx(c->m)) {
		out_printf("[llm] prompt longer than the context\n");
		return 0;
	}
	/* echo the prompt, then continue it */
	out_printf("%s", line);
	fflush(stdout);
	if (feed(c, g_toks, n) == -2)
		return -1;
	generate(c, g_toks[n - 1]);
	return 0;
}

/* --tokenize FILE: one test case per line (\\n \\t \\\\ escapes), token
 * ids printed one line per case, for comparison with a reference tokenizer */
static int tokenize_lines(Tok* tok, const char* path) {
	static char file[1 << 16], line[8192], text[8192];
	static int ids[8192];
	int flen = plat_read_file(path, file, (int)sizeof(file) - 1);
	if (flen < 0) {
		out_printf("cannot open %s\n", path);
		return 1;
	}
	file[flen] = 0;
	for (char* cur = file; *cur;) {
		char* nl = strchr(cur, '\n');
		size_t n = nl ? (size_t)(nl - cur) : strlen(cur), o = 0;
		if (n >= sizeof(line))
			n = sizeof(line) - 1;
		__builtin_memcpy(line, cur, n);
		line[n] = 0;
		cur = nl ? nl + 1 : cur + strlen(cur);
		while (n && line[n - 1] == '\r')
			line[--n] = 0;
		for (size_t i = 0; i < n && o + 1 < sizeof(text); i++) {
			if (line[i] == '\\' && i + 1 < n) {
				char e = line[++i];
				text[o++] = e == 'n' ? '\n' : e == 't' ? '\t' : e == 'r' ? '\r' : e;
			} else {
				text[o++] = line[i];
			}
		}
		text[o] = 0;
		int k = tok_encode(tok, text, ids, (int)(sizeof(ids) / sizeof(ids[0])));
		for (int i = 0; i < k; i++)
			out_printf(i ? " %d" : "%d", ids[i]);
		out_printf("\n");
	}
	return 0;
}

static void stats(Ctx* c) {
	model_profile_print();
	out_printf("[llm] prompt: %llu tokens in %llu ms; generated: %llu tokens in %llu ms\n",
		(unsigned long long)c->prompt_tokens, (unsigned long long)(c->prompt_us / 1000),
		(unsigned long long)c->gen_tokens, (unsigned long long)(c->gen_us / 1000));
	src_print_stats(c->src);
}

/* --bench: cost of one forward pass by batch size. If a batch of k costs
 * about one token, the board is memory bound and batching (prompt,
 * speculative decoding) pays; if it costs about k tokens, it is compute bound */
static int run_bench(Model* m, GGUF* g) {
	static const int sizes[] = { 1, 2, 4, 8, 16 };
	int toks[MODEL_MAX_BATCH];
	for (int i = 0; i < MODEL_MAX_BATCH; i++)
		toks[i] = (int)((uint32_t)(1000 + 37 * i) % g->vocab);
	if (!model_forward(m, toks[0], 0)) {
		out_printf("[bench] forward failed\n");
		return 1;
	}
	uint64_t one = 0;
	plat_iso_mark();
	for (unsigned k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
		int n = sizes[k], reps = n == 1 ? 8 : 3, pos = 1;
		uint64_t t0 = plat_us();
		for (int r = 0; r < reps; r++, pos += n)
			if (!model_forward_batch(m, toks, n, pos)) {
				out_printf("[bench] forward failed\n");
				return 1;
			}
		uint64_t us = (plat_us() - t0) / (uint64_t)reps;
		if (n == 1)
			one = us;
		char board[128];
		board_status(board, (int)sizeof(board));
		out_printf("[bench] batch %2d: %6llu ms per pass, %3llu.%02llu tok/s, %llu.%02llu x the cost of one token%s\n", n,
			(unsigned long long)(us / 1000), (unsigned long long)(us ? (uint64_t)n * 1000000 / us : 0),
			(unsigned long long)(us ? (uint64_t)n * 100000000 / us % 100 : 0),
			(unsigned long long)(one ? us / one : 0), (unsigned long long)(one ? us * 100 / one % 100 : 0), board);
	}
	/* one token, software prefetch off and on */
	for (int pf = 0; pf < 2; pf++) {
		g_prefetch = pf;
		uint64_t best = (uint64_t)-1;
		for (int r = 0; r < 6; r++) {
			uint64_t t0 = plat_us();
			if (!model_forward(m, toks[r % MODEL_MAX_BATCH], 1 + r))
				return 1;
			uint64_t us = plat_us() - t0;
			if (us < best)
				best = us;
		}
		out_printf("[bench] prefetch %s: %llu ms per token, %llu.%02llu tok/s\n", pf ? "on " : "off",
			(unsigned long long)(best / 1000), (unsigned long long)(best ? 1000000 / best : 0),
			(unsigned long long)(best ? 100000000 / best % 100 : 0));
	}
	g_prefetch = 0;
	/* jitter: the spread of single token times is what an OS adds on top of
	 * the arithmetic (interrupts, other threads, page faults) */
	{
		enum { NJ = 64 };
		uint64_t t[NJ], sum = 0;
		for (int r = 0; r < NJ; r++) {
			uint64_t t0 = plat_us();
			if (!model_forward(m, toks[r % MODEL_MAX_BATCH], 8 + r))
				return 1;
			t[r] = plat_us() - t0;
			sum += t[r];
		}
		for (int i = 1; i < NJ; i++)
			for (int j = i; j > 0 && t[j - 1] > t[j]; j--) {
				uint64_t x = t[j];
				t[j] = t[j - 1];
				t[j - 1] = x;
			}
		uint64_t mean = sum / NJ, var = 0;
		for (int i = 0; i < NJ; i++)
			var += (t[i] > mean ? t[i] - mean : mean - t[i]) * (t[i] > mean ? t[i] - mean : mean - t[i]);
		var /= NJ;
		uint64_t sd = 0;
		while ((sd + 1) * (sd + 1) <= var)
			sd++;
		out_printf("[bench] jitter, %d single tokens (us): min %llu, median %llu, p95 %llu, max %llu, stddev %llu (%llu.%llu%% of mean)\n",
			NJ, (unsigned long long)t[0], (unsigned long long)t[NJ / 2], (unsigned long long)t[NJ * 95 / 100],
			(unsigned long long)t[NJ - 1], (unsigned long long)sd, (unsigned long long)(mean ? sd * 100 / mean : 0),
			(unsigned long long)(mean ? sd * 1000 / mean % 10 : 0));
	}
	uint64_t one_mbs = 0, all_mbs = 0, tb = model_token_bytes(m);
	if (!model_bw_probe(m, &one_mbs, &all_mbs) && tb)
		out_printf("[bench] memory read: %llu MB/s one thread, %llu MB/s all threads; a token reads %llu MB of "
				   "weights, so the bandwidth ceiling is %llu.%llu tok/s\n",
			(unsigned long long)one_mbs, (unsigned long long)all_mbs, (unsigned long long)(tb >> 20),
			(unsigned long long)((all_mbs << 20) / tb), (unsigned long long)((all_mbs << 20) * 10 / tb % 10));
	char iso[256];
	if (plat_iso_report(iso, (int)sizeof(iso)) > 0)
		out_printf("[isolated %s]\n", iso);
	return 0;
}

/* ---- --serve: where the model runs (stage.c) ---- */

static const char* run_name(int mode) {
	return mode == STAGE_SPLIT ? "split" : mode == STAGE_LOCAL ? "local" : mode == STAGE_REMOTE ? "remote" : "auto";
}

/* plan who holds which layers and load them there: this device alone, or
 * the first layers here and the rest on a worker. A new plan starts a new
 * conversation (the KV caches are per part). 0 = running as planned */
static int head_apply(Ctx* c, int mode, char* msg, int cap) {
	stage_head_poll(c->st);
	StagePeer* w = stage_head_pick(c->st);
	StagePlan plan;
	char why[200];
	/* a worker known only by address (--peer): ask it what it can hold */
	if (w && !w->budget && mode != STAGE_LOCAL) {
		char e[160];
		if (stage_head_connect(c->st, w, e, (int)sizeof(e))) {
			out_printf("[stage] %s\n", e);
			w = NULL;
		}
	}
	if (stage_plan(c->g, mode, c->local_budget, c->local_bw, w, &plan, why, (int)sizeof(why))) {
		snprintf(msg, (size_t)cap, "%s", why);
		return -1;
	}
	c->run_mode = mode;
	int same = c->m && plan.split == c->plan.split && plan.k == c->plan.k &&
		(!plan.split || (c->st->loaded && c->st->fd >= 0 && c->st->link >= 0 && &c->st->peers[c->st->link] == w));
	if (same) {
		snprintf(c->plan_why, sizeof(c->plan_why), "%s", why);
		snprintf(msg, (size_t)cap, "%s", why);
		return 0;
	}
	out_printf("[stage] plan (%s): %s\n", run_name(mode), why);
	if (c->m) {
		model_close(c->m);
		c->m = NULL;
	}
	char err[150] = "";
	Model* m = NULL;
	if (plan.split) {
		if (stage_head_connect(c->st, w, err, (int)sizeof(err)) == 0 &&
			stage_head_load(c->st, plan.k, c->g->n_layers, c->ctx_len, err, (int)sizeof(err)) == 0) {
			m = model_open_part(c->src, c->g, c->ctx_len, c->threads, 0, plan.k, 1, err, (int)sizeof(err));
			if (m)
				model_set_remote(m, stage_remote, c->st);
		}
		if (!m)
			stage_head_disconnect(c->st);
	} else {
		stage_head_disconnect(c->st);   /* the worker gives its cache back */
		m = model_open(c->src, c->g, MODE_AUTO, c->ctx_len, c->threads, err, (int)sizeof(err));
	}
	if (!m && plan.split &&
		stage_plan(c->g, STAGE_LOCAL, c->local_budget, c->local_bw, NULL, &plan, why, (int)sizeof(why)) == 0) {
		/* the split did not come up: this device alone, when it can */
		out_printf("[stage] %s; running on this device alone\n", err);
		m = model_open(c->src, c->g, MODE_AUTO, c->ctx_len, c->threads, why, (int)sizeof(why));
		snprintf(why, sizeof(why), "the split failed (%s): this device alone", err);
	}
	if (!m) {
		snprintf(msg, (size_t)cap, "%s", err);
		c->plan.split = 0;
		return -1;
	}
	c->m = m;
	c->plan = plan;
	c->st->lost = 0;
	model_print(m);
	/* what this device no longer needs leaves the weight cache (the monitor
	 * shows it free); chunks the new model maps stay */
	int dropped = src_drop(c->src);
	if (dropped > 0)
		out_printf("[stage] %d cache chunks freed on this device\n", dropped);
	else if (dropped < 0)
		out_printf("[stage] the kernel refused to drop cached chunks (%d)\n", dropped);
	if (plan.split && plan.k == 0)
		snprintf(c->where, sizeof(c->where), "%s runs the model (all %u layers); %s: tokens only",
			c->st->peers[c->st->link].name, c->g->n_layers, c->name);
	else if (plan.split)
		snprintf(c->where, sizeof(c->where), "split: %s layers 0-%u + %s layers %u-%u", c->name, plan.k - 1,
			c->st->peers[c->st->link].name, plan.k, c->g->n_layers - 1);
	else
		snprintf(c->where, sizeof(c->where), "%s alone", c->name);
	snprintf(c->plan_why, sizeof(c->plan_why), "%s", why);
	snprintf(msg, (size_t)cap, "%s", why);
	if (c->chat)
		chat_system(c);
	else
		c->pos = 0;
	return 0;
}

/* every turn of the serve loop: workers come and go */
static void serve_tick(void* ctx) {
	Ctx* c = (Ctx*)ctx;
	stage_head_poll(c->st);
	uint64_t now = plat_us() / 1000;
	if (now < c->next_replan_ms)
		return;
	/* the split lost its worker (or the model is not loaded at all): plan
	 * again; auto falls back to this device or another worker */
	if (!c->m || (c->plan.split && (c->st->lost || c->st->fd < 0))) {
		c->next_replan_ms = now + 5000;
		char msg[200];
		out_printf("[stage] %s; planning again\n", c->m ? "the split lost its worker" : "no model loaded");
		if (head_apply(c, c->run_mode == STAGE_SPLIT && !c->m ? STAGE_SPLIT : c->run_mode, msg, (int)sizeof(msg)))
			out_printf("[stage] %s\n", msg);
	}
}

static int serve_set_run(void* ctx, const char* mode, char* msg, int cap) {
	Ctx* c = (Ctx*)ctx;
	int md = !strcmp(mode, "split") ? STAGE_SPLIT : !strcmp(mode, "local") ? STAGE_LOCAL
		: !strcmp(mode, "remote") ? STAGE_REMOTE : STAGE_AUTO;
	return head_apply(c, md, msg, cap);
}

/* a worker by address (the page's "Add device"); split now if asked to */
static int serve_add_peer(void* ctx, const char* ip, char* msg, int cap) {
	Ctx* c = (Ctx*)ctx;
	if (stage_head_add_static(c->st, ip)) {
		snprintf(msg, (size_t)cap, "'%s' is not an IPv4 address", ip);
		return -1;
	}
	stage_head_poll(c->st);
	/* ask it at once what it holds, so the page shows it */
	for (int i = 0; i < c->st->npeers; i++) {
		StagePeer* p = &c->st->peers[i];
		int port = ST_PORT;
		if (p->is_static && p->ip == stage_parse_ip(ip, &port) && !p->budget) {
			char e[160];
			if (stage_head_connect(c->st, p, e, (int)sizeof(e))) {
				snprintf(msg, (size_t)cap, "%s (is llmchat --worker running there?)", e);
				return -1;
			}
		}
	}
	if (c->run_mode == STAGE_SPLIT)
		return head_apply(c, STAGE_SPLIT, msg, cap);
	snprintf(msg, (size_t)cap, "added %s; choose Split across devices to use it", ip);
	return 0;
}

/* one earlier turn of a saved chat into the conversation (no reply) */
static int chat_replay(Ctx* c, const char* role, const char* text, int len) {
	char buf[MAX_LINE + 16];
	int n = 0;
	if (len > MAX_LINE - 1)
		len = MAX_LINE - 1;
	int e = role_open(c, role, g_toks + n, MAX_TOKENS - 8);
	if (e < 0)
		return 0;
	n += e;
	/* qwen3: replies sit behind an empty think block, as live ones do */
	if (role[0] == 'a' && c->think_open >= 0 && c->think_close >= 0) {
		g_toks[n++] = c->think_open;
		n += encode(c, "\n\n", g_toks + n, MAX_TOKENS - n);
		g_toks[n++] = c->think_close;
		n += encode(c, "\n\n", g_toks + n, MAX_TOKENS - n);
	}
	memcpy(buf, (void*)(uintptr_t)text, (size_t)len);   /* XEClib: non-const src */
	buf[len] = 0;
	e = encode(c, buf, g_toks + n, MAX_TOKENS - n - 8);
	if (e < 0)
		return 0;
	n += e;
	n += role_close(c, g_toks + n, MAX_TOKENS - n);
	/* keep room for the new message and its reply */
	if ((uint32_t)(c->pos + n + c->max_new + 64) > model_ctx(c->m))
		return 0;
	return feed(c, g_toks, n);
}

/* --serve: one chat turn for a phone (serve.c streams the reply). A saved
 * chat reopened on the phone sends its recent turns first, each as 0x1F,
 * 'U' or 'A', text; the last 'U' is the new message */
/* put a Wikipedia reference for the question ahead of it (web.c); to the
 * phone a note says where it came from, the terminal gets a log line */
static void web_augment(char* line, int cap, int phone) {
	static char ref[1400];
	char title[128], q[MAX_LINE];
	if (web_lookup(line, title, (int)sizeof(title), ref, (int)sizeof(ref))) {
		if (phone) {
			static const char none[] = "*(nothing found on the web; answering from the model)*\n\n";
			serve_token(none, sizeof(none) - 1);
		}
		return;
	}
	snprintf(q, sizeof(q), "%s", line);
	snprintf(line, (size_t)cap,
		"Reference (Wikipedia, \"%s\"):\n%s\n\nAnswer the question using the reference where it helps.\nQuestion: %s",
		title, ref, q);
	if (phone) {
		char note[200];
		int n = snprintf(note, sizeof(note), "*From Wikipedia: %s*\n\n", title);
		serve_token(note, (size_t)n);
	} else {
		out_printf("[web: Wikipedia \"%s\"]\n", title);
	}
}

static int serve_turn_inner(void* ctx, const char* text, int fresh) {
	Ctx* c = (Ctx*)ctx;
	char line[MAX_LINE];
	if (fresh)
		conv_clear(c);   /* a new chat on the phone */
	if (text[0] == 0x1F) {
		const char* last = NULL;
		int last_len = 0;
		if (c->m && c->chat && fresh && chat_system(c) == 0)
			fresh = 0;
		for (const char* p = text; *p == 0x1F;) {
			const char* q = strchr(p + 1, 0x1F);
			int len = (int)(q ? q - p : (long)strlen(p)) - 2;
			if (len >= 0 && p[1] == 'U') {
				if (last && c->m && c->chat && !fresh) {
					chat_replay(c, "user", last, last_len);   /* the one before: history */
					conv_push(c, 'U', last, last_len);
				}
				last = p + 2;
				last_len = len;
			} else if (len >= 0 && p[1] == 'A' && last && c->m && c->chat && !fresh) {
				/* the reply that belongs to the user turn just kept */
				chat_replay(c, "user", last, last_len);
				chat_replay(c, "assistant", p + 2, len);
				conv_push(c, 'U', last, last_len);
				conv_push(c, 'A', p + 2, len);
				last = NULL;
			}
			if (!q)
				break;
			p = q;
		}
		if (!last)
			last = "", last_len = 0;
		if (last_len > (int)sizeof(line) - 1)
			last_len = (int)sizeof(line) - 1;
		memcpy(line, (void*)(uintptr_t)last, (size_t)last_len);
		line[last_len] = 0;
	} else {
		snprintf(line, sizeof(line), "%s", text);
	}
	c->last_n = c->last_us = 0;
	if (!c->m) {
		const char* m = "The model is not loaded (no device can hold it right now).";
		serve_token(m, strlen(m));
		return 0;
	}
	if (g_serve_web && c->chat && line[0])
		web_augment(line, (int)sizeof(line), 1);
	int r = 0;
	for (int attempt = 0; attempt < 2; attempt++) {
		c->st->remote_us = c->st->remote_passes = 0;
		if (!c->chat)
			r = complete(c, line);
		else if (fresh && chat_system(c))
			r = -1;
		else
			r = chat_turn(c, line);
		c->last_remote_us = c->st->remote_us;
		/* the other device went away mid-reply: plan again (this device
		 * alone, or another worker) and answer the same message there */
		if (!(c->plan.split && c->st->lost) || attempt)
			break;
		static const char note[] = "\n[the other device went away; answering on this device]\n";
		serve_token(note, sizeof(note) - 1);
		char msg[200];
		if (head_apply(c, c->run_mode, msg, (int)sizeof(msg)) || !c->m) {
			serve_token(msg, strlen(msg));
			break;
		}
		fresh = 0;   /* head_apply started the new conversation */
	}
	return r;
}

/* one chat reply, and its row in CHATnn.CSV: up_ms is plat_us() (the counter
 * the monitor's MONnn.CSV / PRCnn.CSV use), so the rows join on it */
static int serve_turn(void* ctx, const char* text, int fresh) {
	Ctx* c = (Ctx*)ctx;
	uint64_t t0 = plat_us();
	c->first_us = 0;
	int r = serve_turn_inner(ctx, text, fresh);
	if (c->chatlog < 0)
		return r;
	uint64_t t1 = plat_us();
	char where[200], line[512];
	int k = 0;
	where[k++] = '"';
	for (const char* p = c->where; *p && k < (int)sizeof(where) - 3; p++) {
		if (*p == '"')
			where[k++] = '"';
		where[k++] = *p;
	}
	where[k++] = '"';
	where[k] = 0;
	char first[24] = "", tps[24] = "";
	if (c->first_us)
		snprintf(first, sizeof(first), "%llu", (unsigned long long)(c->first_us / 1000));
	if (c->last_us) {
		uint64_t x100 = c->last_n * 100000000ull / c->last_us;   /* no %f in every libc here */
		snprintf(tps, sizeof(tps), "%llu.%02llu", (unsigned long long)(x100 / 100), (unsigned long long)(x100 % 100));
	}
	snprintf(line, sizeof(line), "%llu,%s,%llu,%llu,%llu,%s,%d,%s,%s,\"%s\"\r\n", (unsigned long long)(t0 / 1000), first,
		(unsigned long long)(t1 / 1000), (unsigned long long)c->last_prompt_n, (unsigned long long)c->last_n, tps,
		g_serve_web, run_name(c->run_mode), where, g_serve_client);
	if (plat_log_append(c->chatlog, line))
		c->chatlog = -1;
	return r;
}

/* s into JSON string content: no quotes, backslashes or control bytes */
static void json_safe(char* out, int cap, const char* s) {
	int o = 0;
	for (; *s && o + 1 < cap; s++)
		if (*s != '"' && *s != '\\' && (unsigned char)*s >= 0x20)
			out[o++] = *s;
	out[o] = 0;
}

static int serve_status(void* ctx, char* buf, int cap) {
	Ctx* c = (Ctx*)ctx;
	uint64_t us = c->last_us, n = c->last_n;
	uint64_t tps100 = us ? n * 100000000u / us : 0;
	char name[80], where[260], why[240], peers[200];
	json_safe(name, (int)sizeof(name), c->g->name[0] ? c->g->name : c->g->arch);
	char wbuf[260];
	if (c->plan.split && us && c->last_remote_us)
		snprintf(wbuf, sizeof(wbuf), "%s (%llu%% of the time on %s)", c->where,
			(unsigned long long)(c->last_remote_us * 100 / us), c->st->link >= 0 ? c->st->peers[c->st->link].name : "it");
	else
		snprintf(wbuf, sizeof(wbuf), "%s", c->where);
	json_safe(where, (int)sizeof(where), wbuf);
	json_safe(why, (int)sizeof(why), c->plan_why);
	int o = 0;
	peers[0] = 0;
	for (int i = 0; i < c->st->npeers && o + 60 < (int)sizeof(peers); i++) {
		const StagePeer* p = &c->st->peers[i];
		char ip[20];
		stage_ip_text(p->ip, ip, (int)sizeof(ip));
		char one[80];
		snprintf(one, sizeof(one), "%s%s (%s, %llu MiB%s)", o ? ", " : "", p->name, ip,
			(unsigned long long)(p->budget >> 20), p->usable ? "" : ", other model");
		json_safe(peers + o, (int)sizeof(peers) - o, one);
		o = (int)strlen(peers);
	}
	return snprintf(buf, (size_t)cap,
		"\"model\":\"%s\",\"tokens\":%llu,\"tps\":\"%llu.%02llu\",\"prompt_tokens\":%llu,\"prompt_ms\":%llu,"
		"\"context\":%d,\"context_max\":%u,\"where\":\"%s\",\"run\":\"%s\",\"plan\":\"%s\",\"peers\":\"%s\"",
		name, (unsigned long long)n, (unsigned long long)(tps100 / 100), (unsigned long long)(tps100 % 100),
		(unsigned long long)c->last_prompt_n, (unsigned long long)(c->last_prompt_us / 1000), c->pos,
		c->m ? model_ctx(c->m) : c->ctx_len, where, run_name(c->run_mode), why, peers);
}

static void usage(void) {
	out_printf("usage: llmchat [MODEL] [-t temp] [-p topp] [-n max] [-c ctx] [-m|-r|-s] [-T threads] [-y system]\n"
		   "               [--seed N] [--spec N] [--logits] [--apitest] [--bench] [--prefetch] [-i prompt...]\n"
		   "  --spec N     lookup speculative decoding, up to N drafted tokens per pass (default 5, 0 off)\n"
		   "  --serve [PORT]  chat page for phones on the same network (default port 8080)\n"
		   "  --name NAME  this device's name on that page\n"
		   "  --run auto|split|local  --serve: where the model runs (default auto: split only if it\n"
		   "               does not fit here); workers are found on the network\n"
		   "  --peer IP[:PORT]  --serve: a worker at a fixed address (repeatable)\n"
		   "  --worker [PORT]   hold some of the model's layers for a --serve device (default 47900)\n"
		   "  MODEL is /dev/wstoreN (the kernel weight store, default %s) or a GGUF file\n",
		plat_default_model() ? plat_default_model() : "none");
}

int main(int argc, char** argv) {
	const char* path = plat_default_model();
	float temp = -1.0f, topp = 0.8f;
	int max_new = 256, mode = MODE_AUTO, apitest = 0, logits_dump = 0, web_all = 0, threads = plat_default_threads();
	int selftest = 0, maptest = 0, bench = 0, verify = 0, spec = 5;
	const char* tokenize_file = NULL;
	const char* pre_override = NULL;
	uint32_t ctx = 0;
	uint64_t seed = 0;
	const char* system = NULL;   /* -y, else the model family's default */
	static char oneshot[MAX_LINE];
	int have_oneshot = 0;
	int serve_port = 0, threads_set = 0, worker_port = 0, run_mode = STAGE_AUTO;
	const char* serve_name = "xeneva";
	const char* peers[STAGE_MAX_PEERS];
	int npeers = 0;

	/* Init/--term pass the first user argument as argv[0] (the command
	 * name is stripped); other loaders pass the program path there. Skip
	 * argv[0] only when it is the program (as Process/ping does) */
	int first = argc > 0 && argv[0] && (strstr(argv[0], ".exe") || strstr(argv[0], "llmchat")) ? 1 : 0;
	for (int i = first; i < argc; i++) {
		const char* a = argv[i];
		const char* v = i + 1 < argc ? argv[i + 1] : NULL;
		if (!strcmp(a, "-t") && v) { temp = (float)atof(v); i++; }
		else if (!strcmp(a, "-p") && v) { topp = (float)atof(v); i++; }
		else if (!strcmp(a, "-n") && v) { max_new = atoi(v); i++; }
		else if (!strcmp(a, "-c") && v) { ctx = (uint32_t)atoi(v); i++; }
		else if (!strcmp(a, "-T") && v) { threads = atoi(v); threads_set = 1; i++; }
		else if (!strcmp(a, "-y") && v) { system = v; i++; }
		else if (!strcmp(a, "--seed") && v) { seed = parse_u64(v); i++; }
		else if (!strcmp(a, "-s")) mode = MODE_STREAM;
		else if (!strcmp(a, "-r")) mode = MODE_RESIDENT;
		else if (!strcmp(a, "-m")) mode = MODE_MAP;
		else if (!strcmp(a, "--apitest")) apitest = 1;
		else if (!strcmp(a, "--selftest")) selftest = 1;
		else if (!strcmp(a, "--bench")) bench = 1;
		else if (!strcmp(a, "--spec") && v) { spec = atoi(v); i++; }
		else if (!strcmp(a, "--prefetch")) g_prefetch = 1;
		else if (!strcmp(a, "--trace")) g_trace = 1;
		else if (!strcmp(a, "--maptest-write")) maptest = 1;
		else if (!strcmp(a, "--verify")) verify = 1;
		else if (!strcmp(a, "--tokenize") && v) { tokenize_file = v; i++; }
		else if (!strcmp(a, "--pre") && v) { pre_override = v; i++; }   /* testing */
		else if (!strcmp(a, "--serial")) g_out_mirror = 1;
		else if (!strcmp(a, "--serve")) {
			serve_port = 8080;
			if (v && v[0] >= '1' && v[0] <= '9') { serve_port = atoi(v); i++; }
		}
		else if (!strcmp(a, "--name") && v) { serve_name = v; i++; }
		else if (!strcmp(a, "--worker")) {
			worker_port = ST_PORT;
			if (v && v[0] >= '1' && v[0] <= '9') { worker_port = atoi(v); i++; }
		}
		else if (!strcmp(a, "--peer") && v) { if (npeers < STAGE_MAX_PEERS) peers[npeers++] = v; i++; }
		else if (!strcmp(a, "--run") && v) {
			run_mode = !strcmp(v, "split") ? STAGE_SPLIT : !strcmp(v, "local") ? STAGE_LOCAL
				: !strcmp(v, "remote") ? STAGE_REMOTE : STAGE_AUTO;
			i++;
		}
		else if (!strcmp(a, "--profile")) g_profile = 1;
		else if (!strcmp(a, "--logits")) logits_dump = 1;
		else if (!strcmp(a, "--web")) web_all = 1;
		else if (!strcmp(a, "--logits=batch")) logits_dump = 2;   /* prompt still batched */
		else if (!strcmp(a, "-i")) {
			/* the rest of the line is the prompt (terminal launchers split
			 * on spaces and do not quote) */
			size_t used = 0;
			for (i++; i < argc; i++) {
				size_t l = strlen(argv[i]);
				if (used + l + 2 >= sizeof(oneshot))
					break;
				if (used)
					oneshot[used++] = ' ';
				memcpy(oneshot + used, argv[i], l);
				used += l;
			}
			oneshot[used] = 0;
			have_oneshot = 1;
		} else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
			usage();
			return 0;
		} else if (a[0] != '-') {
			path = a;
		} else {
			usage();
			return 2;
		}
	}
	if (!path) {
		usage();
		return 2;
	}
	/* a server shares the device: core 0 (network, Wi-Fi, USB, the desktop)
	 * stays free, compute stays on the reserved cores */
	if ((serve_port || worker_port) && !threads_set && plat_isolated_cores() > 0)
		threads = plat_isolated_cores();
	/* on reserved cores the main thread takes the first one, worker i
	 * the (i + 1)th: each core runs one thread and drops its tick. A
	 * worker binds only after its start-up (stage_worker_run): reading the
	 * model header is a long loop of weight store syscalls, and from a
	 * tickless reserved core that loop starved core 0 on the Pi 3 (the
	 * desktop froze for good) */
	int bound = worker_port ? 0 : plat_bind_thread(0) == 0;

	char err[256];
	Src* src = src_open(path, err, sizeof(err));
	if (!src) {
		out_printf("[llm] %s: %s\n", path, err);
		return 1;
	}
	src_print_info(src);
	if (apitest) {
		int r = src_apitest(src);
		src_close(src);
		return r;
	}
	if (maptest)
		return src_maptest_write(src);
	if (verify) {
		int r = src_verify_map(src);
		src_close(src);
		return r;
	}
	if (selftest) {
		/* the API test in a child that exits holding a pin lease: the
		 * kernel has to give that lease back when the child is gone */
		uint64_t before = src_leases_reclaimed(src);
		if (plat_run_self(path, "--apitest", g_out_mirror ? "--serial" : NULL) != 0) {
			out_printf("[selftest] cannot run the API test child\n");
		} else {
			uint64_t after = src_leases_reclaimed(src);
			out_printf("[selftest] pin + map leases of the exited child released by the kernel: %s (%llu -> %llu)\n",
				after >= before + 2 ? "yes" : "NO", (unsigned long long)before, (unsigned long long)after);
			before = after;
			plat_run_self(path, "--maptest-write", g_out_mirror ? "--serial" : NULL);
			after = src_leases_reclaimed(src);
			out_printf("[selftest] child killed for writing its read-only mapping; lease released: %s (%llu -> %llu)\n",
				after > before ? "yes" : "NO", (unsigned long long)before, (unsigned long long)after);
		}
	}

	static GGUF g;
	uint64_t t0 = plat_us();
	if (gguf_load(src, &g, err, sizeof(err))) {
		out_printf("[llm] %s: %s\n", path, err);
		src_close(src);
		return 1;
	}
	if (pre_override)
		snprintf(g.tok_pre, sizeof(g.tok_pre), "%s", pre_override);
	/* a worker: layers for whichever --serve device asks, until killed.
	 * It sees only hidden states: no tokenizer */
	if (worker_port)
		return stage_worker_run(worker_port, serve_name, src, &g, threads > 0 ? threads : 1);
	Tok* tok = tok_build(&g, err, sizeof(err));
	if (!tok) {
		out_printf("[llm] tokenizer: %s\n", err);
		return 1;
	}
	if (tokenize_file)
		return tokenize_lines(tok, tokenize_file);
	uint32_t ctx_len = ctx ? ctx : 1024;
	if (g.ctx && ctx_len > g.ctx)
		ctx_len = g.ctx;
	/* --serve plans first (this device alone, or split with a worker) and
	 * opens the model then (head_apply) */
	Model* m = NULL;
	if (!serve_port) {
		m = model_open(src, &g, mode, ctx_len, threads > 0 ? threads : 1, err, sizeof(err));
		if (!m) {
			out_printf("[llm] %s\n", err);
			return 1;
		}
		model_print(m);
	}
	if (bound && !plat_isolated_cores()) {
		out_printf("[llm] threads pinned one per core\n");
	} else if (bound) {
		int iso = plat_isolated_cores(), n = threads > 0 ? threads : 1;
		out_printf("[llm] %d thread%s on isolated cores%s, one per core\n", n < iso ? n : iso, (n < iso ? n : iso) > 1 ? "s" : "",
			n > iso ? " + core 0" : "");
	}
	out_printf("[llm] ready in %llu ms\n", (unsigned long long)((plat_us() - t0) / 1000));
	{
		char board[128];
		board_status(board, (int)sizeof(board));
		if (board[0])
			out_printf("[llm] board%s\n", board);
	}

	Ctx c;
	memset(&c, 0, sizeof(c));
	c.m = m;
	c.tok = tok;
	c.g = &g;
	c.src = src;
	c.max_new = max_new > 0 ? max_new : 256;
	c.logits_dump = logits_dump;
	if (!system)
		system = !strcmp(g.arch, "qwen2") ? "You are Qwen, created by Alibaba Cloud. You are a helpful assistant."
				 : !strcmp(g.arch, "qwen3") ? "You are a helpful assistant."
				 : tok_find(tok, "<|eot_id|>") >= 0 ? "You are a helpful assistant. Answer accurately and concisely."
										  : "You are a helpful AI assistant named SmolLM, trained by Hugging Face";
	c.system = system;
	c.hist = (int*)calloc(ctx_len, sizeof(int));
	c.reply = (char*)malloc(REPLY_CAP);
	c.chatlog = -1;
	c.spec_max = spec > MODEL_SPEC_BATCH - 1 ? MODEL_SPEC_BATCH - 1 : spec;
	c.spec_p = 128;
	if (!c.hist) {
		out_printf("[llm] out of memory\n");
		return 1;
	}
	c.im_start = tok_find(tok, "<|im_start|>");
	c.im_end = tok_find(tok, "<|im_end|>");
	if (c.im_start < 0) {
		/* Llama 3 instruct: header tokens around the role, <|eot_id|> ends a turn */
		int hs = tok_find(tok, "<|start_header_id|>"), he = tok_find(tok, "<|end_header_id|>"),
			eot = tok_find(tok, "<|eot_id|>");
		if (hs >= 0 && he >= 0 && eot >= 0) {
			c.llama3 = 1;
			c.im_start = hs;
			c.im_end = eot;
			c.hdr_end = he;
		}
	}
	c.think_open = c.think_close = -1;
	if (!strcmp(g.arch, "qwen3")) {
		c.think_open = tok_find(tok, "<think>");
		c.think_close = tok_find(tok, "</think>");
	}
	int chat = c.im_start >= 0 && c.im_end >= 0;
	if (temp < 0)
		temp = chat ? 0.7f : 0.0f;
	if (bench && m)
		return run_bench(m, &g);
	c.smp = sampler_new((int)g.vocab, temp, topp, seed ? seed : plat_us());
	g_toks = (int*)malloc(MAX_TOKENS * sizeof(int));
	if (!c.smp || !g_toks) {
		out_printf("[llm] out of memory\n");
		return 1;
	}
	if (!chat)
		c.im_end = -1;

	c.chat = chat;
	if (!serve_port && chat && chat_system(&c)) {
		out_printf("[llm] cannot set up the conversation\n");
		return 1;
	}

	int rc = 0;
	if (serve_port) {
		c.st = stage_head_new(&g);
		if (!c.st) {
			out_printf("[llm] out of memory\n");
			return 1;
		}
		for (int i = 0; i < npeers; i++)
			if (stage_head_add_static(c.st, peers[i]))
				out_printf("[stage] --peer %s: not an IPv4 address\n", peers[i]);
		c.name = serve_name;
		c.threads = threads > 0 ? threads : 1;
		c.ctx_len = ctx_len;
		c.local_budget = src_pin_budget(src);
		if (!c.local_budget)
			c.local_budget = src_size(src);   /* no weight cache: the whole file is readable */
		c.local_bw = stage_bw_probe();
		out_printf("[stage] this device: cache can map %llu MiB, %u MB/s; run %s\n",
			(unsigned long long)(c.local_budget >> 20), c.local_bw, run_name(run_mode));
		/* plan; when the model needs a worker that has not shown up yet,
		 * listen for its beacon and try again */
		char msg[200];
		while (head_apply(&c, run_mode, msg, (int)sizeof(msg))) {
			out_printf("[stage] %s; waiting for a worker\n", msg);
			for (int i = 0; i < 30; i++) {
				stage_head_poll(c.st);
				plat_sleep_ms(100);
			}
		}
		ServeHooks h;
		memset(&h, 0, sizeof(h));
		h.ctx = &c;
		h.turn = serve_turn;
		h.status = serve_status;
		h.set_run = serve_set_run;
		h.tick = serve_tick;
		h.add_peer = serve_add_peer;
		h.name = serve_name;
		char logpath[64];
		c.chatlog = plat_log_open("CHAT", "up_ms_start,up_ms_first_token,up_ms_end,prompt_tokens,gen_tokens,tok_per_s,web,run,where,client",
			logpath, (int)sizeof(logpath));
		if (c.chatlog >= 0)
			out_printf("[serve] chat log: %s\n", logpath);
		rc = serve_run(serve_port, &h);
		m = c.m;
	} else if (have_oneshot) {
		if (chat) {
			out_printf("> %s\n", oneshot);
			static char wl[MAX_LINE];
			snprintf(wl, sizeof(wl), "%s", oneshot);
			if (web_all)
				web_augment(wl, (int)sizeof(wl), 0);
			rc = chat_turn(&c, wl);
		} else {
			rc = complete(&c, oneshot);
		}
		stats(&c);
	} else {
		out_printf(chat ? "[llm] chat with %s -- /web QUESTION, /reset, /stats, /quit\n"
					: "[llm] %s: type the start of a story -- /stats, /quit\n",
			g.name[0] ? g.name : "the model");
		char line[MAX_LINE];
		for (;;) {
			out_printf("\n> ");
			fflush(stdout);
			if (plat_readline(line, sizeof(line)) < 0)
				break;
			if (!line[0])
				continue;
			if (!strcmp(line, "/quit") || !strcmp(line, "/exit"))
				break;
			if (!strcmp(line, "/stats")) {
				stats(&c);
				continue;
			}
			if (!strcmp(line, "/reset")) {
				conv_clear(&c);
				if (chat)
					chat_system(&c);
				out_printf("[llm] conversation reset\n");
				continue;
			}
			if (chat && (web_all || !strncmp(line, "/web ", 5))) {
				if (!strncmp(line, "/web ", 5))
					memmove(line, line + 5, strlen(line + 5) + 1);
				web_augment(line, (int)sizeof(line), 0);
			}
			if ((chat ? chat_turn(&c, line) : complete(&c, line)) < 0) {
				rc = 1;
				break;
			}
		}
	}
	if (m)
		model_close(m);
	sampler_free(c.smp);
	tok_free(tok);
	gguf_free(&g);
	src_close(src);
	free(g_toks);
	return rc;
}
