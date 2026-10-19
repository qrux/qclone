/* tuner.c: see tuner.h. */
#include "tuner/internal.h"

/* Go's time.Duration.Seconds, to the same rounding. */
static double secs(int64_t d)
{
	int64_t sec = d / NS_S, nsec = d % NS_S;
	return (double)sec + (double)nsec / 1e9;
}

tuner_config tuner_default_config(void)
{
	/* No fixed ceiling on flying reads: they're raised only while a step pays,
	 * which on a SATA drive stops well short of its 32 command slots. (With
	 * steps of 4 and a 5% bar, even perfect scaling stops at 80: 4 more is under
	 * 5% past that.) 256 is a backstop, the most --max-readers allows. */
	return (tuner_config){
	    .min_readers = 1,
	    .max_readers = 256,
	    .step = 4,
	    .warmup = NS_S,
	    .window = NS_S,
	    .max_window = 5 * NS_S,
	    .min_ops = 20,
	    .settle = 100 * NS_MS,
	    .gain = 0.05,
	    .recheck = 30 * NS_S,
	};
}

static int clamp(int v, int lo, int hi)
{
	if (v < lo)
		return lo;
	if (v > hi)
		return hi;
	return v;
}

tuner *tuner_new(tuner_config cfg, int start, bool fixed)
{
	if (cfg.min_readers < 1)
		cfg.min_readers = 1;
	if (cfg.max_readers < cfg.min_readers)
		cfg.max_readers = cfg.min_readers;
	if (cfg.step < 1)
		cfg.step = 4;
	tuner *t = xcalloc(1, sizeof *t);
	pthread_mutex_init(&t->mu, NULL);
	t->cfg = cfg;
	t->fixed = fixed;
	t->w = clamp(start, cfg.min_readers, cfg.max_readers);
	t->climbing = true;
	t->from = -1;
	return t;
}

void tuner_free(tuner *t)
{
	if (t == NULL)
		return;
	pthread_mutex_destroy(&t->mu);
	vec_free(&t->plan);
	vec_free(&t->history);
	free(t);
}

static void apply(tuner *t, int w, int64_t now)
{
	if (w != t->w) {
		t->w = w;
		t->applied_at = now;
	}
}

void tuner_set_max(tuner *t, int n)
{
	pthread_mutex_lock(&t->mu);
	if (n < t->cfg.min_readers)
		n = t->cfg.min_readers;
	t->cfg.max_readers = n;
	if (t->w > n)
		apply(t, n, t->last_now);
	if (t->base > n)
		t->base = n;
	pthread_mutex_unlock(&t->mu);
}

bool tuner_busy(tuner *t)
{
	pthread_mutex_lock(&t->mu);
	bool b = t->phase == PH_BASE || t->phase == PH_CAND;
	pthread_mutex_unlock(&t->mu);
	return b;
}

int tuner_readers(tuner *t)
{
	pthread_mutex_lock(&t->mu);
	int w = t->w;
	pthread_mutex_unlock(&t->mu);
	return w;
}

void tuner_record(tuner *t, tuner_op op)
{
	pthread_mutex_lock(&t->mu);
	if (t->from >= 0 && op.start >= t->since && op.end >= t->from) {
		t->bytes += op.bytes;
		t->ops++;
	}
	pthread_mutex_unlock(&t->mu);
}

/* plan_pop takes the plan's first candidate. */
static int plan_pop(tuner *t)
{
	int c = t->plan.v[0];
	memmove(t->plan.v, t->plan.v + 1, (t->plan.n - 1) * sizeof *t->plan.v);
	t->plan.n--;
	return c;
}

/* cand is the number on trial, or while measuring the base, the one that
 * would have been tried next. */
static int cand(tuner *t)
{
	if (t->phase == PH_CAND)
		return t->w;
	if (t->plan.n > 0)
		return t->plan.v[0];
	return t->base;
}

static void hold(tuner *t, int64_t now, int64_t d)
{
	t->phase = PH_HOLD;
	t->hold_until = now + d;
	t->from = -1;
	t->plan.n = 0;
}

static void decide(tuner *t, int64_t now, int to, double gain, bool kept, const char *note)
{
	tuner_decision d = {.at = now, .from = t->base, .to = to, .gain = gain, .kept = kept};
	snprintf(d.note, sizeof d.note, "%s", note);
	vec_push(&t->history, d);
	if (t->history.n > 4 * TUNER_STATUS_HISTORY) {
		memmove(t->history.v, t->history.v + t->history.n - TUNER_STATUS_HISTORY,
		        TUNER_STATUS_HISTORY * sizeof *t->history.v);
		t->history.n = TUNER_STATUS_HISTORY;
	}
}

/* revert goes back to the incumbent after a candidate. */
static void revert(tuner *t, int64_t now)
{
	if (t->phase == PH_CAND)
		apply(t, t->base, now);
}

/* open starts a measurement of ops begun at or after since, from the later of
 * now and since+settle. */
static void open_window(tuner *t, int64_t since, int64_t now)
{
	t->since = since;
	t->from = since + t->cfg.settle;
	if (t->from < now)
		t->from = now;
	t->bytes = 0;
	t->ops = 0;
}

