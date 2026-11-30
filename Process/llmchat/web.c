/*
 * web.c -- look a question up on the internet before the model answers.
 *
 * Small models know little and invent the rest; given a page of facts in
 * the prompt they answer from it instead. One HTTPS request to the
 * Wikipedia API (search + the lead section as plain text), its title and
 * extract go into the prompt ahead of the question. The fetch itself is
 * plat_http_get (XEClib's mbedtls client on Xeneva, curl on the host).
 */
#include "llm.h"

#include <string.h>
#include <stdio.h>

#define WEB_BODY_MAX (64 * 1024)

static int lower(int ch) { return (ch >= 'A' && ch <= 'Z') ? ch + 32 : ch; }

/* the question without "what is", "tell me about", "?" ...: a better search */
static void search_terms(const char* q, char* out, int cap) {
	static const char* const lead[] = { "what is the ", "what is a ", "what is an ", "what is ", "what are ",
		"what was ", "what were ", "who is ", "who was ", "who are ", "where is ", "when is ", "when was ",
		"tell me about ", "explain ", "define ", "describe ", "how does ", "how do ", "why is ", "why do ", NULL };
	while (*q == ' ')
		q++;
	for (int i = 0; lead[i]; i++) {
		int n = (int)strlen(lead[i]), k = 0;
		while (k < n && q[k] && lower((unsigned char)q[k]) == lead[i][k])
			k++;
		if (k == n) {
			q += n;
			break;
		}
	}
	int o = 0;
	for (; *q && o + 1 < cap; q++)
		if (*q != '?' && *q != '!' && *q != '\n')
			out[o++] = *q;
	while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.'))
		o--;
	out[o] = 0;
}

static void url_encode(const char* s, char* out, int cap) {
	static const char hex[] = "0123456789ABCDEF";
	int o = 0;
	for (; *s && o + 4 < cap; s++) {
		unsigned char ch = (unsigned char)*s;
		if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
			ch == '.')
			out[o++] = (char)ch;
		else {
			out[o++] = '%';
			out[o++] = hex[ch >> 4];
			out[o++] = hex[ch & 15];
		}
	}
	out[o] = 0;
}

static int hexval(int ch) {
	return ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
}

/* the JSON string value of "key" (first occurrence), unescaped to UTF-8 */
static int json_string(const char* js, const char* key, char* out, int cap) {
	char pat[40];
	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	const char* p = strstr(js, pat);
	if (!p)
		return 0;
	p += strlen(pat);
	int o = 0;
	while (*p && *p != '"' && o + 4 < cap) {
		if (*p != '\\') {
			out[o++] = *p++;
			continue;
		}
		p++;
		char e = *p ? *p++ : 0;
		if (e == 'n')
			out[o++] = '\n';
		else if (e == 't')
			out[o++] = ' ';
		else if (e == 'u') {
			unsigned v = 0;
			for (int i = 0; i < 4; i++) {
				int h = hexval((unsigned char)*p);
				if (h < 0)
					break;
				v = v * 16 + (unsigned)h;
				p++;
			}
			if (v >= 0xD800 && v < 0xE000)
				v = '?';   /* a surrogate pair: rare in lead sections */
			if (v < 0x80)
				out[o++] = (char)v;
			else if (v < 0x800) {
				out[o++] = (char)(0xC0 | (v >> 6));
				out[o++] = (char)(0x80 | (v & 0x3F));
			} else {
				out[o++] = (char)(0xE0 | (v >> 12));
				out[o++] = (char)(0x80 | ((v >> 6) & 0x3F));
				out[o++] = (char)(0x80 | (v & 0x3F));
			}
		} else if (e)
			out[o++] = e;   /* \" \\ \/ */
	}
	out[o] = 0;
	return o > 0;
}

int web_lookup(const char* question, char* title, int tcap, char* text, int cap) {
	static char body[WEB_BODY_MAX];
	char terms[256], enc[768], url[1200];
	title[0] = text[0] = 0;
	search_terms(question, terms, (int)sizeof(terms));
	if (!terms[0])
		return -1;
	url_encode(terms, enc, (int)sizeof(enc));
	snprintf(url, sizeof(url),
		"https://en.wikipedia.org/w/api.php?action=query&format=json&formatversion=2&redirects=1"
		"&generator=search&gsrlimit=1&gsrsearch=%s&prop=extracts&exintro=1&explaintext=1&exchars=1200",
		enc);
	uint64_t t0 = plat_us();
	int n = plat_http_get(url, body, (int)sizeof(body));
	if (n <= 0) {
		out_printf("[web] no answer from Wikipedia for '%s'\n", terms);
		return -1;
	}
	if (!json_string(body, "title", title, tcap) || !json_string(body, "extract", text, cap)) {
		out_printf("[web] nothing found for '%s'\n", terms);
		return -1;
	}
	out_printf("[web] '%s' -> Wikipedia \"%s\", %d bytes in %llu ms\n", terms, title, (int)strlen(text),
		(unsigned long long)((plat_us() - t0) / 1000));
	return 0;
}
