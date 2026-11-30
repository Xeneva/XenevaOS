/*
 * tok.c -- tokenizers for GGUF vocabularies.
 *
 *  "llama" (SentencePiece BPE): spaces become U+2581, every code point maps
 *  to its piece (bytes without one fall back to <0xXX> tokens), then the
 *  adjacent pair whose concatenation scores highest is merged until none
 *  is in the vocabulary (the llama2.c algorithm).
 *
 *  "gpt2" (byte level BPE): the text is split into words GPT-2 style
 *  (contractions, letters with one leading space, single digits, other
 *  symbols, whitespace), each byte is mapped to its printable stand-in
 *  (bytes_to_unicode), and the pair with the lowest merge rank is merged
 *  repeatedly. Non-ASCII bytes count as letters, which is close to the
 *  Unicode classes for the scripts these small models handle.
 *
 * Lookups go through one open addressing table (vocabulary string -> id)
 * and one for merges ((left id, right id) -> rank, result id), both sized
 * to a power of two at least twice the entries: O(1) expected per probe.
 * Encoding a word of n symbols costs O(n^2) probes, words are short.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "llm.h"
#include "tok_unicode.h"

typedef struct MergeSlot {
	uint64_t key;      /* (left << 32 | right) + 1, 0 = empty */
	uint32_t rank;
	uint32_t result;
} MergeSlot;

enum { PRE_GPT2, PRE_SMOLLM, PRE_LLAMA3, PRE_QWEN2 };

struct Tok {
	const GGUF* g;
	int kind;
	int32_t* vhash;      /* vocab table: token id or -1 */
	uint32_t vmask;
	MergeSlot* mhash;
	uint32_t mmask;
	int byte_tok[256];   /* SPM <0xXX> pieces, GPT-2 byte stand-ins */
	uint8_t byte_of_cp[512];   /* GPT-2: stand-in code point -> byte */
	uint16_t cp_of_byte[256];
	int space_tok;       /* SPM: the U+2581 piece */
	int pre;             /* BPE pre-tokenizer: PRE_* */
	int* work;           /* scratch symbol buffer */
	int work_cap;
	char* sbuf;          /* scratch string for pair lookups */
};

static uint32_t fnv(const char* s, uint32_t n) {
	uint32_t h = 2166136261u;
	for (uint32_t i = 0; i < n; i++) {
		h ^= (uint8_t)s[i];
		h *= 16777619u;
	}
	return h;
}

static const char* piece(const Tok* t, int id, uint32_t* len) {
	*len = t->g->tok_len[id];
	return t->g->tok_arena + t->g->tok_off[id];
}

static int vlookup(const Tok* t, const char* s, uint32_t n) {
	uint32_t i = fnv(s, n) & t->vmask;
	for (;;) {
		int id = t->vhash[i];
		if (id < 0)
			return -1;
		uint32_t l;
		const char* p = piece(t, id, &l);
		if (l == n && !memcmp(p, s, n))
			return id;
		i = (i + 1) & t->vmask;
	}
}

int tok_find(Tok* t, const char* s) { return vlookup(t, s, (uint32_t)strlen(s)); }

int tok_is_control(Tok* t, int id) {
	/* 3 = CONTROL, 4 = USER_DEFINED in llama.cpp's token types */
	return t->g->types && id >= 0 && (uint32_t)id < t->g->n_tokens && t->g->types[id] == 3;
}

static uint64_t mkey(int a, int b) { return (((uint64_t)(uint32_t)a << 32) | (uint32_t)b) + 1; }

static uint32_t mhash_of(uint64_t k) {
	k ^= k >> 33;
	k *= 0xFF51AFD7ED558CCDULL;
	k ^= k >> 33;
	return (uint32_t)k;
}

static MergeSlot* mlookup(const Tok* t, int a, int b) {
	uint64_t k = mkey(a, b);
	uint32_t i = mhash_of(k) & t->mmask;
	for (;;) {
		MergeSlot* s = &t->mhash[i];
		if (!s->key)
			return NULL;
		if (s->key == k)
			return s;
		i = (i + 1) & t->mmask;
	}
}

