// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: MIT
// Clean-room Radix-4 / Radix-2 split-complex 1D FFT designed for AVX2/NEON auto-vectorization.
// Plans are immutable once created and safe to execute concurrently across threads without locking.
#define _GNU_SOURCE
#include "fft.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

// Per-stage precomputed twiddles for Radix-4 stage of size 4*q (q = 1, 4, 16, ...).
// Stored as separate contiguous float arrays for unit-stride SIMD loads.
typedef struct {
	int q;
	float *w1r, *w1i;
	float *w2r, *w2i;
	float *w3r, *w3i;
} r4_stage_t;

struct meosar_fft {
	int n;
	int dir;           // MEOSAR_FFT_FWD (-1) or MEOSAR_FFT_INV (+1)
	int has_r2;        // 1 when log2(n) is odd (final radix-2 stage of half-size n/2)
	int n_r4;          // number of radix-4 stages
	uint32_t *perm;    // mixed-radix digit-reversal permutation of length n
	r4_stage_t *stages;
	float *r2_wr, *r2_wi; // length n/2 twiddles if has_r2 == 1
};

cf_t *meosar_fft_alloc(size_t n) {
	if (n == 0) n = 1;
	void *p = NULL;
	if (posix_memalign(&p, 32, n * sizeof(cf_t)) != 0) return NULL;
	return (cf_t *)p;
}

void meosar_fft_free(void *ptr) {
	free(ptr);
}

static float *alloc_f32_aligned(size_t n) {
	if (n == 0) n = 1;
	void *p = NULL;
	if (posix_memalign(&p, 32, n * sizeof(float)) != 0) return NULL;
	return (float *)p;
}

// Compute mixed-radix digit reversal matching DIT execution order:
//   Radix-4 stages (n_r4 times) followed by optional final Radix-2 stage (if has_r2).
// In DIT, the first stage pairs elements separated by stride 1 in permuted space, which correspond
// to elements separated by N/r in original input space; reversing the stage radices maps output
// index i to input index perm[i].
static void build_perm(int n, int n_r4, int has_r2, uint32_t *perm) {
	for (int i = 0; i < n; i++) {
		int x = i;
		int rev = 0;
		for (int s = 0; s < n_r4; s++) {
			rev = (rev << 2) | (x & 3);
			x >>= 2;
		}
		if (has_r2) {
			rev = (rev << 1) | (x & 1);
		}
		perm[i] = (uint32_t)rev;
	}
}

meosar_fft_t *meosar_fft_plan(int n, int dir) {
	if (n < 1 || (n & (n - 1)) != 0) return NULL;
	if (dir != MEOSAR_FFT_FWD && dir != MEOSAR_FFT_INV) return NULL;

	int log2n = 0;
	for (int t = n; t > 1; t >>= 1) log2n++;

	meosar_fft_t *p = calloc(1, sizeof *p);
	if (!p) return NULL;
	p->n = n;
	p->dir = dir;
	p->n_r4 = log2n / 2;
	p->has_r2 = log2n & 1;

	p->perm = malloc(sizeof(uint32_t) * (size_t)n);
	if (!p->perm) { meosar_fft_destroy(p); return NULL; }
	build_perm(n, p->n_r4, p->has_r2, p->perm);

	const double sign = (double)dir; // -1 for forward, +1 for inverse

	if (p->n_r4 > 0) {
		p->stages = calloc((size_t)p->n_r4, sizeof(r4_stage_t));
		if (!p->stages) { meosar_fft_destroy(p); return NULL; }
		int q = 1;
		for (int s = 0; s < p->n_r4; s++, q <<= 2) {
			r4_stage_t *st = &p->stages[s];
			st->q = q;
			if (q > 1) {
				st->w1r = alloc_f32_aligned((size_t)q);
				st->w1i = alloc_f32_aligned((size_t)q);
				st->w2r = alloc_f32_aligned((size_t)q);
				st->w2i = alloc_f32_aligned((size_t)q);
				st->w3r = alloc_f32_aligned((size_t)q);
				st->w3i = alloc_f32_aligned((size_t)q);
				if (!st->w1r || !st->w1i || !st->w2r || !st->w2i || !st->w3r || !st->w3i) {
					meosar_fft_destroy(p);
					return NULL;
				}
				const double base = sign * 2.0 * M_PI / (double)(4 * q);
				for (int j = 0; j < q; j++) {
					double a1 = base * (double)j;
					double a2 = a1 * 2.0;
					double a3 = a1 * 3.0;
					st->w1r[j] = (float)cos(a1); st->w1i[j] = (float)sin(a1);
					st->w2r[j] = (float)cos(a2); st->w2i[j] = (float)sin(a2);
					st->w3r[j] = (float)cos(a3); st->w3i[j] = (float)sin(a3);
				}
			}
		}
	}

	if (p->has_r2) {
		int half = n >> 1;
		p->r2_wr = alloc_f32_aligned((size_t)half);
		p->r2_wi = alloc_f32_aligned((size_t)half);
		if (!p->r2_wr || !p->r2_wi) { meosar_fft_destroy(p); return NULL; }
		const double base = sign * 2.0 * M_PI / (double)n;
		for (int j = 0; j < half; j++) {
			double a = base * (double)j;
			p->r2_wr[j] = (float)cos(a);
			p->r2_wi[j] = (float)sin(a);
		}
	}

	return p;
}

