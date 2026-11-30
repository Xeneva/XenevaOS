/*
 * sample.c -- greedy, temperature and nucleus (top-p) sampling.
 *
 * Top-p keeps only candidates whose probability can matter before
 * sorting: anything below (1 - topp) / (n - 1) cannot be in the nucleus
 * (llama2.c's cut), so the sort sees a few hundred entries instead of the
 * whole vocabulary. O(V) per token plus O(k log k) for the survivors.
 *
 * BSD 2-Clause License, Copyright (c) 2026, Manas Kamal Choudhury
 */

#include <stdlib.h>
#include "llm.h"

typedef struct Cand {
	float p;
	int id;
} Cand;

struct Sampler {
	int vocab;
	float temperature, topp;
	uint64_t rng;
	Cand* cand;
};

Sampler* sampler_new(int vocab, float temperature, float topp, uint64_t seed) {
	Sampler* s = (Sampler*)calloc(1, sizeof(Sampler));
	if (!s)
		return NULL;
	s->vocab = vocab;
	s->temperature = temperature;
	s->topp = topp;
	s->rng = seed ? seed : 0x9E3779B97F4A7C15ULL;
	s->cand = (Cand*)malloc((size_t)vocab * sizeof(Cand));
	if (!s->cand) {
		free(s);
		return NULL;
	}
	return s;
}

void sampler_free(Sampler* s) {
	if (s) {
		free(s->cand);
		free(s);
	}
}

static float rand01(Sampler* s) {
	/* xorshift64* */
	s->rng ^= s->rng >> 12;
	s->rng ^= s->rng << 25;
	s->rng ^= s->rng >> 27;
	return (float)((s->rng * 0x2545F4914F6CDD1DULL) >> 40) / 16777216.0f;
}

static int cmp_desc(const void* a, const void* b) {
	float x = ((const Cand*)a)->p, y = ((const Cand*)b)->p;
	return x > y ? -1 : x < y ? 1 : 0;
}

/* candidates kept before softmax and top-p (llama.cpp's default top-k):
 * exp() of 40 values instead of the whole vocabulary on every token */
#define TOP_K 20   /* Qwen3's recommended non-thinking settings: top-k 20, top-p 0.8, temp 0.7 */

int sampler_sample(Sampler* s, float* logits) {
	int n = s->vocab;
	int best = 0;
	for (int i = 1; i < n; i++)
		if (logits[i] > logits[best])
			best = i;
	if (s->temperature <= 0.0f)
		return best;
	if (n > TOP_K && s->topp > 0.0f && s->topp < 1.0f) {
		/* the K largest, kept sorted descending; most logits fail the
		 * first compare against the current K-th */
		Cand top[TOP_K];
		int k = 0;
		for (int i = 0; i < n; i++) {
			float v = logits[i];
			if (k == TOP_K && v <= top[TOP_K - 1].p)
				continue;
			int j = k < TOP_K ? k++ : TOP_K - 1;
			while (j > 0 && top[j - 1].p < v) {
				top[j] = top[j - 1];
				j--;
			}
			top[j].p = v;
			top[j].id = i;
		}
		float mx = top[0].p, sum = 0.0f;
		for (int i = 0; i < k; i++) {
			top[i].p = xm_expf((top[i].p - mx) / s->temperature);
			sum += top[i].p;
		}
		float acc = 0.0f;
		int last = k - 1;
		for (int i = 0; i < k; i++) {
			acc += top[i].p / sum;
			if (acc > s->topp) {
				last = i;
				break;
			}
		}
		float x = rand01(s) * acc * sum, c = 0.0f;
		for (int i = 0; i <= last; i++) {
			c += top[i].p;
			if (x < c)
				return top[i].id;
		}
		return top[last].id;
	}

	float mx = logits[best], sum = 0.0f;
	for (int i = 0; i < n; i++) {
		logits[i] = xm_expf((logits[i] - mx) / s->temperature);
		sum += logits[i];
	}
	for (int i = 0; i < n; i++)
		logits[i] /= sum;

	float r = rand01(s);
	if (s->topp <= 0.0f || s->topp >= 1.0f) {
		float acc = 0.0f;
		for (int i = 0; i < n; i++) {
			acc += logits[i];
			if (r < acc)
				return i;
		}
		return n - 1;
	}

	float cut = (1.0f - s->topp) / (float)(n - 1);
	int k = 0;
	for (int i = 0; i < n; i++)
		if (logits[i] >= cut) {
			s->cand[k].p = logits[i];
			s->cand[k].id = i;
			k++;
		}
	if (!k)
		return best;
	qsort(s->cand, (size_t)k, sizeof(Cand), cmp_desc);
	float acc = 0.0f;
	int last = k - 1;
	for (int i = 0; i < k; i++) {
		acc += s->cand[i].p;
		if (acc > s->topp) {
			last = i;
			break;
		}
	}
	float x = r * acc, c = 0.0f;
	for (int i = 0; i <= last; i++) {
		c += s->cand[i].p;
		if (x < c)
			return s->cand[i].id;
	}
	return s->cand[last].id;
}