/* UTF-8 encode a code point (< 0x800 is all GPT-2 stand-ins need) */
static int utf8_put(char* out, uint32_t cp) {
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	}
	out[0] = (char)(0xE0 | (cp >> 12));
	out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
	out[2] = (char)(0x80 | (cp & 0x3F));
	return 3;
}

static int utf8_len(uint8_t c) {
	if (c < 0x80) return 1;
	if ((c & 0xE0) == 0xC0) return 2;
	if ((c & 0xF0) == 0xE0) return 3;
	if ((c & 0xF8) == 0xF0) return 4;
	return 1;   /* stray continuation byte: on its own */
}

Tok* tok_build(const GGUF* g, char* err, int errlen) {
	Tok* t = (Tok*)calloc(1, sizeof(Tok));
	if (!t) {
		snprintf(err, (size_t)errlen, "out of memory");
		return NULL;
	}
	t->g = g;
	t->kind = g->tok_kind;
	/* tokenizer.ggml.pre names the pre-tokenizer regex */
	t->pre = !strcmp(g->tok_pre, "smollm") ? PRE_SMOLLM :
		(!strcmp(g->tok_pre, "llama-bpe") || !strcmp(g->tok_pre, "llama3")) ? PRE_LLAMA3 :
		!strcmp(g->tok_pre, "qwen2") ? PRE_QWEN2 : PRE_GPT2;
	if (t->kind == TOK_BPE && g->tok_pre[0] && t->pre == PRE_GPT2 && strcmp(g->tok_pre, "gpt2") && strcmp(g->tok_pre, "default"))
		out_printf("[llm] pre-tokenizer \"%s\" unknown, using the GPT-2 rules\n", g->tok_pre);
	uint32_t cap = 1;
	while (cap < g->n_tokens * 2)
		cap <<= 1;
	t->vmask = cap - 1;
	t->vhash = (int32_t*)malloc(cap * sizeof(int32_t));
	t->work_cap = 4096;
	t->work = (int*)malloc((size_t)t->work_cap * sizeof(int));
	t->sbuf = (char*)malloc(1 << 17);
	if (!t->vhash || !t->work || !t->sbuf)
		goto oom;
	memset(t->vhash, 0xFF, cap * sizeof(int32_t));
	/* later duplicates lose: the first id of a piece wins */
	for (uint32_t id = 0; id < g->n_tokens; id++) {
		uint32_t l;
		const char* p = piece(t, (int)id, &l);
		uint32_t i = fnv(p, l) & t->vmask;
		int dup = 0;
		while (t->vhash[i] >= 0) {
			uint32_t l2;
			const char* p2 = piece(t, t->vhash[i], &l2);
			if (l2 == l && !memcmp(p2, p, l)) {
				dup = 1;
				break;
			}
			i = (i + 1) & t->vmask;
		}
		if (!dup)
			t->vhash[i] = (int32_t)id;
	}

	if (t->kind == TOK_SPM) {
		char b[8];
		for (int i = 0; i < 256; i++) {
			snprintf(b, sizeof(b), "<0x%02X>", i);
			t->byte_tok[i] = tok_find(t, b);
		}
		t->space_tok = tok_find(t, "\xE2\x96\x81");
		return t;
	}

	/* GPT-2 bytes_to_unicode: printable Latin-1 maps to itself, the rest
	 * to 256, 257, ... in byte order */
	uint32_t n = 0;
	for (int b = 0; b < 256; b++) {
		int printable = (b >= 33 && b <= 126) || (b >= 161 && b <= 172) || (b >= 174 && b <= 255);
		uint32_t cp = printable ? (uint32_t)b : 256 + n++;
		t->cp_of_byte[b] = (uint16_t)cp;
		t->byte_of_cp[cp] = (uint8_t)b;
		char s[4];
		int k = utf8_put(s, cp);
		/* some vocabularies drop bytes that never occur in UTF-8 text
		 * (0xC0, 0xC1, 0xF5..) and rare controls: -1, skipped on input */
		t->byte_tok[b] = vlookup(t, s, (uint32_t)k);
	}

	cap = 1;
	while (cap < g->n_merges * 2)
		cap <<= 1;
	t->mmask = cap - 1;
	t->mhash = (MergeSlot*)calloc(cap, sizeof(MergeSlot));
	if (!t->mhash)
		goto oom;
	for (uint32_t r = 0; r < g->n_merges; r++) {
		const char* m = g->merge_arena + g->merge_off[r];
		const char* sp = strchr(m, ' ');
		if (!sp)
			continue;
		int a = vlookup(t, m, (uint32_t)(sp - m));
		int b = vlookup(t, sp + 1, (uint32_t)strlen(sp + 1));
		uint32_t la = (uint32_t)(sp - m), lb = (uint32_t)strlen(sp + 1);
		if (a < 0 || b < 0 || la + lb >= (1 << 17))
			continue;
		__builtin_memcpy(t->sbuf, m, la);
		__builtin_memcpy(t->sbuf + la, sp + 1, lb);
		int res = vlookup(t, t->sbuf, la + lb);
		if (res < 0)
			continue;
		uint64_t k = mkey(a, b);
		uint32_t i = mhash_of(k) & t->mmask;
		while (t->mhash[i].key && t->mhash[i].key != k)
			i = (i + 1) & t->mmask;
		if (!t->mhash[i].key) {   /* the first (best) rank wins */
			t->mhash[i].key = k;
			t->mhash[i].rank = r;
			t->mhash[i].result = (uint32_t)res;
		}
	}
	return t;
oom:
	snprintf(err, (size_t)errlen, "out of memory");
	tok_free(t);
	return NULL;
}