void meosar_fft_destroy(meosar_fft_t *p) {
	if (!p) return;
	free(p->perm);
	if (p->stages) {
		for (int s = 0; s < p->n_r4; s++) {
			free(p->stages[s].w1r); free(p->stages[s].w1i);
			free(p->stages[s].w2r); free(p->stages[s].w2i);
			free(p->stages[s].w3r); free(p->stages[s].w3i);
		}
		free(p->stages);
	}
	free(p->r2_wr);
	free(p->r2_wi);
	free(p);
}

// Per-thread 32-byte aligned split-complex scratch buffers (zero malloc in steady state).
static _Thread_local float *tls_re = NULL;
static _Thread_local float *tls_im = NULL;
static _Thread_local int tls_cap = 0;

static int ensure_tls(int n) {
	if (n <= tls_cap) return 1;
	float *nr = alloc_f32_aligned((size_t)n);
	float *ni = alloc_f32_aligned((size_t)n);
	if (!nr || !ni) { free(nr); free(ni); return 0; }
	free(tls_re);
	free(tls_im);
	tls_re = nr;
	tls_im = ni;
	tls_cap = n;
	return 1;
}

// Radix-4 butterfly stage for q == 1 (zero twiddle multiplies).
static void stage_r4_q1(float * __restrict__ re, float * __restrict__ im, int n, int fwd) {
	if (fwd) {
		for (int k = 0; k < n; k += 4) {
			float r0 = re[k],     i0 = im[k];
			float r1 = re[k + 1], i1 = im[k + 1];
			float r2 = re[k + 2], i2 = im[k + 2];
			float r3 = re[k + 3], i3 = im[k + 3];

			float t0r = r0 + r2, t0i = i0 + i2;
			float t1r = r0 - r2, t1i = i0 - i2;
			float t2r = r1 + r3, t2i = i1 + i3;
			float t3r = r1 - r3, t3i = i1 - i3;

			// Forward: -j * t3 = (t3i, -t3r)
			re[k]     = t0r + t2r; im[k]     = t0i + t2i;
			re[k + 1] = t1r + t3i; im[k + 1] = t1i - t3r;
			re[k + 2] = t0r - t2r; im[k + 2] = t0i - t2i;
			re[k + 3] = t1r - t3i; im[k + 3] = t1i + t3r;
		}
	} else {
		for (int k = 0; k < n; k += 4) {
			float r0 = re[k],     i0 = im[k];
			float r1 = re[k + 1], i1 = im[k + 1];
			float r2 = re[k + 2], i2 = im[k + 2];
			float r3 = re[k + 3], i3 = im[k + 3];

			float t0r = r0 + r2, t0i = i0 + i2;
			float t1r = r0 - r2, t1i = i0 - i2;
			float t2r = r1 + r3, t2i = i1 + i3;
			float t3r = r1 - r3, t3i = i1 - i3;

			// Inverse: +j * t3 = (-t3i, +t3r)
			re[k]     = t0r + t2r; im[k]     = t0i + t2i;
			re[k + 1] = t1r - t3i; im[k + 1] = t1i + t3r;
			re[k + 2] = t0r - t2r; im[k + 2] = t0i - t2i;
			re[k + 3] = t1r + t3i; im[k + 3] = t1i - t3r;
		}
	}
}

