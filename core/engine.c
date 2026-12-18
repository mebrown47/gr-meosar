// Copyright (c) 2026 Mike Brown
// SPDX-License-Identifier: MIT
// Self-contained streaming MEOSAR L-band engine wrapping libmeosar DSP/decoders.
#define _GNU_SOURCE
#include "engine.h"

#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "detect.h"
#include "dsp.h"
#include "fgb.h"
#include "fgb_demod.h"
#include "fgb_repeat.h"
#include "sgb.h"
#include "sgb_rx.h"

#define ENG_PRE     0.3
#define ENG_POST    1.3
#define ENG_AHEAD_S 60.0
#define ENG_MAX_EV  16384
#define ENG_PUSH_CH 65536

static pthread_once_t fgb_init_once = PTHREAD_ONCE_INIT;
static void do_fgb_init(void) { fgb_init(); }

// ---- Lightweight private JSON builder (avoids global state in out.c) ----
typedef struct {
	char *s;
	size_t len, cap;
} ejb_t;

static void ejb_reserve(ejb_t *b, size_t extra) {
	if (b->len + extra + 1 <= b->cap) return;
	size_t n = b->cap ? b->cap : 256;
	while (n < b->len + extra + 1) n *= 2;
	char *p = realloc(b->s, n);
	if (!p) return;
	b->s = p;
	b->cap = n;
}

static void ejb_rawn(ejb_t *b, const char *s, size_t n) {
	ejb_reserve(b, n);
	if (!b->s) return;
	memcpy(b->s + b->len, s, n);
	b->len += n;
	b->s[b->len] = '\0';
}

static void ejb_raw(ejb_t *b, const char *s) { ejb_rawn(b, s, strlen(s)); }

static void ejb_printf(ejb_t *b, const char *fmt, ...) {
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n < 0) return;
	ejb_reserve(b, (size_t)n);
	if (!b->s) return;
	va_start(ap, fmt);
	vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap);
	va_end(ap);
	b->len += (size_t)n;
}

static void ejb_str(ejb_t *b, const char *s) {
	if (!s) { ejb_raw(b, "null"); return; }
	ejb_raw(b, "\"");
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		switch (*p) {
		case '"': ejb_raw(b, "\\\""); break;
		case '\\': ejb_raw(b, "\\\\"); break;
		case '\n': ejb_raw(b, "\\n"); break;
		case '\r': ejb_raw(b, "\\r"); break;
		case '\t': ejb_raw(b, "\\t"); break;
		default:
			if (*p < 0x20 || *p == 0x7f) ejb_printf(b, "\\u%04x", *p);
			else ejb_rawn(b, (const char *)p, 1);
		}
	}
	ejb_raw(b, "\"");
}

static void ejb_utc(ejb_t *b, double start_ms, double t, double drop_offset_s) {
	if (start_ms <= 0) return;
	double ms = start_ms + (t + drop_offset_s) * 1000.0;
	time_t sec = (time_t)(ms / 1000.0);
	int rem = (int)fmod(ms, 1000.0);
	if (rem < 0) { rem += 1000; sec -= 1; }
	struct tm tm;
	gmtime_r(&sec, &tm);
	char ts[32];
	strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S", &tm);
	ejb_printf(b, ", \"utc\": \"%s.%03d+00:00\"", ts, rem);
}

static double wall_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

static double mono_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1e3 + ts.tv_nsec * 1e-6;
}

static const char *tier_str(int a) { return a == 2 ? "single" : a == 1 ? "weak" : ""; }

// ---- Worker thread pool (mirrors main.c) ----
typedef struct {
	pthread_t th[16];
	int nth, quit, gen, busy, njobs;
	atomic_int next;
	void (*fn)(void *ctx, int job);
	void *ctx;
	pthread_mutex_t mu;
	pthread_cond_t go, done;
} epool_t;

static void epool_jobs(epool_t *p) {
	for (int j; (j = atomic_fetch_add(&p->next, 1)) < p->njobs;) p->fn(p->ctx, j);
}

static void *epool_main(void *arg) {
	epool_t *p = arg;
	int seen = 0;
	pthread_mutex_lock(&p->mu);
	for (;;) {
		while (!p->quit && p->gen == seen) pthread_cond_wait(&p->go, &p->mu);
		if (p->quit) break;
		seen = p->gen;
		pthread_mutex_unlock(&p->mu);
		epool_jobs(p);
		pthread_mutex_lock(&p->mu);
		if (--p->busy == 0) pthread_cond_signal(&p->done);
	}
	pthread_mutex_unlock(&p->mu);
	return NULL;
}

static void epool_init(epool_t *p, int nthreads) {
	memset(p, 0, sizeof *p);
	pthread_mutex_init(&p->mu, NULL);
	pthread_cond_init(&p->go, NULL);
	pthread_cond_init(&p->done, NULL);
	for (int i = 0; i < nthreads - 1 && i < 16; i++)
		if (!pthread_create(&p->th[p->nth], NULL, epool_main, p)) p->nth++;
}

static void epool_run(epool_t *p, void (*fn)(void *, int), void *ctx, int njobs) {
	if (njobs <= 0) return;
	pthread_mutex_lock(&p->mu);
	p->fn = fn; p->ctx = ctx; p->njobs = njobs;
	atomic_store(&p->next, 0);
	p->busy = p->nth;
	p->gen++;
	pthread_cond_broadcast(&p->go);
	pthread_mutex_unlock(&p->mu);
	epool_jobs(p);
	pthread_mutex_lock(&p->mu);
	while (p->busy > 0) pthread_cond_wait(&p->done, &p->mu);
	pthread_mutex_unlock(&p->mu);
}

