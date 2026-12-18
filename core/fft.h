// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: MIT
// Clean-room thread-safe power-of-two 1D single-precision complex FFT (Radix-4 / Radix-2).
// Matches FFTW3's sign and unnormalized scaling conventions:
//   MEOSAR_FFT_FWD (-1): X[k] = sum_{n=0}^{N-1} x[n] * exp(-j 2*pi*k*n / N)
//   MEOSAR_FFT_INV (+1): x[n] = sum_{k=0}^{N-1} X[k] * exp(+j 2*pi*k*n / N)
#ifndef MEOSAR_FFT_H
#define MEOSAR_FFT_H

#include "dsp.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MEOSAR_FFT_FWD (-1)
#define MEOSAR_FFT_INV (+1)

typedef struct meosar_fft meosar_fft_t;

// Create an immutable, thread-safe plan for a power-of-two length N.
// Returns NULL if N is not a power of two or allocation fails.
meosar_fft_t *meosar_fft_plan(int n, int dir);

// Execute plan on interleaved float complex buffers (in and out may alias).
// Safe to call concurrently from multiple threads using the same plan.
void meosar_fft_exec(const meosar_fft_t *plan, const cf_t *in, cf_t *out);

void meosar_fft_destroy(meosar_fft_t *plan);

// 32-byte aligned allocation helpers for complex buffers.
cf_t *meosar_fft_alloc(size_t n);
void meosar_fft_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif
