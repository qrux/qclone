/* test_tuner.c: the hill-climber in virtual time: climbing while it pays,
 * rechecks both ways, holding when starved or waiting its turn, and what
 * counts toward a measurement. */
#include "t.h"

#include "tuner/internal.h"

#include <math.h>

/* A small seeded generator for the jitter test: Go's tests use math/rand's
 * NormFloat64 from seed 1, which C doesn't have; this draws a different (but
 * as fixed) sequence from the same distribution. */
typedef struct {
	uint64_t s;
	bool have;
	double spare;
} rng;

static uint64_t rng_next(rng *r)
{
	uint64_t z = (r->s += 0x9e3779b97f4a7c15ULL);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

static double rng_unit(rng *r) { return (double)(rng_next(r) >> 11) / 9007199254740992.0; }

/* rng_norm is a standard normal (Marsaglia's polar method). */
static double rng_norm(rng *r)
{
	if (r->have) {
		r->have = false;
		return r->spare;
	}
	double u, v, s;
	do {
		u = 2 * rng_unit(r) - 1;
		v = 2 * rng_unit(r) - 1;
		s = u * u + v * v;
	} while (s >= 1 || s == 0);
	double f = sqrt(-2 * log(s) / s);
	r->spare = v * f;
	r->have = true;
	return u * f;
}

/* lane drives a tuner in virtual time. The flying reads' throughput depends
 * only on the time and on how many flying reads there are. */
typedef struct {
	tuner *t;
	double (*rate)(int64_t now, int w); /* bytes/s */
	double noise;                       /* relative spread of each tick's bytes */
	bool (*starved)(int64_t now);
	bool (*wait)(int64_t now); /* another tuner is testing */
	rng rng;
	int64_t now;
	int w;
	double carry;
	tuner_status st; /* the last status taken */
} lane;

#define TICK (20 * NS_MS)
#define CHUNK (256 << 10)

static void new_lane(lane *l, int start, bool fixed, double (*rate)(int64_t, int))
{
	memset(l, 0, sizeof *l);
	l->t = tuner_new(tuner_default_config(), start, fixed);
	l->rate = rate;
	l->rng.s = 1;
	l->w = tuner_readers(l->t);
}

static void run(lane *l, int64_t until)
{
	while (l->now < until) {
		l->now += TICK;
		double r = l->rate(l->now, l->w) * (1 + l->noise * rng_norm(&l->rng));
		if (r > 0)
			l->carry += r * 0.02; /* TICK in seconds */
		while (l->carry >= CHUNK) {
			l->carry -= CHUNK;
			tuner_record(l->t, (tuner_op){.start = l->now - TICK / 2, .end = l->now, .bytes = CHUNK});
		}
		tuner_probe p = {.now = l->now,
		                 .starved = l->starved != NULL && l->starved(l->now),
		                 .wait = l->wait != NULL && l->wait(l->now)};
		l->w = tuner_step(l->t, p);
	}
}

/* status takes the tuner's status at the lane's time into l->st. */
static tuner_status *status(lane *l)
{
	tuner_get_status(l->t, l->now, &l->st);
	return &l->st;
}

static void log_history(lane *l)
{
	tuner_status *st = status(l);
	for (int i = 0; i < st->nhistory; i++) {
		tuner_decision *d = &st->history[i];
		t_logf("  at %.2fs: %d -> %d gain %+.1f%% kept %d (%s)", (double)d->at / NS_S, d->from, d->to, d->gain * 100,
		       d->kept, d->note);
	}
}

/* scales: each flying read adds 20 MB/s, up to 16 of them. */
static double scales(int64_t now, int w)
{
	(void)now;
	if (w > 16)
		w = 16;
	return (double)w * 20e6;
}

TEST(climbs_four_at_a_time_while_it_pays)
{
	lane l;
	new_lane(&l, 4, false, scales);
	run(&l, 15 * NS_S);
	if (l.w != 16) {
		log_history(&l);
		REQUIRE(false, "flying reads %d, want 16", l.w);
	}
	tuner_status *h = status(&l);
	static const struct {
		int from, to;
		bool kept;
	} want[] = {{4, 8, true}, {8, 12, true}, {12, 16, true}, {16, 20, false}};
	if (h->nhistory != (int)QC_LEN(want)) {
		log_history(&l);
		REQUIRE(false, "history has %d decisions, want %zu", h->nhistory, QC_LEN(want));
	}
	for (size_t i = 0; i < QC_LEN(want); i++) {
		tuner_decision *d = &h->history[i];
		CHECK(d->from == want[i].from && d->to == want[i].to && d->kept == want[i].kept,
		      "decision %zu: %d -> %d kept %d, want %d -> %d kept %d", i, d->from, d->to, d->kept, want[i].from,
		      want[i].to, want[i].kept);
	}
	double g = h->history[0].gain;
	CHECK(g >= 0.9 && g <= 1.1, "4 -> 8 measured %+.0f%%, want about +100%%", g * 100);
	tuner_free(l.t);
}

static double to_forty(int64_t now, int w)
{
	(void)now;
	if (w > 40)
		w = 40;
	return (double)w * 10e6;
}

/* No ceiling at the SATA queue's 32: it goes as far as a step pays. */
TEST(no_fixed_ceiling)
{
	lane l;
	new_lane(&l, 4, false, to_forty);
	run(&l, 30 * NS_S);
	if (l.w != 40) {
		log_history(&l);
		CHECK(false, "flying reads %d, want 40 (36 -> 40 still pays; 44 doesn't)", l.w);
	}
	tuner_free(l.t);
}

static double flat(int64_t now, int w)
{
	(void)now;
	(void)w;
	return 400e6;
}

TEST(stays_when_more_does_not_help)
{
	lane l;
	new_lane(&l, 4, false, flat);
	run(&l, 10 * NS_S);
	tuner_status *h = status(&l);
	if (l.w != 4 || h->nhistory != 1 || h->history[0].to != 8 || h->history[0].kept) {
		log_history(&l);
		CHECK(false, "flying reads %d", l.w);
	}
	tuner_free(l.t);
}

static double changes_at_20s(int64_t now, int w)
{
	if (now < 20 * NS_S)
		return scales(now, w);
	if (w > 8)
		return 300e6 * 8 / (double)w;
	return 300e6;
}

/* After the drive changes so that more than 8 flying reads hurt, each check
 * tries up (worse), then down (better), and moves down, 4 at a time. */
TEST(rechecks_both_ways)
{
	lane l;
	new_lane(&l, 4, false, changes_at_20s);
	run(&l, 15 * NS_S);
	REQUIRE(l.w == 16, "climbed to %d, want 16", l.w);
	run(&l, 140 * NS_S);
	if (l.w != 8) {
		log_history(&l);
		REQUIRE(false, "flying reads %d, want 8", l.w);
	}
	int downs = 0;
	tuner_status *h = status(&l);
	for (int i = 0; i < h->nhistory; i++) {
		tuner_decision *d = &h->history[i];
		if (((d->from == 16 && d->to == 12) || (d->from == 12 && d->to == 8)) && d->kept)
			downs++;
		CHECK(!(d->at > 20 * NS_S && d->from == 8 && d->to == 16 && d->kept), "went back up at %.2fs",
		      (double)d->at / NS_S);
	}
	if (downs != 2) {
		log_history(&l);
		CHECK(false, "didn't step down 16 -> 12 -> 8");
	}
	tuner_free(l.t);
}

TEST(fixed_never_moves)
{
	lane l;
	new_lane(&l, 4, true, scales);
	run(&l, 60 * NS_S);
	tuner_status *st = status(&l);
	CHECK(l.w == 4 && strcmp(st->mode, "fixed") == 0 && st->nhistory == 0, "flying reads %d, mode \"%s\", %d decisions",
	      l.w, st->mode, st->nhistory);
	tuner_free(l.t);
}

static bool always(int64_t now)
{
	(void)now;
	return true;
}

TEST(starved_holds)
{
	lane l;
	new_lane(&l, 4, false, scales);
	l.starved = always;
	run(&l, 60 * NS_S);
	tuner_status *st = status(&l);
	CHECK(l.w == 4 && strcmp(st->mode, "waiting for work") == 0 && st->nhistory == 0,
	      "flying reads %d, mode \"%s\", %d decisions", l.w, st->mode, st->nhistory);
	tuner_free(l.t);
}

static bool before_5s(int64_t now) { return now < 5 * NS_S; }

/* While another tuner is testing, no test starts, and nothing counts as
 * starved; one starts as soon as the other is done, and tuner_busy says so. */
TEST(waits_its_turn)
{
	lane l;
	new_lane(&l, 4, false, scales);
	l.wait = before_5s;
	run(&l, 5 * NS_S - TICK);
	tuner_status *st = status(&l);
	bool busy = tuner_busy(l.t);
	REQUIRE(l.w == 4 && !busy && st->nhistory == 0 && strcmp(st->mode, "waiting for work") != 0,
	        "while the other tuner tested: flying reads %d, busy %d, mode \"%s\", %d decisions", l.w, busy, st->mode,
	        st->nhistory);
	run(&l, 5 * NS_S + 3 * TICK);
	REQUIRE(tuner_busy(l.t), "no test started once the other tuner was done");
	run(&l, 30 * NS_S);
	CHECK(l.w == 16, "flying reads %d after waiting its turn, want 16", l.w);
	tuner_free(l.t);
}

static bool from_2s_to_3s(int64_t now) { return now > 2 * NS_S && now < 3 * NS_S; }

/* Starved in the middle of a test: the test is off and the number goes back. */
TEST(starved_mid_test_goes_back)
{
	lane l;
	new_lane(&l, 4, false, scales);
	l.starved = from_2s_to_3s;
	run(&l, 2500 * NS_MS);
	REQUIRE(l.w == 4, "flying reads %d during starvation, want 4 back", l.w);
	tuner_status *h = status(&l);
	if (h->nhistory != 1 || strcmp(h->history[0].note, "starved") != 0) {
		log_history(&l);
		REQUIRE(false, "%d decisions, want one \"starved\"", h->nhistory);
	}
	run(&l, 30 * NS_S);
	CHECK(l.w == 16, "flying reads %d after starvation, want 16", l.w);
	tuner_free(l.t);
}

static double nothing(int64_t now, int w)
{
	(void)now;
	(void)w;
	return 0;
}

/* Nothing flying (every read stuck): nothing to judge by, so it holds. */
TEST(too_few_flying_reads)
{
	lane l;
	new_lane(&l, 4, false, nothing);
	run(&l, 20 * NS_S);
	tuner_status *h = status(&l);
	if (l.w != 4 || h->nhistory == 0 || strcmp(h->history[0].note, "too few flying reads") != 0 ||
	    h->history[0].from != 4 || h->history[0].to != 8) {
		log_history(&l);
		CHECK(false, "flying reads %d", l.w);
	}
	tuner_free(l.t);
}

/* Ordinary jitter in the flying reads doesn't make it wander. */
TEST(steady_under_jitter)
{
	lane l;
	new_lane(&l, 4, false, flat);
	l.noise = 0.1;
	run(&l, 180 * NS_S);
	tuner_status *st = status(&l);
	if (st->changes > 1) {
		log_history(&l);
		CHECK(false, "%d changes on a flat drive", st->changes);
	}
	tuner_free(l.t);
}

/* Ops that began before a change don't count toward the measurement after it. */
TEST(old_ops_do_not_count)
{
	tuner *tu = tuner_new(tuner_default_config(), 4, false);
	tuner_step(tu, (tuner_probe){.now = 2 * NS_S}); /* past warmup: measuring 4 */
	pthread_mutex_lock(&tu->mu);
	tu->from = 2 * NS_S;
	tu->since = 2 * NS_S;
	pthread_mutex_unlock(&tu->mu);
	tuner_record(tu, (tuner_op){.start = NS_S, .end = 2100 * NS_MS, .bytes = 1 << 30});
	tuner_record(tu, (tuner_op){.start = 2050 * NS_MS, .end = 2100 * NS_MS, .bytes = 100});
	pthread_mutex_lock(&tu->mu);
	CHECK(tu->bytes == 100 && tu->ops == 1,
	      "counted %lld bytes in %d ops; only the op begun after the window's start counts", (long long)tu->bytes,
	      tu->ops);
	pthread_mutex_unlock(&tu->mu);
	tuner_free(tu);
}

/* Not in the Go tests: the engine records from reader threads while its
 * control loop steps and the display takes status, for the thread sanitizer. */
static void *conc_recorder(void *p)
{
	tuner *tu = p;
	for (int i = 0; i < 20000; i++)
		tuner_record(tu, (tuner_op){.start = (int64_t)i * NS_MS, .end = (int64_t)i * NS_MS + 1, .bytes = CHUNK});
	return NULL;
}

TEST(concurrent_use)
{
	tuner *tu = tuner_new(tuner_default_config(), 4, false);
	pthread_t r[3];
	for (size_t i = 0; i < QC_LEN(r); i++)
		r[i] = thread_start(conc_recorder, tu);
	tuner_status st;
	for (int i = 0; i < 2000; i++) {
		tuner_step(tu, (tuner_probe){.now = (int64_t)i * 10 * NS_MS});
		tuner_get_status(tu, (int64_t)i * 10 * NS_MS, &st);
		tuner_busy(tu);
		tuner_readers(tu);
		if (i == 1000)
			tuner_set_max(tu, 6);
	}
	for (size_t i = 0; i < QC_LEN(r); i++)
		pthread_join(r[i], NULL);
	CHECK(tuner_readers(tu) <= 6, "readers %d over the max of 6", tuner_readers(tu));
	tuner_free(tu);
}