static void epool_free(epool_t *p) {
	pthread_mutex_lock(&p->mu);
	p->quit = 1;
	pthread_cond_broadcast(&p->go);
	pthread_mutex_unlock(&p->mu);
	for (int i = 0; i < p->nth; i++) pthread_join(p->th[i], NULL);
	pthread_mutex_destroy(&p->mu);
	pthread_cond_destroy(&p->go);
	pthread_cond_destroy(&p->done);
}

// ---- Engine data structures ----
typedef struct {
	const char *name;
	double lo, hi, mid;
	chan_stream_t *cs;
	cf_t *buf;
	long long base;
	size_t len, cap;
} eband_t;

typedef struct ev_node {
	int channel;
	char *json;
	size_t len;
	struct ev_node *next;
} ev_node_t;

typedef struct {
	eband_t *bands;
	cf_t **loc;
	size_t *len;
	double *t_y0;
	double thr, f1;
	int L;
	cand_t *cands[3];
	int nc[3];
	int *jb, *jc;
	fgb_rec_t *jrec;
	char *jok;
} efgb_work_t;

struct meosar_engine {
	meosar_engine_cfg_t cfg;
	char bands_copy[64];
	int D1;
	double f1;
	double start_ms;

	eband_t bands[3];
	int nb;

	// Input/band synchronization
	pthread_mutex_t mu;
	pthread_cond_t cv;
	int eof;
	int stop;
	int worker_started;
	int worker_joined;
	pthread_t worker_th;

	// Push scratch buffers (protected by push_mu for concurrent push safety)
	pthread_mutex_t push_mu;
	cf_t *push_in;
	cf_t *push_out;
	size_t push_out_cap;

	// Event output FIFO queue
	pthread_mutex_t ev_mu;
	pthread_cond_t ev_cv;
	ev_node_t *ev_head, *ev_tail;
	size_t ev_count;
	int ev_closed;

	// Block pacing target for offline (live == 0) mode (protected by mu)
	long long next_need_end;

	// Stats (protected by mu)
	long long samples_in;
	long long dropped_samples;
	long long fgb_candidates;
	long long fgb_accepted;
	long long fgb_repeats;
	long long sgb_accepted;
	long long sgb_peaks;
	double processed_s;
};

static void detect_job(void *ctx, int bi) {
	efgb_work_t *w = ctx;
	eband_t *b = &w->bands[bi];
	w->nc[bi] = fgb_detect(w->loc[bi], w->len[bi], w->f1, b->mid, b->lo, b->hi,
	                       w->t_y0[bi], w->thr, w->cands[bi], 4096);
}

static void demod_job(void *ctx, int j) {
	efgb_work_t *w = ctx;
	int bi = w->jb[j];
	const cand_t *c = &w->cands[bi][w->jc[j]];
	w->jok[j] = (char)fgb_process_candidate(w->loc[bi], w->len[bi], w->f1,
	                                        w->bands[bi].mid, w->t_y0[bi],
	                                        c->t, c->f, w->L, &w->jrec[j]);
}

static void enqueue_json(meosar_engine_t *e, int channel, ejb_t *b) {
	if (!b->s) return;
	ev_node_t *node = malloc(sizeof *node);
	if (!node) { free(b->s); b->s = NULL; return; }
	node->channel = channel;
	node->json = b->s;
	node->len = b->len;
	node->next = NULL;
	b->s = NULL;
	b->len = b->cap = 0;

	pthread_mutex_lock(&e->ev_mu);
	if (e->ev_count >= ENG_MAX_EV && e->ev_head) {
		// Drop oldest to bound memory if consumer stops polling
		ev_node_t *old = e->ev_head;
		e->ev_head = old->next;
		if (!e->ev_head) e->ev_tail = NULL;
		free(old->json);
		free(old);
		e->ev_count--;
	}
	if (e->ev_tail) e->ev_tail->next = node;
	else e->ev_head = node;
	e->ev_tail = node;
	e->ev_count++;
	pthread_cond_broadcast(&e->ev_cv);
	pthread_mutex_unlock(&e->ev_mu);
}

static void emit_stat(meosar_engine_t *e, const char *what, double t, double drop_s,
                      long long cand, long long acc, long long sgb,
                      double cpu_per_s, double fgb_ms, double sgb_ms, double stall_ms,
                      long long drop_windows, long long sgb_peaks) {
	ejb_t b = {0};
	ejb_printf(&b, "{\"kind\": \"%s\", \"t\": %.1f", what, t);
	ejb_utc(&b, e->start_ms, t, drop_s);
	if (!strcmp(what, "start")) ejb_raw(&b, ", \"src\": \"gnuradio\", \"utc_dropfix\": true");
	ejb_printf(&b, ", \"cand\": %lld, \"acc\": %lld, \"sgb\": %lld, \"dropped_s\": %.2f, \"cpu\": %.2f"
	           ", \"fgb_ms\": %.1f, \"sgb_ms\": %.1f, \"stall_ms\": %.1f, \"drop_windows\": %lld, \"sgb_peaks\": %lld}",
	           cand, acc, sgb, drop_s, cpu_per_s, fgb_ms, sgb_ms, stall_ms, drop_windows, sgb_peaks);
	enqueue_json(e, MEOSAR_CHAN_DIAG, &b);
}