/* check starts a check: measure the current number, then try the candidates. */
static void check(tuner *t, int64_t now)
{
	t->base = t->w;
	t->plan.n = 0;
	int up = clamp(t->w + t->cfg.step, t->cfg.min_readers, t->cfg.max_readers);
	if (up != t->w)
		vec_push(&t->plan, up);
	if (!t->climbing) {
		int down = clamp(t->w - t->cfg.step, t->cfg.min_readers, t->cfg.max_readers);
		if (down != t->w)
			vec_push(&t->plan, down);
	}
	if (t->plan.n == 0) {
		t->climbing = false;
		hold(t, now, t->cfg.recheck);
		return;
	}
	t->phase = PH_BASE;
	open_window(t, t->applied_at, now);
}

/* next tries the next candidate in the plan, or holds when none are left. */
static void next(tuner *t, int64_t now)
{
	if (t->plan.n == 0) {
		hold(t, now, t->cfg.recheck);
		return;
	}
	int c = plan_pop(t);
	apply(t, c, now);
	t->phase = PH_CAND;
	open_window(t, now, now);
}

static void measure(tuner *t, int64_t now)
{
	if (now < t->from)
		return;
	int64_t d = now - t->from;
	if (d >= t->cfg.window && t->ops >= t->cfg.min_ops) {
		/* enough to judge */
	} else if (d >= t->cfg.max_window) {
		decide(t, now, cand(t), 0, false, "too few flying reads");
		revert(t, now);
		hold(t, now, t->cfg.recheck / 3);
		return;
	} else {
		return;
	}
	double rate = (double)t->bytes / secs(d);
	if (t->phase == PH_BASE) {
		t->base_rate = rate;
		next(t, now);
		return;
	}
	double gain = rate / t->base_rate - 1;
	int c = t->w;
	if (gain >= t->cfg.gain) {
		decide(t, now, c, gain, true, "kept");
		t->changes++;
		if (c > t->base) {
			/* Up paid: keep climbing from here, against what was just measured. */
			t->climbing = true;
			t->base = c;
			t->base_rate = rate;
			t->plan.n = 0;
			int up = clamp(c + t->cfg.step, t->cfg.min_readers, t->cfg.max_readers);
			if (up != c)
				vec_push(&t->plan, up);
			next(t, now);
			return;
		}
		t->climbing = false;
		t->plan.n = 0;
		hold(t, now, t->cfg.recheck);
		return;
	}
	decide(t, now, c, gain, false, "not kept");
	revert(t, now);
	if (c > t->base)
		t->climbing = false;
	next(t, now);
}

int tuner_step(tuner *t, tuner_probe p)
{
	pthread_mutex_lock(&t->mu);
	t->last_now = p.now;
	t->starved = p.starved;
	if (t->fixed)
		goto out;
	if (p.starved) {
		if (t->phase == PH_BASE || t->phase == PH_CAND) {
			decide(t, p.now, cand(t), 0, false, "starved");
			revert(t, p.now);
			hold(t, p.now, t->cfg.recheck / 6);
		}
		goto out;
	}
	switch (t->phase) {
	case PH_WARMUP:
		if (p.now >= t->cfg.warmup && !p.wait)
			check(t, p.now);
		break;
	case PH_HOLD:
		if (p.now >= t->hold_until && !p.wait)
			check(t, p.now);
		break;
	case PH_BASE:
	case PH_CAND:
		measure(t, p.now);
		break;
	}
out:;
	int w = t->w;
	pthread_mutex_unlock(&t->mu);
	return w;
}

void tuner_get_status(tuner *t, int64_t now, tuner_status *out)
{
	pthread_mutex_lock(&t->mu);
	tuner_status *st = out;
	memset(st, 0, sizeof *st);
	st->readers = t->w;
	st->changes = t->changes;
	const char *mode;
	if (t->fixed) {
		mode = "fixed";
	} else if (t->starved) {
		mode = "waiting for work";
	} else if (t->phase == PH_WARMUP) {
		mode = "warming up";
	} else if (t->phase == PH_BASE || t->phase == PH_CAND) {
		mode = "measuring";
		st->base = t->base;
		if (t->phase == PH_CAND) {
			mode = "testing";
			st->candidate = t->w;
			st->base_rate = t->base_rate;
		}
		int64_t d = t->last_now - t->from;
		if (t->from >= 0 && d > 0 && t->ops > 0)
			st->rate = (double)t->bytes / secs(d);
	} else {
		mode = "holding";
		if (t->hold_until > now)
			st->next_check = t->hold_until - now;
	}
	snprintf(st->mode, sizeof st->mode, "%s", mode);
	size_t n = t->history.n;
	if (n > TUNER_STATUS_HISTORY)
		n = TUNER_STATUS_HISTORY;
	if (n)
		memcpy(st->history, t->history.v + t->history.n - n, n * sizeof *st->history);
	st->nhistory = (int)n;
	pthread_mutex_unlock(&t->mu);
}
