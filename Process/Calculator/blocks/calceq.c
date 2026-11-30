/*
 * calceq.c -- the Calculator's "=" as a Maibra element block
 * (Docs/Development/Maibra.md §5). Built into calceq.mbk: a PE DLL with no
 * imports, entry point MaibraCodePointer.
 *
 * Dropped into another app, the button evaluates the arithmetic on the line
 * the user is on in that app's document (host_line) and writes " = result"
 * after it (host_insert):  "100-58"  ->  "100-58 = 42".
 * Integers, + - * / %, parentheses and unary minus.
 *
 * Freestanding: everything outside this file comes through the host table.
 */
#include <stdint.h>
#include <stddef.h>
#include "../../../Libs/Maibra/maibra_block.h"

static const MaibraHost* H;

/* the compiler may emit calls to these even with -ffreestanding */
void* memset(void* d, int c, size_t n) {
	unsigned char* p = (unsigned char*)d;
	while (n--)
		*p++ = (unsigned char)c;
	return d;
}

void* memcpy(void* d, const void* s, size_t n) {
	unsigned char* p = (unsigned char*)d;
	const unsigned char* q = (const unsigned char*)s;
	while (n--)
		*p++ = *q++;
	return d;
}

/* ---- expression evaluator (recursive descent) ---- */

typedef struct {
	const char* p;
	int err;
} Ex;

static void skip(Ex* e) {
	while (*e->p == ' ' || *e->p == '\t')
		e->p++;
}

static int64_t expr(Ex* e);

static int64_t primary(Ex* e) {
	skip(e);
	if (*e->p == '(') {
		e->p++;
		int64_t v = expr(e);
		skip(e);
		if (*e->p == ')')
			e->p++;
		else
			e->err = 1;
		return v;
	}
	if (*e->p == '-') {
		e->p++;
		return -primary(e);
	}
	if (*e->p == '+') {
		e->p++;
		return primary(e);
	}
	if (*e->p < '0' || *e->p > '9') {
		e->err = 1;
		return 0;
	}
	int64_t v = 0;
	while (*e->p >= '0' && *e->p <= '9') {
		v = v * 10 + (*e->p - '0');
		e->p++;
	}
	return v;
}

static int64_t term(Ex* e) {
	int64_t v = primary(e);
	for (;;) {
		skip(e);
		char op = *e->p;
		if (op != '*' && op != '/' && op != '%' && op != 'x')
			return v;
		e->p++;
		int64_t r = primary(e);
		if (op == '*' || op == 'x')
			v *= r;
		else if (r == 0)
			e->err = 2;
		else if (op == '/')
			v /= r;
		else
			v %= r;
	}
}

static int64_t expr(Ex* e) {
	int64_t v = term(e);
	for (;;) {
		skip(e);
		char op = *e->p;
		if (op != '+' && op != '-')
			return v;
		e->p++;
		int64_t r = term(e);
		v = op == '+' ? v + r : v - r;
	}
}

static int fmt_i64(char* out, int64_t v) {
	char tmp[24];
	int n = 0, k = 0;
	uint64_t u = v < 0 ? (uint64_t)(-v) : (uint64_t)v;
	do {
		tmp[n++] = (char)('0' + (u % 10));
		u /= 10;
	} while (u);
	if (v < 0)
		out[k++] = '-';
	while (n)
		out[k++] = tmp[--n];
	out[k] = 0;
	return k;
}

/* ---- standard callbacks ---- */

static void action(MaibraInst* in) {
	char line[256];
	if (!H->host_line || H->host_line(in, line, sizeof(line)) < 0) {
		H->log("calc.equals: this app has no document to work on");
		return;
	}
	/* evaluate only what is left of an earlier "=" */
	for (char* p = line; *p; p++)
		if (*p == '=') {
			*p = 0;
			break;
		}
	Ex e;
	e.p = line;
	e.err = 0;
	int64_t v = expr(&e);
	skip(&e);
	if (*e.p)
		e.err = 1;
	char out[40];
	int k = 0;
	out[k++] = ' ';
	out[k++] = '=';
	out[k++] = ' ';
	if (e.err == 0)
		fmt_i64(out + k, v);
	else {
		out[k++] = '?';
		out[k] = 0;
	}
	H->host_insert(in, out);
}

static int attach(MaibraInst* in, const void* state, uint32_t len) {
	(void)in;
	(void)state;
	(void)len;
	H->log("calc.equals attached");
	return 0;
}

static const MaibraElement E = {
	MAIBRA_ABI_VERSION,
	sizeof(MaibraElement),
	"calc.equals",
	1,
	attach,
	NULL,
	NULL,
	action,
	NULL,
	NULL,
	NULL,       /* standard Chitralekha button painter */
	NULL,
};

const MaibraElement* MaibraCodePointer(const MaibraHost* host) {
	if (!host || host->abi < MAIBRA_ABI_VERSION || host->size < sizeof(MaibraHost))
		return NULL;
	H = host;
	return &E;
}