static void emit_fgb(meosar_engine_t *e, const fgb_rec_t *r, const fgb_rec_t *all,
                     double drop_s, int had_gap) {
	ejb_t b = {0};
	char hex[40] = "";
	if (r->frame.nbits) fgb_hex(r->frame.bits, r->frame.nbits, hex);
	ejb_printf(&b, "{\"t\": %.3f, \"band\": \"%s\"", r->t_frame, r->band);
	if (r->combined) {
		ejb_printf(&b, ", \"combined\": %d, \"relays\": [", r->combined);
		for (int k = 0; k < r->combined; k++) {
			const fgb_rec_t *q = &all[r->relay_idx[k]];
			char qh[40] = "";
			if (q->accept && q->frame.nbits) fgb_hex(q->frame.bits, q->frame.nbits, qh);
			ejb_printf(&b, "%s{\"band\": \"%s\", \"f_hz\": %.1f, \"ebn0\": %.2f, \"dt_ms\": %.2f, \"hex\": \"%s\"}",
			           k ? ", " : "", q->band ? q->band : "", q->f_hz, q->ebn0,
			           1e3 * (q->t_cw - r->t_cw), qh);
		}
		ejb_raw(&b, "]");
	} else {
		ejb_printf(&b, ", \"det_snr\": %.1f", r->det_snr);
	}
	ejb_printf(&b, ", \"t_cw\": %.6f, \"f_hz\": %.1f", r->t_cw, r->f_hz);
	if (!r->combined)
		ejb_printf(&b, ", \"fdot\": %.2f, \"cn0\": %.2f, \"selftest_sync\": %s, \"pol\": %d",
		           r->fdot, r->cn0, r->selftest_sync ? "true" : "false", r->pol);
	ejb_printf(&b, ", \"ebn0\": %.2f, \"sync\": %.2f, \"ok\": %s, \"hex\": \"%s\", \"long\": %s",
	           r->ebn0, r->sync, r->frame.ok ? "true" : "false", hex,
	           r->frame.long_frame ? "true" : "false");
	ejb_printf(&b, ", \"cost\": %.2f, \"flips\": [%d, %d], \"reasons\": ",
	           isfinite(r->frame.bch1_cost) ? r->frame.bch1_cost + r->frame.bch2_cost : -1.0,
	           r->frame.bch1_flips, r->frame.bch2_flips);
	ejb_str(&b, r->frame.reasons);
	ejb_printf(&b, ", \"pdf2\": \"%s\"",
	           r->frame.pdf2 == 1 ? "ok" : r->frame.pdf2 == 2 ? "doubtful" : "none");
	ejb_printf(&b, ", \"accept\": \"%s\"", tier_str(r->accept));
	if (had_gap) ejb_raw(&b, ", \"gap\": true");
	ejb_utc(&b, e->start_ms, r->t_cw, drop_s);
	if (e->cfg.with_llr && !r->combined) {
		ejb_raw(&b, ", \"llr\": [");
		for (int i = 0; i < FGB_BITS; i++) ejb_printf(&b, "%s%.1f", i ? ", " : "", r->llr[i]);
		ejb_raw(&b, "]");
	}
	ejb_raw(&b, "}");
	enqueue_json(e, MEOSAR_CHAN_OUT, &b);
}

static void emit_rep(meosar_engine_t *e, const fgb_rep_t *o, double drop_s, int had_gap) {
	ejb_t b = {0};
	char hex[40] = "";
	fgb_hex(o->frame.bits, o->frame.nbits, hex);
	const fgb_rep_member_t *last = &o->mem[o->nmem - 1];
	ejb_printf(&b, "{\"kind\": \"%s\", \"band\": \"%s\", \"t_cw\": %.6f, \"f_hz\": %.1f, \"ebn0\": %.2f",
	           o->kind == 1 ? "fgb_match" : "fgb_repeat", last->band, last->t_cw, last->f_hz, last->ebn0);
	ejb_printf(&b, ", \"hex\": \"%s\", \"long\": %s", hex, o->frame.long_frame ? "true" : "false");
	if (o->kind == 1) {
		ejb_printf(&b, ", \"z\": %.1f, \"z2\": %.1f, \"lodds\": %.1f", o->z, o->z2, o->lodds);
	} else {
		ejb_printf(&b, ", \"flips\": [%d, %d], \"bursts\": %d, \"lodds\": %.1f, \"members\": [",
		           o->frame.bch1_flips, o->frame.bch2_flips, o->bursts, o->lodds);
		for (int k = 0; k < o->nmem; k++) {
			const fgb_rep_member_t *m = &o->mem[k];
			ejb_printf(&b, "%s{\"band\": \"%s\", \"t_cw\": %.6f, \"f_hz\": %.1f, \"ebn0\": %.2f, \"z\": %.1f, \"lodds\": %.1f",
			           k ? ", " : "", m->band, m->t_cw, m->f_hz, m->ebn0, m->z, m->lodds);
			ejb_utc(&b, e->start_ms, m->t_cw, drop_s);
			ejb_raw(&b, "}");
		}
		ejb_raw(&b, "]");
	}
	if (had_gap) ejb_raw(&b, ", \"gap\": true");
	ejb_utc(&b, e->start_ms, last->t_cw, drop_s);
	ejb_raw(&b, "}");
	enqueue_json(e, MEOSAR_CHAN_OUT, &b);
}

