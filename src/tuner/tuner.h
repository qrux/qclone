/* tuner.h: how many reads of one kind to keep in flight, decided by trying
 * more and fewer and keeping what measures faster. qclone runs two: W, its
 * flying reads (reads of fresh data), judged on those reads alone, and R, its
 * slow lane, judged on every read, since the slow lane's slots come out of
 * the others'. They take turns (tuner_probe.wait), so neither's test is
 * muddled by the other's change. In what follows "flying reads" is W's case;
 * R's is the same with its own reads and timings.
 *
 * W is judged on flying reads alone. Those all read fresh data at about the
 * same speed, so their throughput over a second is a steady number, and a
 * plain before-and-after comparison works: no read that got stuck counts, so
 * which slow files happen to be open doesn't matter. The rule:
 *
 *   - At the start, add 4 flying reads at a time while each step makes them
 *     at least 5% faster. When one doesn't, go back. Small steps stop close to
 *     where more stops paying; doubling could overshoot by as many again, and
 *     every flying read too many is one more read that can get stuck.
 *   - Then every 30 s, try one step up (+4) and one step down (-4), each
 *     against a fresh measurement of the current number, and move only to one
 *     that is at least 5% faster. A step up that pays starts the climb again.
 *   - A measurement lasts at least 1 s and 20 flying reads. If 5 s pass
 *     without 20, there's too little flying to judge, and the number holds.
 *   - While the readers can't be kept busy (the walk is behind, or the copy
 *     is nearly done), nothing is measured.
 *
 * Times are int64 nanoseconds since the run started. */
#ifndef QCLONE_TUNER_H
#define QCLONE_TUNER_H

#include "base/base.h"

/* tuner_config bounds the tuner. Times are ns since the run started. */
typedef struct {
	int min_readers, max_readers; /* the range of flying reads */
	int step;                     /* flying reads added or taken away per test */
	int64_t warmup;               /* before the first measurement */
	int64_t window;               /* shortest measurement */
	int64_t max_window;           /* longest; too few flying reads by then and the test is off */
	int min_ops;                  /* flying reads a measurement needs */
	int64_t settle;               /* after a change, before measuring */
	double gain;                  /* a change must be this much faster (0.05: 5%) */
	int64_t recheck;              /* between checks once settled */
} tuner_config;

/* tuner_default_config is what qclone uses. */
tuner_config tuner_default_config(void);

/* tuner_op is one finished flying read (and its write), timed from the run's
 * start. The engine records only reads that were never stuck. */
typedef struct {
	int64_t start, end;
	int64_t bytes;
} tuner_op;

/* tuner_probe is the engine's view at one control step. */
typedef struct {
	int64_t now;
	bool starved; /* readers are waiting for work, or the copy is nearly done */
	bool wait;    /* another tuner is testing, and a test of this one would muddle both: don't start one */
} tuner_probe;

/* The size of tuner_decision.note and tuner_status.mode, NUL included. */
#define TUNER_TEXT 24

/* tuner_decision is one finished test, kept for the display. No pointers:
 * copy it by value. */
typedef struct {
	int64_t at;
	int from, to;          /* flying reads */
	double gain;           /* to over from, as a ratio minus one */
	bool kept;
	char note[TUNER_TEXT]; /* "kept", "not kept", "too few flying reads", "starved" */
} tuner_decision;

/* TUNER_STATUS_HISTORY is how many decisions a tuner_status carries. */
#define TUNER_STATUS_HISTORY 64

/* tuner_status is a snapshot for the display. It holds no pointers (the
 * history is an array inside it), so it is copied by value and needs no
 * freeing; a zeroed one reads as Go's zero Status (mode ""). Code that has no
 * tuner fills one itself: dispatch shows R as {mode "off"} when there is no
 * slow lane, or {mode "fixed", readers N}; snprintf into mode. */
typedef struct {
	char mode[TUNER_TEXT]; /* "fixed", "warming up", "measuring", "testing", "holding", "waiting for work" (and "off", set by dispatch) */
	int readers;           /* flying reads now */
	int base;              /* the number being tested against, while measuring or testing */
	int candidate;         /* the number on trial, while testing */
	double base_rate;
	double rate; /* the measurement in progress so far, bytes/s; 0 until it has some */
	tuner_decision history[TUNER_STATUS_HISTORY]; /* oldest first */
	int nhistory;                                 /* entries used in history */
	int64_t next_check;                           /* ns, while holding */
	int changes;
} tuner_status;

/* A tuner is safe for concurrent use. */
typedef struct tuner tuner;

/* tuner_new starts a tuner at start flying reads; fixed never changes them.
 * The tuner is the caller's (tuner_free). A min_readers under 1 counts as 1,
 * a max_readers under min_readers as min_readers, a step under 1 as 4. */
tuner *tuner_new(tuner_config cfg, int start, bool fixed);
void tuner_free(tuner *t); /* NULL-safe */

/* tuner_set_max changes the most the number may reach, bringing it down if
 * it's over. */
void tuner_set_max(tuner *t, int n);
/* tuner_busy reports whether a test is under way (the current number or a
 * candidate being measured). */
bool tuner_busy(tuner *t);
/* tuner_readers is the number of flying reads to keep in flight now. */
int tuner_readers(tuner *t);
/* tuner_record notes one finished flying read. */
void tuner_record(tuner *t, tuner_op op);
/* tuner_step advances the tuner and returns the flying reads to use. */
int tuner_step(tuner *t, tuner_probe p);
/* tuner_get_status fills *out with a snapshot for the display (Go's
 * Tuner.Status; renamed, since tuner_status is the type). */
void tuner_get_status(tuner *t, int64_t now, tuner_status *out);

#endif