void tok_free(Tok* t) {
	if (!t)
		return;
	free(t->vhash);
	free(t->mhash);
	free(t->work);
	free(t->sbuf);
	free(t);
}

/* ---- SentencePiece ---- */

static int spm_encode(Tok* t, const char* text, int* out, int cap) {
	int n = 0;
	int* w = t->work;
	int add_prefix = t->g->add_space_prefix != 0;   /* llama default: yes */
	size_t tl = strlen(text);
	if (tl + 2 > (size_t)t->work_cap)
		return -1;
	if (add_prefix && t->space_tok >= 0 && tl)
		w[n++] = t->space_tok;
	for (size_t i = 0; i < tl;) {
		if (text[i] == ' ') {
			if (t->space_tok < 0)
				return -1;
			w[n++] = t->space_tok;
			i++;
			continue;
		}
		int l = utf8_len((uint8_t)text[i]);
		if (i + (size_t)l > tl)
			l = (int)(tl - i);
		int id = vlookup(t, text + i, (uint32_t)l);
		if (id >= 0) {
			w[n++] = id;
		} else {
			for (int k = 0; k < l; k++) {
				int b = t->byte_tok[(uint8_t)text[i + k]];
				w[n++] = b >= 0 ? b : (t->g->unk >= 0 ? t->g->unk : 0);
			}
		}
		i += (size_t)l;
	}
	/* merge the best scoring pair until nothing merges */
	for (;;) {
		float best = -1e30f;
		int best_id = -1, best_i = -1;
		for (int i = 0; i + 1 < n; i++) {
			uint32_t la, lb;
			const char* pa = piece(t, w[i], &la);
			const char* pb = piece(t, w[i + 1], &lb);
			if (la + lb >= (1 << 17))
				continue;
			__builtin_memcpy(t->sbuf, pa, la);
			__builtin_memcpy(t->sbuf + la, pb, lb);
			int id = vlookup(t, t->sbuf, la + lb);
			if (id >= 0 && t->g->scores[id] > best) {
				best = t->g->scores[id];
				best_id = id;
				best_i = i;
			}
		}
		if (best_i < 0)
			break;
		w[best_i] = best_id;
		__builtin_memmove(&w[best_i + 1], &w[best_i + 2], (size_t)(n - best_i - 2) * sizeof(int));
		n--;
	}
	if (n > cap)
		return -1;
	__builtin_memcpy(out, w, (size_t)n * sizeof(int));
	return n;
}