static void emit_fgb_subthr(meosar_engine_t *e, const fgb_subthr_t *s, double drop_s, int had_gap) {
	ejb_t b = {0};
	ejb_printf(&b, "{\"kind\": \"fgb_subthr\", \"band\": \"%s\", \"t_cw\": %.6f, \"f_hz\": %.1f, "
	           "\"ebn0\": %.2f, \"sync\": %.2f, \"z_known\": %.2f, \"lodds\": %.1f, \"z_pair\": %.2f, \"best_id\": \"%s\"",
	           s->band, s->t_cw, s->f_hz, s->ebn0, s->sync, s->z_known, s->lodds, s->z_pair, s->best_id);
	if (had_gap) ejb_raw(&b, ", \"gap\": true");
	ejb_utc(&b, e->start_ms, s->t_cw, drop_s);
	ejb_raw(&b, "}");
	enqueue_json(e, MEOSAR_CHAN_DIAG, &b);
}

static void emit_sgb(meosar_engine_t *e, const sgb_rec_t *r, double drop_s, int had_gap) {
	ejb_t b = {0};
	char hex[64] = "";
	if (r->ok || r->reasons[0]) sgb_hex(r->bits, hex);
	ejb_printf(&b, "{\"kind\": \"sgb\", \"t\": %.6f, \"band\": \"%s\", \"f_hz\": %.1f, \"relays\": [",
	           r->t, r->band, r->f_hz);
	for (int k = 0; k < r->nrelay; k++)
		ejb_printf(&b, "%s{\"f_hz\": %.1f, \"dt_ms\": %.2f, \"ebn0\": %.2f, \"pre_z\": %.1f, \"alone\": %s}",
		           k ? ", " : "", r->rf[k], r->rdt_ms[k], r->reb[k], r->rpz[k],
		           r->ralone[k] ? "true" : "false");
	ejb_printf(&b, "], \"ok\": %s, \"how\": \"", r->ok ? "true" : "false");
	if (r->hard) ejb_printf(&b, "hard %d errors", r->nerr);
	else if (r->flips >= 0) ejb_printf(&b, "chase %d flips", r->flips);
	else ejb_raw(&b, "fail");
	ejb_printf(&b, "\", \"hex\": \"%s\", \"accept\": \"%s\", \"reasons\": ", hex, tier_str(r->accept));
	ejb_str(&b, r->reasons);
	if (had_gap) ejb_raw(&b, ", \"gap\": true");
	ejb_utc(&b, e->start_ms, r->t, drop_s);
	ejb_raw(&b, "}");
	enqueue_json(e, MEOSAR_CHAN_OUT, &b);
}

static void emit_sgb_subthr(meosar_engine_t *e, const sgb_subthr_t *s, double drop_s, int had_gap) {
	ejb_t b = {0};
	ejb_printf(&b, "{\"kind\": \"sgb_subthr\", \"band\": \"%s\", \"t\": %.6f, \"f_hz\": %.1f, "
	           "\"acq_z\": %.2f, \"pre_z\": %.2f, \"ebn0\": %.2f, \"stage\": \"%s\"",
	           s->band, s->t, s->f_hz, s->acq_z, s->pre_z, s->ebn0, s->stage);
	if (had_gap) ejb_raw(&b, ", \"gap\": true");
	ejb_utc(&b, e->start_ms, s->t, drop_s);
	ejb_raw(&b, "}");
	enqueue_json(e, MEOSAR_CHAN_DIAG, &b);
}