// Vectorizable Radix-4 kernel for a single block of length 4*q (q >= 16, multiple of 16).
// Separate __restrict__ parameters guarantee non-aliasing to GCC/Clang auto-vectorizers.
static inline void r4_block_fwd(
	float * __restrict__ r0p, float * __restrict__ i0p,
	float * __restrict__ r1p, float * __restrict__ i1p,
	float * __restrict__ r2p, float * __restrict__ i2p,
	float * __restrict__ r3p, float * __restrict__ i3p,
	const float * __restrict__ w1r, const float * __restrict__ w1i,
	const float * __restrict__ w2r, const float * __restrict__ w2i,
	const float * __restrict__ w3r, const float * __restrict__ w3i,
	int q)
{
	r0p = __builtin_assume_aligned(r0p, 32); i0p = __builtin_assume_aligned(i0p, 32);
	r1p = __builtin_assume_aligned(r1p, 32); i1p = __builtin_assume_aligned(i1p, 32);
	r2p = __builtin_assume_aligned(r2p, 32); i2p = __builtin_assume_aligned(i2p, 32);
	r3p = __builtin_assume_aligned(r3p, 32); i3p = __builtin_assume_aligned(i3p, 32);
	w1r = __builtin_assume_aligned(w1r, 32); w1i = __builtin_assume_aligned(w1i, 32);
	w2r = __builtin_assume_aligned(w2r, 32); w2i = __builtin_assume_aligned(w2i, 32);
	w3r = __builtin_assume_aligned(w3r, 32); w3i = __builtin_assume_aligned(w3i, 32);
	for (int j = 0; j < q; j++) {
		float a0r = r0p[j], a0i = i0p[j];
		float x1r = r1p[j], x1i = i1p[j];
		float x2r = r2p[j], x2i = i2p[j];
		float x3r = r3p[j], x3i = i3p[j];

		float a1r = x1r * w1r[j] - x1i * w1i[j];
		float a1i = x1r * w1i[j] + x1i * w1r[j];
		float a2r = x2r * w2r[j] - x2i * w2i[j];
		float a2i = x2r * w2i[j] + x2i * w2r[j];
		float a3r = x3r * w3r[j] - x3i * w3i[j];
		float a3i = x3r * w3i[j] + x3i * w3r[j];

		float t0r = a0r + a2r, t0i = a0i + a2i;
		float t1r = a0r - a2r, t1i = a0i - a2i;
		float t2r = a1r + a3r, t2i = a1i + a3i;
		float t3r = a1r - a3r, t3i = a1i - a3i;

		r0p[j] = t0r + t2r; i0p[j] = t0i + t2i;
		r1p[j] = t1r + t3i; i1p[j] = t1i - t3r;
		r2p[j] = t0r - t2r; i2p[j] = t0i - t2i;
		r3p[j] = t1r - t3i; i3p[j] = t1i + t3r;
	}
}

