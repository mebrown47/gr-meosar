// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: MIT
// Streaming C11 engine API for libmeosar: push interleaved float32 IQ (fc32),
// poll decoded MEOSAR FGB/repeat/SGB and diagnostic JSON events without blocking
// the caller's audio/SDR thread.
#ifndef MEOSAR_ENGINE_H
#define MEOSAR_ENGINE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct meosar_engine meosar_engine_t;

// Event channel IDs returned by meosar_engine_poll().
#define MEOSAR_CHAN_OUT  0   // Decoded beacon records (FGB, combined, fgb_match, fgb_repeat, sgb)
#define MEOSAR_CHAN_DIAG 1   // Diagnostics (start, stat, fgb_subthr, sgb_subthr)

typedef struct {
	double sample_rate;      // Input IQ sample rate in Hz (default 2.5e6; >= 125e3)
	double center_hz;        // Input SDR centre frequency in Hz (default 1544.5e6)
	const char *bands;       // Comma-separated: "galileo", "glonass", "quiet" (default "galileo,glonass")
	double fgb_thr_db;       // FGB CW detector threshold in dB (default 13.0)
	int chase_L;             // FGB Chase-II soft BCH order 0..16 (default 10)
	int combine_relays;      // Cross-relay FGB combining (default 1)
	int repeat_combine;      // Weak FGB repeat combining (default 1)
	double repeat_window_s;  // Repeat combining window in seconds (default 1200.0)
	int with_llr;            // Include soft LLR vector in FGB records (default 0)
	int enable_sgb;          // Enable Second-Generation Beacon (SGB) receiver (default 1)
	double sgb_span_hz;      // SGB acquisition Doppler span in Hz (default 8000.0)
	double sgb_thr;          // SGB acquisition Z threshold (default 20.0)
	double sgb_prez;         // SGB preamble Z threshold (default 7.0)
	int fgb_threads;         // FGB worker threads (0 = auto, up to 4)
	int sgb_threads;         // SGB worker threads (default 4)
	int diag_subthr;         // Emit near-miss sub-threshold candidates on DIAG channel (default 0)
	int accepted_only;       // 1 = emit only accepted bursts on OUT; 0 = emit all candidates (default 0)
	int live;                // 1 = non-blocking live mode (drop on overflow); 0 = back-pressure for files (default 1)
	double start_ms;         // Epoch ms of sample 0 (0 = auto wall clock in live mode, none in file mode)
	double block_s;          // Processing block duration in seconds (default 8.0)
	double stats_s;          // Periodic stat interval in seconds on DIAG channel (0 = disabled, default 60.0)
} meosar_engine_cfg_t;

typedef struct {
	long long samples_in;
	long long dropped_samples;
	long long fgb_candidates;
	long long fgb_accepted;
	long long fgb_repeats;
	long long sgb_accepted;
	long long sgb_peaks;
	double processed_s;
	double band_rate_hz;
	int decimation;
	int num_bands;
} meosar_engine_stats_t;

// Populate cfg with defaults.
void meosar_engine_cfg_default(meosar_engine_cfg_t *cfg);

// Create and start a streaming MEOSAR decoder engine.
// Returns NULL on invalid configuration (writes reason to errbuf if non-NULL).
meosar_engine_t *meosar_engine_new(const meosar_engine_cfg_t *cfg, char *errbuf, size_t errcap);

// Push n_complex interleaved float32 IQ samples (2 * n_complex floats: I0, Q0, I1, Q1, ...).
// Matches GNU Radio gr_complex / NumPy complex64 memory layout.
// Returns 0 on success, 1 if samples were dropped due to live-mode overflow, -1 if stopped/invalid.
int meosar_engine_push_cf32(meosar_engine_t *e, const float *iq, size_t n_complex);

// Pop the oldest pending JSON event into buf (NUL-terminated).
// Returns:
//   1  : event copied; *channel_out set to MEOSAR_CHAN_OUT/DIAG, *len_out set to strlen(buf)
//   0  : queue is empty
//  -1  : buf_cap too small; *len_out set to required buffer size (including NUL), event kept at head
int meosar_engine_poll(meosar_engine_t *e, int *channel_out, char *buf, size_t buf_cap, size_t *len_out);

// Wait up to timeout_ms milliseconds for an event to arrive (or until stopped/flushed).
// Returns 1 if at least one event is queued, 0 on timeout/stopped.
int meosar_engine_wait_event(meosar_engine_t *e, int timeout_ms);

// Wait until all currently queued samples are decoded (including the final partial block)
// and stop the worker thread. Safe to call before draining remaining events with meosar_engine_poll().
void meosar_engine_flush(meosar_engine_t *e);

// Stop the worker thread promptly without draining remaining buffered samples.
void meosar_engine_stop(meosar_engine_t *e);

// Snapshot engine counters.
void meosar_engine_stats(meosar_engine_t *e, meosar_engine_stats_t *out);

// Stop (if needed) and free all engine resources.
void meosar_engine_free(meosar_engine_t *e);

#ifdef __cplusplus
}
#endif

#endif