// ---- Background block processing thread ----
static void *worker_main(void *arg) {
	meosar_engine_t *e = arg;
	const double fs = e->cfg.sample_rate;
	const double f1 = e->f1;
	const double blk = e->cfg.block_s > 0.5 ? e->cfg.block_s : 8.0;
	const int L = e->cfg.chase_L;

	fgb_repeat_t *rpt = e->cfg.repeat_combine ? fgb_repeat_new(e->cfg.repeat_window_s, L) : NULL;
	fgb_rep_t *reps = malloc(sizeof(fgb_rep_t) * 256);
	fgb_subthr_t *fgb_subs = e->cfg.diag_subthr ? malloc(sizeof(fgb_subthr_t) * 512) : NULL;

	sgb_acq_t *acq = e->cfg.enable_sgb ? sgb_acq_new(f1, e->cfg.sgb_span_hz, e->cfg.sgb_threads) : NULL;
	sgb_rec_t *srecs = malloc(sizeof(sgb_rec_t) * 256);
	sgb_subthr_t *sgb_subs = e->cfg.diag_subthr ? malloc(sizeof(sgb_subthr_t) * 256) : NULL;

	int fgb_threads = e->cfg.fgb_threads;
	if (fgb_threads <= 0) {
		long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
		fgb_threads = ncpu < 1 ? 1 : ncpu > 4 ? 4 : (int)ncpu;
	}
	epool_t pool;
	epool_init(&pool, fgb_threads);

	int cap = 4096;
	fgb_rec_t *recs = malloc(sizeof(fgb_rec_t) * (size_t)cap);
	efgb_work_t W;
	memset(&W, 0, sizeof W);
	W.bands = e->bands;
	W.f1 = f1;
	W.thr = e->cfg.fgb_thr_db;
	W.L = L;
	for (int bi = 0; bi < e->nb; bi++) W.cands[bi] = malloc(sizeof(cand_t) * 4096);
	int jcap = 0;

	cf_t *loc[3] = {0};
	size_t loc_cap[3] = {0};

	long long n_cand = 0, n_acc = 0, n_rep = 0, n_sgb = 0, n_sgb_peaks = 0;
	long long drop_windows = 0, prev_dropped = 0;
	double tot_fgb_ms = 0, tot_sgb_ms = 0, tot_stall_ms = 0;
	double t_block = 0.0;
	double stats_s = e->cfg.stats_s;
	double next_stat = stats_s > 0 ? fmin(60.0, stats_s) : 0.0;

	if (stats_s > 0) emit_stat(e, "start", 0.0, 0.0, 0, 0, 0, 0.0, 0.0, 0.0, 0.0, 0, 0);

	clock_t tic = clock();
	for (;;) {
		long long need_end = (long long)((t_block + blk + ENG_POST) * f1);
		double t_wait0 = mono_ms();
		pthread_mutex_lock(&e->mu);
		while (!e->eof && !e->stop && e->nb > 0 &&
		       e->bands[0].base + (long long)e->bands[0].len < need_end) {
			pthread_cond_wait(&e->cv, &e->mu);
		}
		if (e->stop) {
			pthread_mutex_unlock(&e->mu);
			break;
		}
		int eof = e->eof && e->bands[0].base + (long long)e->bands[0].len < need_end;
		double t_stop = t_block + blk;
		if (eof) t_stop = (double)(e->bands[0].base + (long long)e->bands[0].len) / f1 - ENG_POST;

		long long base[3] = {0};
		size_t len[3] = {0};
		for (int bi = 0; bi < e->nb; bi++) {
			eband_t *b = &e->bands[bi];
			base[bi] = b->base;
			len[bi] = b->len;
			if (!eof && (long long)len[bi] > need_end - b->base) len[bi] = (size_t)(need_end - b->base);
			if (len[bi] > loc_cap[bi]) {
				loc_cap[bi] = len[bi] + len[bi] / 2 + 1024;
				loc[bi] = realloc(loc[bi], sizeof(cf_t) * loc_cap[bi]);
			}
			if (len[bi]) memcpy(loc[bi], b->buf, sizeof(cf_t) * len[bi]);
		}
		long long dropped = e->dropped_samples;
		pthread_mutex_unlock(&e->mu);

		tot_stall_ms += mono_ms() - t_wait0;
		int had_gap = dropped > prev_dropped;
		if (had_gap) { drop_windows++; prev_dropped = dropped; }
		double drop_s = (double)dropped / fs;

		if (t_stop <= t_block) break;

		// FGB detect + demod in worker pool
		double t_fgb0 = mono_ms();
		double t_y0s[3] = {0};
		for (int bi = 0; bi < e->nb; bi++) t_y0s[bi] = (double)base[bi] / f1;
		W.loc = loc; W.len = len; W.t_y0 = t_y0s;
		epool_run(&pool, detect_job, &W, e->nb);

		int nj = 0;
		for (int bi = 0; bi < e->nb; bi++) nj += W.nc[bi];
		if (nj > jcap) {
			jcap = nj + nj / 2 + 16;
			W.jb = realloc(W.jb, sizeof(int) * (size_t)jcap);
			W.jc = realloc(W.jc, sizeof(int) * (size_t)jcap);
			W.jrec = realloc(W.jrec, sizeof(fgb_rec_t) * (size_t)jcap);
			W.jok = realloc(W.jok, (size_t)jcap);
		}
		nj = 0;
		for (int bi = 0; bi < e->nb; bi++) {
			for (int c = 0; c < W.nc[bi]; c++) {
				if (W.cands[bi][c].t < t_block || W.cands[bi][c].t >= t_stop) continue;
				W.jb[nj] = bi;
				W.jc[nj] = c;
				nj++;
			}
		}
		epool_run(&pool, demod_job, &W, nj);

		int nrec = 0, j = 0;
		for (int bi = 0; bi < e->nb; bi++) {
			eband_t *b = &e->bands[bi];
			for (; j < nj && W.jb[j] == bi; j++) {
				if (nrec >= cap - 64) continue;
				if (!W.jok[j]) continue;
				recs[nrec] = W.jrec[j];
				recs[nrec].det_snr = W.cands[bi][W.jc[j]].snr_db;
				recs[nrec].band = b->name;
				nrec++;
			}
		}
		n_cand += nrec;

		if (e->cfg.combine_relays) nrec = fgb_combine_relays(recs, nrec, cap, L);
		for (int k = 0; k < nrec; k++) {
			if (!e->cfg.accepted_only || recs[k].accept > 0)
				emit_fgb(e, &recs[k], recs, drop_s, had_gap);
			n_acc += recs[k].accept > 0;
		}
		if (rpt) {
			int nsub_f = 0;
			int nr = fgb_repeat_block_diag(rpt, recs, nrec, reps, 256,
			                               fgb_subs, e->cfg.diag_subthr ? 512 : 0,
			                               e->cfg.diag_subthr ? &nsub_f : NULL);
			for (int k = 0; k < nr; k++) emit_rep(e, &reps[k], drop_s, had_gap);
			for (int k = 0; k < nsub_f; k++) emit_fgb_subthr(e, &fgb_subs[k], drop_s, had_gap);
			n_rep += nr;
		}
		tot_fgb_ms += mono_ms() - t_fgb0;

		// SGB acquisition + demod
		if (acq) {
			for (int bi = 0; bi < e->nb; bi++) {
				eband_t *b = &e->bands[bi];
				double t_sgb0 = mono_ms();
				int nsub_s = 0, npk = 0;
				int ns = sgb_process_block_diag(acq, loc[bi], len[bi], f1, b->mid, t_y0s[bi],
				                                t_block, t_stop, e->cfg.sgb_thr, e->cfg.sgb_prez,
				                                srecs, 256, sgb_subs,
				                                e->cfg.diag_subthr ? 256 : 0,
				                                e->cfg.diag_subthr ? &nsub_s : NULL, &npk);
				tot_sgb_ms += mono_ms() - t_sgb0;
				n_sgb_peaks += npk;
				for (int k = 0; k < ns; k++) {
					srecs[k].band = b->name;
					if (!e->cfg.accepted_only || srecs[k].accept > 0)
						emit_sgb(e, &srecs[k], drop_s, had_gap);
					n_sgb += srecs[k].accept > 0;
				}
				for (int k = 0; k < nsub_s; k++) {
					sgb_subs[k].band = b->name;
					emit_sgb_subthr(e, &sgb_subs[k], drop_s, had_gap);
				}
			}
		}

		// Advance window and trim band buffers
		t_block = t_stop;
		long long keep_from = (long long)((t_block - ENG_PRE) * f1);
		pthread_mutex_lock(&e->mu);
		for (int bi = 0; bi < e->nb; bi++) {
			eband_t *b = &e->bands[bi];
			if (keep_from > b->base) {
				size_t drop = (size_t)(keep_from - b->base);
				if (drop > b->len) drop = b->len;
				if (drop < b->len) memmove(b->buf, b->buf + drop, sizeof(cf_t) * (b->len - drop));
				b->len -= drop;
				b->base += (long long)drop;
			}
		}
		e->fgb_candidates = n_cand;
		e->fgb_accepted = n_acc;
		e->fgb_repeats = n_rep;
		e->sgb_accepted = n_sgb;
		e->sgb_peaks = n_sgb_peaks;
		e->processed_s = t_block;
		e->next_need_end = (long long)((t_block + blk + ENG_POST) * f1);
		pthread_cond_broadcast(&e->cv);
		pthread_mutex_unlock(&e->mu);

		if (stats_s > 0 && (t_block >= next_stat || eof)) {
			double cpu = (double)(clock() - tic) / CLOCKS_PER_SEC;
			emit_stat(e, "stat", t_block, drop_s, n_cand, n_acc, n_sgb,
			          cpu / fmax(t_block, 1e-9), tot_fgb_ms, tot_sgb_ms, tot_stall_ms,
			          drop_windows, n_sgb_peaks);
			next_stat += stats_s * ceil((t_block - next_stat + 1e-9) / stats_s);
		}
		if (eof) break;
	}

	for (int bi = 0; bi < e->nb; bi++) {
		free(W.cands[bi]);
		free(loc[bi]);
	}
	free(W.jb); free(W.jc); free(W.jrec); free(W.jok);
	free(recs);
	free(reps);
	free(fgb_subs);
	free(srecs);
	free(sgb_subs);
	if (rpt) fgb_repeat_free(rpt);
	if (acq) sgb_acq_free(acq);
	epool_free(&pool);
	return NULL;
}

// ---- Public API ----
void meosar_engine_cfg_default(meosar_engine_cfg_t *cfg) {
	if (!cfg) return;
	memset(cfg, 0, sizeof *cfg);
	cfg->sample_rate = 2.5e6;
	cfg->center_hz = 1544.5e6;
	cfg->bands = "galileo,glonass";
	cfg->fgb_thr_db = 13.0;
	cfg->chase_L = 10;
	cfg->combine_relays = 1;
	cfg->repeat_combine = 1;
	cfg->repeat_window_s = 1200.0;
	cfg->with_llr = 0;
	cfg->enable_sgb = 1;
	cfg->sgb_span_hz = 8000.0;
	cfg->sgb_thr = 20.0;
	cfg->sgb_prez = 7.0;
	cfg->fgb_threads = 0;
	cfg->sgb_threads = 4;
	cfg->diag_subthr = 0;
	cfg->accepted_only = 0;
	cfg->live = 1;
	cfg->start_ms = 0.0;
	cfg->block_s = 8.0;
	cfg->stats_s = 60.0;
}

static void set_err(char *errbuf, size_t errcap, const char *fmt, ...) {
	if (!errbuf || errcap == 0) return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(errbuf, errcap, fmt, ap);
	va_end(ap);
}

meosar_engine_t *meosar_engine_new(const meosar_engine_cfg_t *cfg_in, char *errbuf, size_t errcap) {
	pthread_once(&fgb_init_once, do_fgb_init);

	meosar_engine_t *e = calloc(1, sizeof *e);
	if (!e) { set_err(errbuf, errcap, "out of memory"); return NULL; }

	if (cfg_in) e->cfg = *cfg_in;
	else meosar_engine_cfg_default(&e->cfg);

	if (e->cfg.sample_rate < 125e3) {
		set_err(errbuf, errcap, "sample_rate %.0f Hz is too low (need >= 125000 Hz)", e->cfg.sample_rate);
		free(e);
		return NULL;
	}
	if (e->cfg.chase_L < 0) e->cfg.chase_L = 0;
	if (e->cfg.chase_L > 16) e->cfg.chase_L = 16;
	if (e->cfg.sgb_threads < 1) e->cfg.sgb_threads = 1;
	if (e->cfg.block_s <= 0.5) e->cfg.block_s = 8.0;
	if (e->cfg.repeat_window_s <= 0) e->cfg.repeat_window_s = 1200.0;

	// Choose integer decimation D1 so band stream rate f1 = fs / D1 is near 125 kS/s (exact 20 at 2.5 MS/s).
	int D1 = (int)floor(e->cfg.sample_rate / 125e3);
	if (D1 < 1) D1 = 1;
	e->D1 = D1;
	e->f1 = e->cfg.sample_rate / (double)D1;

	if (e->cfg.start_ms > 0.0) e->start_ms = e->cfg.start_ms;
	else if (e->cfg.live) e->start_ms = wall_ms();
	else e->start_ms = 0.0;

	const char *bands_s = (e->cfg.bands && e->cfg.bands[0]) ? e->cfg.bands : "galileo,glonass";
	snprintf(e->bands_copy, sizeof e->bands_copy, "%s", bands_s);
	e->cfg.bands = e->bands_copy;

	char tmp[64];
	snprintf(tmp, sizeof tmp, "%s", e->bands_copy);
	double fs = e->cfg.sample_rate;
	double fc = e->cfg.center_hz;
	char *save = NULL;
	for (char *tok = strtok_r(tmp, ", ", &save); tok && e->nb < 3; tok = strtok_r(NULL, ", ", &save)) {
		eband_t *b = &e->bands[e->nb];
		memset(b, 0, sizeof *b);
		if (!strcmp(tok, "galileo")) { b->name = "galileo"; b->lo = 1544.04e6; b->hi = 1544.16e6; }
		else if (!strcmp(tok, "glonass")) { b->name = "glonass"; b->lo = 1544.84e6; b->hi = 1544.96e6; }
		else if (!strcmp(tok, "quiet")) { b->name = "quiet"; b->lo = 1543.69e6; b->hi = 1543.81e6; }
		else {
			set_err(errbuf, errcap, "unknown band '%s' (valid: galileo, glonass, quiet)", tok);
			goto fail;
		}
		if (b->lo < fc - fs / 2.0 || b->hi > fc + fs / 2.0) continue;
		b->mid = 0.5 * (b->lo + b->hi);
		double bw = fmin((b->hi - b->lo) * 1.05, 0.95 * fs);
		b->cs = chan_stream_new(fs, b->mid - fc, e->D1, bw);
		e->nb++;
	}
	if (e->nb == 0) {
		set_err(errbuf, errcap,
		        "no requested band (%s) falls inside [%.4f, %.4f] MHz (center=%.4f MHz, rate=%.3f MS/s)",
		        e->bands_copy, (fc - fs / 2.0) / 1e6, (fc + fs / 2.0) / 1e6, fc / 1e6, fs / 1e6);
		goto fail;
	}

	pthread_mutex_init(&e->mu, NULL);
	pthread_cond_init(&e->cv, NULL);
	pthread_mutex_init(&e->push_mu, NULL);
	pthread_mutex_init(&e->ev_mu, NULL);
	pthread_cond_init(&e->ev_cv, NULL);
	e->next_need_end = (long long)((e->cfg.block_s + ENG_POST) * e->f1);

	e->push_in = malloc(sizeof(cf_t) * ENG_PUSH_CH);
	e->push_out_cap = (size_t)(ENG_PUSH_CH / e->D1) + 64;
	e->push_out = malloc(sizeof(cf_t) * e->push_out_cap);

	if (pthread_create(&e->worker_th, NULL, worker_main, e) != 0) {
		set_err(errbuf, errcap, "failed to create worker thread");
		pthread_mutex_destroy(&e->mu);
		pthread_cond_destroy(&e->cv);
		pthread_mutex_destroy(&e->push_mu);
		pthread_mutex_destroy(&e->ev_mu);
		goto fail;
	}
	e->worker_started = 1;
	return e;

fail:
	for (int bi = 0; bi < e->nb; bi++) {
		if (e->bands[bi].cs) chan_stream_free(e->bands[bi].cs);
		free(e->bands[bi].buf);
	}
	free(e->push_in);
	free(e->push_out);
	free(e);
	return NULL;
}