static inline void r4_block_inv(
	float * __restrict__ r0p, float * __restrict__ i0p,
	float * __restrict__ r1p, float * __restrict__ i1p,
	float * __restrict__ r2p, float * __restrict__ i2p,
	float * __restrict__ r3p, float * __restrict__ i3p,
	const float * __restrict__ w1r, const float * __restrict__ w1i,
	const float * __restrict__ w2r, const float * __restrict__ w2i,
	const float * __restrict__ w3r, const float * __restrict__ w3i,
	int q)
{
	r0p = __builtin_assume_aligned(r0p, 32); i0p = __builtin_assume_aligned(i0p, 32);
	r1p = __builtin_assume_aligned(r1p, 32); i1p = __builtin_assume_aligned(i1p, 32);
	r2p = __builtin_assume_aligned(r2p, 32); i2p = __builtin_assume_aligned(i2p, 32);
	r3p = __builtin_assume_aligned(r3p, 32); i3p = __builtin_assume_aligned(i3p, 32);
	w1r = __builtin_assume_aligned(w1r, 32); w1i = __builtin_assume_aligned(w1i, 32);
	w2r = __builtin_assume_aligned(w2r, 32); w2i = __builtin_assume_aligned(w2i, 32);
	w3r = __builtin_assume_aligned(w3r, 32); w3i = __builtin_assume_aligned(w3i, 32);
	for (int j = 0; j < q; j++) {
		float a0r = r0p[j], a0i = i0p[j];
		float x1r = r1p[j], x1i = i1p[j];
		float x2r = r2p[j], x2i = i2p[j];
		float x3r = r3p[j], x3i = i3p[j];

		float a1r = x1r * w1r[j] - x1i * w1i[j];
		float a1i = x1r * w1i[j] + x1i * w1r[j];
		float a2r = x2r * w2r[j] - x2i * w2i[j];
		float a2i = x2r * w2i[j] + x2i * w2r[j];
		float a3r = x3r * w3r[j] - x3i * w3i[j];
		float a3i = x3r * w3i[j] + x3i * w3r[j];

		float t0r = a0r + a2r, t0i = a0i + a2i;
		float t1r = a0r - a2r, t1i = a0i - a2i;
		float t2r = a1r + a3r, t2i = a1i + a3i;
		float t3r = a1r - a3r, t3i = a1i - a3i;

		r0p[j] = t0r + t2r; i0p[j] = t0i + t2i;
		r1p[j] = t1r - t3i; i1p[j] = t1i + t3r;
		r2p[j] = t0r - t2r; i2p[j] = t0i - t2i;
		r3p[j] = t1r + t3i; i3p[j] = t1i - t3r;
	}
}

// Specialized Radix-4 stage for q == 4 (compile-time constant 4 -> 128-bit SIMD, no alias checks).
static void stage_r4_q4(float * __restrict__ re, float * __restrict__ im, int n,
                        const r4_stage_t *st, int fwd) {
	const float * __restrict__ w1r = st->w1r, * __restrict__ w1i = st->w1i;
	const float * __restrict__ w2r = st->w2r, * __restrict__ w2i = st->w2i;
	const float * __restrict__ w3r = st->w3r, * __restrict__ w3i = st->w3i;
	if (fwd) {
		for (int k = 0; k < n; k += 16) {
			float *r0 = re + k, *i0 = im + k;
			for (int j = 0; j < 4; j++) {
				float a0r = r0[j], a0i = i0[j];
				float x1r = r0[j + 4], x1i = i0[j + 4];
				float x2r = r0[j + 8], x2i = i0[j + 8];
				float x3r = r0[j + 12], x3i = i0[j + 12];
				float a1r = x1r * w1r[j] - x1i * w1i[j], a1i = x1r * w1i[j] + x1i * w1r[j];
				float a2r = x2r * w2r[j] - x2i * w2i[j], a2i = x2r * w2i[j] + x2i * w2r[j];
				float a3r = x3r * w3r[j] - x3i * w3i[j], a3i = x3r * w3i[j] + x3i * w3r[j];
				float t0r = a0r + a2r, t0i = a0i + a2i;
				float t1r = a0r - a2r, t1i = a0i - a2i;
				float t2r = a1r + a3r, t2i = a1i + a3i;
				float t3r = a1r - a3r, t3i = a1i - a3i;
				r0[j]      = t0r + t2r; i0[j]      = t0i + t2i;
				r0[j + 4]  = t1r + t3i; i0[j + 4]  = t1i - t3r;
				r0[j + 8]  = t0r - t2r; i0[j + 8]  = t0i - t2i;
				r0[j + 12] = t1r - t3i; i0[j + 12] = t1i + t3r;
			}
		}
	} else {
		for (int k = 0; k < n; k += 16) {
			float *r0 = re + k, *i0 = im + k;
			for (int j = 0; j < 4; j++) {
				float a0r = r0[j], a0i = i0[j];
				float x1r = r0[j + 4], x1i = i0[j + 4];
				float x2r = r0[j + 8], x2i = i0[j + 8];
				float x3r = r0[j + 12], x3i = i0[j + 12];
				float a1r = x1r * w1r[j] - x1i * w1i[j], a1i = x1r * w1i[j] + x1i * w1r[j];
				float a2r = x2r * w2r[j] - x2i * w2i[j], a2i = x2r * w2i[j] + x2i * w2r[j];
				float a3r = x3r * w3r[j] - x3i * w3i[j], a3i = x3r * w3i[j] + x3i * w3r[j];
				float t0r = a0r + a2r, t0i = a0i + a2i;
				float t1r = a0r - a2r, t1i = a0i - a2i;
				float t2r = a1r + a3r, t2i = a1i + a3i;
				float t3r = a1r - a3r, t3i = a1i - a3i;
				r0[j]      = t0r + t2r; i0[j]      = t0i + t2i;
				r0[j + 4]  = t1r - t3i; i0[j + 4]  = t1i + t3r;
				r0[j + 8]  = t0r - t2r; i0[j + 8]  = t0i - t2i;
				r0[j + 12] = t1r + t3i; i0[j + 12] = t1i - t3r;
			}
		}
	}
}

// General Radix-4 stage for q >= 16 (unit-stride 256/512-bit SIMD).
static void stage_r4(float * __restrict__ re, float * __restrict__ im, int n,
                     const r4_stage_t *st, int fwd) {
	const int q = st->q;
	const int step = q << 2;
	if (fwd) {
		for (int k = 0; k < n; k += step) {
			r4_block_fwd(re + k, im + k,
			             re + k + q, im + k + q,
			             re + k + 2 * q, im + k + 2 * q,
			             re + k + 3 * q, im + k + 3 * q,
			             st->w1r, st->w1i, st->w2r, st->w2i, st->w3r, st->w3i, q);
		}
	} else {
		for (int k = 0; k < n; k += step) {
			r4_block_inv(re + k, im + k,
			             re + k + q, im + k + q,
			             re + k + 2 * q, im + k + 2 * q,
			             re + k + 3 * q, im + k + 3 * q,
			             st->w1r, st->w1i, st->w2r, st->w2i, st->w3r, st->w3i, q);
		}
	}
}

void meosar_fft_exec(const meosar_fft_t *p, const cf_t *in, cf_t *out) {
	if (!p || !in || !out) return;
	const int n = p->n;
	if (n == 1) { out[0] = in[0]; return; }
	if (!ensure_tls(n)) return;

	float * __restrict__ re = tls_re;
	float * __restrict__ im = tls_im;
	const float * __restrict__ src = (const float *)in;
	const uint32_t * __restrict__ perm = p->perm;

	for (int i = 0; i < n; i++) {
		uint32_t idx = perm[i];
		re[i] = src[2 * idx];
		im[i] = src[2 * idx + 1];
	}

	const int fwd = (p->dir == MEOSAR_FFT_FWD);
	for (int s = 0; s < p->n_r4; s++) {
		int q = p->stages[s].q;
		if (q == 1) stage_r4_q1(re, im, n, fwd);
		else if (q == 4) stage_r4_q4(re, im, n, &p->stages[s], fwd);
		else stage_r4(re, im, n, &p->stages[s], fwd);
	}

	if (p->has_r2) {
		const int half = n >> 1;
		const float * __restrict__ wr = p->r2_wr;
		const float * __restrict__ wi = p->r2_wi;
		float * __restrict__ r0 = re;
		float * __restrict__ i0 = im;
		float * __restrict__ r1 = re + half;
		float * __restrict__ i1 = im + half;
		for (int j = 0; j < half; j++) {
			float a0r = r0[j], a0i = i0[j];
			float x1r = r1[j], x1i = i1[j];
			float b1r = x1r * wr[j] - x1i * wi[j];
			float b1i = x1r * wi[j] + x1i * wr[j];
			r0[j] = a0r + b1r; i0[j] = a0i + b1i;
			r1[j] = a0r - b1r; i1[j] = a0i - b1i;
		}
	}

	float * __restrict__ dst = (float *)out;
	for (int i = 0; i < n; i++) {
		dst[2 * i]     = re[i];
		dst[2 * i + 1] = im[i];
	}
}