/* ---- GPT-2 byte level BPE ---- */

/* BPE one pre-token word; returns tokens written or -1 */
static int bpe_word(Tok* t, const uint8_t* s, int len, int* out, int cap) {
	if (len > t->work_cap)
		return -1;
	int* w = t->work;
	int n = 0;
	for (int i = 0; i < len; i++) {
		int id = t->byte_tok[s[i]];
		if (id < 0)
			id = t->g->unk;
		if (id >= 0)
			w[n++] = id;
	}
	for (;;) {
		uint32_t best = 0xFFFFFFFFu;
		int best_i = -1, best_res = -1;
		for (int i = 0; i + 1 < n; i++) {
			MergeSlot* m = mlookup(t, w[i], w[i + 1]);
			if (m && m->rank < best) {
				best = m->rank;
				best_i = i;
				best_res = (int)m->result;
			}
		}
		if (best_i < 0)
			break;
		w[best_i] = best_res;
		__builtin_memmove(&w[best_i + 1], &w[best_i + 2], (size_t)(n - best_i - 2) * sizeof(int));
		n--;
	}
	if (n > cap)
		return -1;
	__builtin_memcpy(out, w, (size_t)n * sizeof(int));
	return n;
}

/*
 * Pre-tokenization on code points, matching the regexes the reference
 * tokenizers use (alternatives tried in order, as a regex engine does):
 *
 *  gpt2 / smollm:  's|'t|'re|'ve|'m|'ll|'d| ?\p{L}+| ?\p{N}+| ?[^\s\p{L}\p{N}]+|\s+(?!\S)|\s+
 *                  smollm first isolates every \p{N} code point (HF Digits
 *                  pre-tokenizer, individual_digits) and runs the regex on
 *                  each piece
 *  llama-bpe:      (?i:'s|'t|'re|'ve|'m|'ll|'d)|[^\r\n\p{L}\p{N}]?\p{L}+|\p{N}{1,3}|
 *                  ?[^\s\p{L}\p{N}]+[\r\n]*|\s*[\r\n]+|\s+(?!\S)|\s+
 *
 * \p{L}/\p{N} come from tok_unicode.h, \s is Unicode White_Space.
 */

enum { CL_O, CL_L, CL_N, CL_S };

static int uni_in(const uint32_t (*t)[2], int n, uint32_t cp) {
	int lo = 0, hi = n - 1;
	while (lo <= hi) {
		int mid = (lo + hi) / 2;
		if (cp < t[mid][0])
			hi = mid - 1;
		else if (cp > t[mid][1])
			lo = mid + 1;
		else
			return 1;
	}
	return 0;
}

static int is_ws(uint32_t c) {
	return (c >= 0x9 && c <= 0xD) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
		(c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F || c == 0x3000;
}

static int cp_class(uint32_t c) {
	if (is_ws(c))
		return CL_S;
	if (c < 0x80) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))
			return CL_L;
		return c >= '0' && c <= '9' ? CL_N : CL_O;
	}
	if (uni_in(uni_letters, (int)(sizeof(uni_letters) / sizeof(uni_letters[0])), c))
		return CL_L;
	if (uni_in(uni_numbers, (int)(sizeof(uni_numbers) / sizeof(uni_numbers[0])), c))
		return CL_N;
	return CL_O;
}

typedef struct Cps {
	uint32_t* cp;
	uint32_t* off;   /* byte offset of each code point, plus the end */
	uint8_t* cl;
	int n;
} Cps;