int meosar_engine_push_cf32(meosar_engine_t *e, const float *iq, size_t n_complex) {
	if (!e || !iq) return -1;
	if (n_complex == 0) return 0;

	pthread_mutex_lock(&e->push_mu);
	int dropped_any = 0;
	size_t off = 0;
	while (off < n_complex) {
		size_t chunk = n_complex - off;
		if (chunk > ENG_PUSH_CH) chunk = ENG_PUSH_CH;

		const float *src = iq + 2 * off;
		for (size_t i = 0; i < chunk; i++) {
			e->push_in[i] = src[2 * i] + src[2 * i + 1] * I;
		}

		pthread_mutex_lock(&e->mu);
		if (e->stop || e->eof) {
			pthread_mutex_unlock(&e->mu);
			pthread_mutex_unlock(&e->push_mu);
			return -1;
		}
		size_t max_ahead = (size_t)(ENG_AHEAD_S * e->f1);
		if (e->cfg.live) {
			if (e->bands[0].len > max_ahead) {
				e->dropped_samples += (long long)chunk;
				dropped_any = 1;
				pthread_mutex_unlock(&e->mu);
				off += chunk;
				continue;
			}
		} else {
			while (!e->stop && !e->eof && e->bands[0].len > max_ahead) {
				pthread_cond_wait(&e->cv, &e->mu);
			}
			if (e->stop || e->eof) {
				pthread_mutex_unlock(&e->mu);
				pthread_mutex_unlock(&e->push_mu);
				return -1;
			}
		}
		e->samples_in += (long long)chunk;
		for (int bi = 0; bi < e->nb; bi++) {
			eband_t *b = &e->bands[bi];
			size_t w = chan_stream_push(b->cs, e->push_in, chunk, e->push_out, e->push_out_cap);
			if (b->len + w > b->cap) {
				size_t ncap = (b->len + w) * 2 + 1024;
				b->buf = realloc(b->buf, sizeof(cf_t) * ncap);
				b->cap = ncap;
			}
			if (w) memcpy(b->buf + b->len, e->push_out, sizeof(cf_t) * w);
			b->len += w;
		}
		pthread_cond_broadcast(&e->cv);
		// In offline (file) mode, pace on each completed block so downstream GNU Radio
		// blocks receive decoded messages during work() before EOF shuts down the flowgraph.
		if (!e->cfg.live && e->nb > 0) {
			long long target = e->next_need_end;
			if (e->bands[0].base + (long long)e->bands[0].len >= target) {
				while (!e->stop && !e->eof && e->next_need_end == target) {
					pthread_cond_wait(&e->cv, &e->mu);
				}
			}
		}
		pthread_mutex_unlock(&e->mu);
		off += chunk;
	}
	pthread_mutex_unlock(&e->push_mu);
	return dropped_any ? 1 : 0;
}

int meosar_engine_poll(meosar_engine_t *e, int *channel_out, char *buf, size_t buf_cap, size_t *len_out) {
	if (!e) return 0;
	pthread_mutex_lock(&e->ev_mu);
	ev_node_t *node = e->ev_head;
	if (!node) {
		pthread_mutex_unlock(&e->ev_mu);
		return 0;
	}
	if (!buf || buf_cap < node->len + 1) {
		if (len_out) *len_out = node->len + 1;
		pthread_mutex_unlock(&e->ev_mu);
		return -1;
	}
	e->ev_head = node->next;
	if (!e->ev_head) e->ev_tail = NULL;
	e->ev_count--;
	pthread_mutex_unlock(&e->ev_mu);

	memcpy(buf, node->json, node->len + 1);
	if (channel_out) *channel_out = node->channel;
	if (len_out) *len_out = node->len;
	free(node->json);
	free(node);
	return 1;
}

int meosar_engine_wait_event(meosar_engine_t *e, int timeout_ms) {
	if (!e) return 0;
	pthread_mutex_lock(&e->ev_mu);
	if (e->ev_head) {
		pthread_mutex_unlock(&e->ev_mu);
		return 1;
	}
	if (e->ev_closed || timeout_ms <= 0) {
		pthread_mutex_unlock(&e->ev_mu);
		return 0;
	}
	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	ts.tv_sec += timeout_ms / 1000;
	ts.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
	if (ts.tv_nsec >= 1000000000L) {
		ts.tv_sec += 1;
		ts.tv_nsec -= 1000000000L;
	}
	while (!e->ev_head && !e->ev_closed) {
		if (pthread_cond_timedwait(&e->ev_cv, &e->ev_mu, &ts) != 0) break;
	}
	int has = e->ev_head != NULL;
	pthread_mutex_unlock(&e->ev_mu);
	return has;
}

void meosar_engine_flush(meosar_engine_t *e) {
	if (!e || !e->worker_started) return;
	pthread_mutex_lock(&e->mu);
	e->eof = 1;
	pthread_cond_broadcast(&e->cv);
	pthread_mutex_unlock(&e->mu);
	if (!e->worker_joined) {
		pthread_join(e->worker_th, NULL);
		e->worker_joined = 1;
	}
	pthread_mutex_lock(&e->ev_mu);
	e->ev_closed = 1;
	pthread_cond_broadcast(&e->ev_cv);
	pthread_mutex_unlock(&e->ev_mu);
}

void meosar_engine_stop(meosar_engine_t *e) {
	if (!e || !e->worker_started) return;
	pthread_mutex_lock(&e->mu);
	e->stop = 1;
	pthread_cond_broadcast(&e->cv);
	pthread_mutex_unlock(&e->mu);
	if (!e->worker_joined) {
		pthread_join(e->worker_th, NULL);
		e->worker_joined = 1;
	}
	pthread_mutex_lock(&e->ev_mu);
	e->ev_closed = 1;
	pthread_cond_broadcast(&e->ev_cv);
	pthread_mutex_unlock(&e->ev_mu);
}

void meosar_engine_stats(meosar_engine_t *e, meosar_engine_stats_t *out) {
	if (!e || !out) return;
	pthread_mutex_lock(&e->mu);
	out->samples_in = e->samples_in;
	out->dropped_samples = e->dropped_samples;
	out->fgb_candidates = e->fgb_candidates;
	out->fgb_accepted = e->fgb_accepted;
	out->fgb_repeats = e->fgb_repeats;
	out->sgb_accepted = e->sgb_accepted;
	out->sgb_peaks = e->sgb_peaks;
	out->processed_s = e->processed_s;
	out->band_rate_hz = e->f1;
	out->decimation = e->D1;
	out->num_bands = e->nb;
	pthread_mutex_unlock(&e->mu);
}

void meosar_engine_free(meosar_engine_t *e) {
	if (!e) return;
	meosar_engine_stop(e);

	pthread_mutex_lock(&e->ev_mu);
	ev_node_t *n = e->ev_head;
	while (n) {
		ev_node_t *next = n->next;
		free(n->json);
		free(n);
		n = next;
	}
	e->ev_head = e->ev_tail = NULL;
	e->ev_count = 0;
	pthread_mutex_unlock(&e->ev_mu);

	for (int bi = 0; bi < e->nb; bi++) {
		if (e->bands[bi].cs) chan_stream_free(e->bands[bi].cs);
		free(e->bands[bi].buf);
	}
	free(e->push_in);
	free(e->push_out);

	pthread_mutex_destroy(&e->mu);
	pthread_cond_destroy(&e->cv);
	pthread_mutex_destroy(&e->push_mu);
	pthread_mutex_destroy(&e->ev_mu);
	pthread_cond_destroy(&e->ev_cv);
	free(e);
}