/* decode UTF-8 (invalid bytes become U+FFFD, one byte each) */
static int decode(const char* text, Cps* c) {
	size_t len = strlen(text);
	c->cp = (uint32_t*)malloc((len + 1) * sizeof(uint32_t));
	c->off = (uint32_t*)malloc((len + 1) * sizeof(uint32_t));
	c->cl = (uint8_t*)malloc(len + 1);
	if (!c->cp || !c->off || !c->cl)
		return -1;
	const uint8_t* s = (const uint8_t*)text;
	int n = 0;
	for (size_t i = 0; i < len;) {
		uint32_t cp = 0xFFFD;
		int l = utf8_len(s[i]);
		int ok = i + (size_t)l <= len && (l == 1 || (s[i] & 0xC0) == 0xC0);
		for (int k = 1; ok && k < l; k++)
			ok = (s[i + k] & 0xC0) == 0x80;
		if (!ok)
			l = 1;
		else if (l == 1)
			cp = s[i];
		else if (l == 2)
			cp = ((uint32_t)(s[i] & 0x1F) << 6) | (s[i + 1] & 0x3F);
		else if (l == 3)
			cp = ((uint32_t)(s[i] & 0x0F) << 12) | ((uint32_t)(s[i + 1] & 0x3F) << 6) | (s[i + 2] & 0x3F);
		else
			cp = ((uint32_t)(s[i] & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3F) << 12) |
				((uint32_t)(s[i + 2] & 0x3F) << 6) | (s[i + 3] & 0x3F);
		c->cp[n] = cp;
		c->off[n] = (uint32_t)i;
		c->cl[n] = (uint8_t)cp_class(cp);
		n++;
		i += (size_t)l;
	}
	c->off[n] = (uint32_t)len;
	c->n = n;
	return 0;
}

static int lower_ascii(uint32_t c) { return c >= 'A' && c <= 'Z' ? (int)(c + 32) : (int)c; }

/* 's 't 're 've 'm 'll 'd at i: the match length, 0 if none */
static int contraction(const Cps* c, int i, int hi, int icase) {
	static const char* forms[] = { "re", "ve", "ll", "s", "t", "m", "d" };
	if (c->cp[i] != '\'')
		return 0;
	for (int f = 0; f < 7; f++) {
		int l = (int)strlen(forms[f]);
		if (i + 1 + l > hi)
			continue;
		int ok = 1;
		for (int k = 0; k < l && ok; k++) {
			uint32_t x = c->cp[i + 1 + k];
			ok = (icase ? lower_ascii(x) : (int)x) == forms[f][k];
		}
		if (ok)
			return 1 + l;
	}
	return 0;
}

static int run_of(const Cps* c, int j, int hi, int cl) {
	while (j < hi && c->cl[j] == cl)
		j++;
	return j;
}

/* whitespace alternatives shared by both patterns: \s+(?!\S)|\s+ */
static int ws_match(const Cps* c, int i, int hi) {
	int j = run_of(c, i, hi, CL_S);
	if (j < hi && j - i > 1)
		return j - 1;   /* give the last one to what follows */
	return j;
}

/* end of the GPT-2 pre-token starting at i (i < hi) */
static int match_gpt2(const Cps* c, int i, int hi) {
	int k = contraction(c, i, hi, 0);
	if (k)
		return i + k;
	int sp = c->cp[i] == ' ' && i + 1 < hi;
	for (int cl = CL_L; cl <= CL_N; cl++) {
		if (c->cl[i] == cl)
			return run_of(c, i, hi, cl);
		if (sp && c->cl[i + 1] == cl)
			return run_of(c, i + 1, hi, cl);
	}
	if (c->cl[i] == CL_O)
		return run_of(c, i, hi, CL_O);
	if (sp && c->cl[i + 1] == CL_O)
		return run_of(c, i + 1, hi, CL_O);
	return ws_match(c, i, hi);
}

/* llama3: \p{N}{1,3}; qwen2 is the same expression with \p{N} (one digit) */
static int match_llama3(const Cps* c, int i, int hi, int max_digits) {
	int k = contraction(c, i, hi, 1);
	if (k)
		return i + k;
	uint32_t ch = c->cp[i];
	if (c->cl[i] == CL_L)
		return run_of(c, i, hi, CL_L);
	if (ch != '\r' && ch != '\n' && c->cl[i] != CL_N && i + 1 < hi && c->cl[i + 1] == CL_L)
		return run_of(c, i + 1, hi, CL_L);
	if (c->cl[i] == CL_N) {
		int j = i;
		while (j < hi && c->cl[j] == CL_N && j - i < max_digits)
			j++;
		return j;
	}
	int j = (ch == ' ' && i + 1 < hi && c->cl[i + 1] == CL_O) ? i + 1 : i;
	if (c->cl[j] == CL_O) {
		j = run_of(c, j, hi, CL_O);
		while (j < hi && (c->cp[j] == '\r' || c->cp[j] == '\n'))
			j++;
		return j;
	}
	/* \s*[\r\n]+: up to the last newline of the whitespace run */
	int e = run_of(c, i, hi, CL_S), last = -1;
	for (int p = i; p < e; p++)
		if (c->cp[p] == '\r' || c->cp[p] == '\n')
			last = p;
	if (last >= 0)
		return last + 1;
	return ws_match(c, i, hi);
}

static int bpe_piece(Tok* t, const char* text, const Cps* c, int a, int b, int* out, int cap) {
	return bpe_word(t, (const uint8_t*)text + c->off[a], (int)(c->off[b] - c->off[a]), out, cap);
}

static int bpe_encode(Tok* t, const char* text, int* out, int cap) {
	Cps c;
	memset(&c, 0, sizeof(c));
	int total = 0;
	if (decode(text, &c)) {
		total = -1;
		goto done;
	}
	for (int seg = 0; seg < c.n && total >= 0;) {
		/* segment: smollm isolates every number code point first */
		int end = c.n;
		if (t->pre == PRE_SMOLLM) {
			if (c.cl[seg] == CL_N)
				end = seg + 1;
			else
				for (end = seg; end < c.n && c.cl[end] != CL_N; end++)
					;
		}
		for (int i = seg; i < end;) {
			int j = t->pre == PRE_LLAMA3 ? match_llama3(&c, i, end, 3) :
				t->pre == PRE_QWEN2 ? match_llama3(&c, i, end, 1) : match_gpt2(&c, i, end);
			if (j <= i)
				j = i + 1;
			int k = bpe_piece(t, text, &c, i, j, out + total, cap - total);
			if (k < 0) {
				total = -1;
				break;
			}
			total += k;
			i = j;
		}
		seg = end;
	}
done:
	free(c.cp);
	free(c.off);
	free(c.cl);
	return total;
}

int tok_encode(Tok* t, const char* text, int* out, int cap) {
	return t->kind == TOK_SPM ? spm_encode(t, text, out, cap) : bpe_encode(t, text, out, cap);
}

int tok_decode(Tok* t, int prev, int token, char* buf, int cap) {
	if (token < 0 || (uint32_t)token >= t->g->n_tokens || tok_is_control(t, token))
		return 0;
	uint32_t l;
	const char* p = piece(t, token, &l);
	int n = 0;
	if (t->kind == TOK_SPM) {
		unsigned b;
		if (l == 6 && sscanf(p, "<0x%02X>", &b) == 1) {
			if (cap > 0)
				buf[n++] = (char)b;
			return n;
		}
		uint32_t i = 0;
		/* the dummy prefix space of the first piece after BOS */
		if (prev == t->g->bos && l >= 3 && !memcmp(p, "\xE2\x96\x81", 3))
			i = 3;
		for (; i < l && n < cap;) {
			if (i + 3 <= l && !memcmp(p + i, "\xE2\x96\x81", 3)) {
				buf[n++] = ' ';
				i += 3;
			} else {
				buf[n++] = p[i++];
			}
		}
		return n;
	}
	/* GPT-2: each code point is the stand-in for one byte */
	for (uint32_t i = 0; i < l && n < cap;) {
		uint8_t c = (uint8_t)p[i];
		uint32_t cp;
		if (c < 0x80) {
			cp = c;
			i += 1;
		} else if ((c & 0xE0) == 0xC0 && i + 1 < l) {
			cp = ((uint32_t)(c & 0x1F) << 6) | ((uint8_t)p[i + 1] & 0x3F);
			i += 2;
		} else {
			i += (uint32_t)utf8_len(c);   /* not a stand-in: skip */
			continue;
		}
		if (cp < 512 && t->cp_of_byte[t->byte_of_cp[cp]] == cp)
			buf[n++] = (char)t->byte_of_cp[cp];
	}
	return n;
}
