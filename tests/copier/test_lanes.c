/* test_lanes.c: Go's lanes_test.go: the dispatcher's lanes, seen from copy
 * mode, through a drive stand-in in the read fault. */
#include "helpers.h"

static bool slow_prefix_a(void *ctx, const char *show, int64_t off)
{
	(void)ctx, (void)off;
	return str_has_prefix(show, "a-");
}

/* One big file sits in an old region (200 ms a read, served in parallel);
 * sixteen fresh files take 10 ms a read. While there's fresh work and more to
 * explore, the slow file gets only the slow lane's 4 slots (it's the only
 * slow file, so it may have all 4); once everything is explored and nothing
 * fresh is left, it fills the queue. (Its one region always has a read out,
 * so there's nothing to probe, and the reserve's slots go to it too.) */
TEST(fresh_files_go_by_the_slow_lane)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	spec specs[17] = {{"a-slow.bin", 48 << 16, 0}}; /* 48 chunks of 64 KiB */
	char names[16][16];
	for (int i = 0; i < 16; i++) {
		snprintf(names[i], sizeof names[i], "b-%02d.bin", i);
		specs[i + 1] = (spec){names[i], 4 << 16, 0};
	}
	make_tree(src, specs, 17);
	drive *d = new_drive(slow_prefix_a, NULL, 200 * NS_MS, 10 * NS_MS, 64);
	d->fast_at_slow_key = 24;
	char *dst = jn(base, "d");
	copier *e = RUN_WITH(lanes(jn(base, "e.txt"), 4, 4, 16, PLAN_ORDER_DFS), drive_read, d, slash(src), dst);
	check_run(e, 17, src, dst);
	int per_max = drive_per_max(d, "a-slow.bin");
	t_logf("slow file: at most %d reads at once while fresh work remained, %d overall; %d of 64 fresh chunks done when it was half done",
	       d->slow_before_fast_done, per_max, d->fast_at_slow);
	CHECK(d->fast_at_slow >= 64, "only %d of 64 fresh chunks went by during the slow file's first half", d->fast_at_slow);
	/* the slow lane, plus the try that found it slow */
	CHECK(d->slow_before_fast_done >= 4 && d->slow_before_fast_done <= 4 + 1,
	      "the slow file had up to %d reads at once while fresh work remained; want its slow lane of 4",
	      d->slow_before_fast_done);
	CHECK(per_max >= 12 && d->all_max <= 16,
	      "slow file up to %d at once, %d in all; with everything explored, nothing fresh and nothing to probe it should fill the queue of 16, and no more",
	      per_max, d->all_max);
}

typedef struct {
	pthread_mutex_t mu;
	VEC(int64_t) at;
	VEC(int) in_slow;
} slow_samples;

static void sample_slow(void *ctx, int64_t at, const status_snapshot *s)
{
	slow_samples *ss = ctx;
	pthread_mutex_lock(&ss->mu);
	vec_push(&ss->at, at);
	vec_push(&ss->in_slow, s->in_slow);
	pthread_mutex_unlock(&ss->mu);
}

/* Old files: the slow lane's 4 slots read them, the other 4 explore (and get
 * stuck on old files too). Once a fresh file turns up, slow reads stay at the
 * slow lane's 4 while fresh work lasts. */
TEST(slow_backs_off_when_fresh_turns_up)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	spec specs[36];
	char names[36][16];
	for (int i = 0; i < 20; i++) {
		snprintf(names[i], sizeof names[i], "a-%02d.bin", i);
		specs[i] = (spec){names[i], 4 << 16, 0};
	}
	for (int i = 0; i < 16; i++) {
		snprintf(names[20 + i], sizeof names[0], "b-%02d.bin", i);
		specs[20 + i] = (spec){names[20 + i], 8 << 16, 0};
	}
	make_tree(src, specs, 36);
	drive *d = new_drive(slow_prefix_a, NULL, 100 * NS_MS, 20 * NS_MS, 128);
	slow_samples ss = {PTHREAD_MUTEX_INITIALIZER, {0}, {0}};
	char *dst = jn(base, "d");
	copier *e = run_polled((const char *const[]){slash(src), dst, NULL}, lanes(jn(base, "e.txt"), 4, 4, 8, PLAN_ORDER_DFS),
	                       drive_read, d, sample_slow, &ss);
	check_run(e, 36, src, dst);
	int64_t from = d->first_fast + 250 * NS_MS, to = d->last_fast;
	int most = 0;
	for (size_t i = 0; i < ss.at.n; i++)
		if (ss.at.v[i] > from && ss.at.v[i] < to)
			most = QC_MAX(most, ss.in_slow.v[i]);
	t_logf("up to %d reads at once; once fresh work turned up: at most %d slow reads (over %lld ms)", d->all_max, most,
	       (long long)((to - from) / NS_MS));
	CHECK(d->all_max <= 8, "%d reads at once; the queue is 8", d->all_max);
	REQUIRE(to - from >= 200 * NS_MS, "fresh phase too short to judge (%lld ms)", (long long)((to - from) / NS_MS));
	CHECK(most <= 4, "%d slow reads in flight while fresh work remained; they should have backed off to the slow lane of 4",
	      most);
}

static bool slow_regions_0_4(void *ctx, const char *show, int64_t off)
{
	(void)ctx, (void)show;
	int64_t r = off / (256 << 10);
	return r == 0 || r == 4;
}

/* A big file with old regions (0 and 4 of 8) and fresh ones: the fresh
 * regions are found by breadth-first tries and read in the flying slots
 * while the old ones grind in the slow lane. */
TEST(regions_are_judged_apart)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"big.bin", 8 << 18, 0}); /* 8 regions of 256 KiB, 4 chunks each */
	drive *d = new_drive(slow_regions_0_4, NULL, 200 * NS_MS, NS_MS, 24);
	d->fast_at_slow_key = 4;
	copier_options o = lanes(jn(base, "e.txt"), 4, 2, 12, PLAN_ORDER_DFS);
	o.region_size = 256 << 10;
	char *dst = jn(base, "d");
	copier *e = RUN_WITH(o, drive_read, d, slash(src), dst);
	check_run(e, 1, src, dst);
	t_logf("%d of 24 fresh chunks done when the old regions were half done", d->fast_at_slow);
	CHECK(d->fast_at_slow >= 24, "only %d of 24 fresh chunks went by while the old regions' first half was read",
	      d->fast_at_slow);
}

/* --no-lanes reads like rclone: files in order, readers at a time, one read
 * each, slow or not. */
TEST(no_lanes_reads_like_rclone)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"a-slow.bin", 8 << 16, 0}, {"b-0.bin", 4 << 16, 0}, {"b-1.bin", 4 << 16, 0}, {"b-2.bin", 4 << 16, 0});
	drive *d = new_drive(slow_prefix_a, NULL, 100 * NS_MS, NS_MS, 12);
	copier_options o = in_order(jn(base, "e.txt"), 4, PLAN_ORDER_DFS);
	o.chunk = 64 << 10;
	char *dst = jn(base, "d");
	copier *e = RUN_WITH(o, drive_read, d, slash(src), dst);
	check_run(e, 4, src, dst);
	int per = drive_per_max(d, "a-slow.bin");
	CHECK(per == 1 && d->all_max <= 4, "slow file %d reads at once, %d in all; want 1 per file, 4 in all", per, d->all_max);
}

/* A drive that works on 8 reads at once (2 ms each): the queue measured at
 * the start comes out at 8, give or take one step of the counts tried. */
TEST(queue_measured)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"f.bin", 1 << 20, 0});
	slots_drive sd;
	slots_init(&sd, 8, 2 * NS_MS);
	copier_options o = opts(jn(base, "e.txt"));
	o.queue = 0;
	char *dst = jn(base, "d");
	copier *e = RUN_WITH(o, slots_read, &sd, slash(src), dst);
	check_run(e, 1, src, dst);
	status_snapshot s = snap(e);
	t_logf("queue %d, %s", s.queue, status_str(s.queue_how));
	CHECK(strcmp(status_str(s.queue_how), "measured") == 0 && s.queue >= 8 && s.queue <= 12,
	      "queue %d (%s); want 8 measured", s.queue, status_str(s.queue_how));
}

static int sleep_100ms(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)ctx, (void)show, (void)off, (void)n, (void)err;
	sleep_ns(100 * NS_MS);
	return 0;
}

/* With no fresh data to measure on, the queue stays at 32. */
TEST(queue_not_measured_without_fresh_data)
{
	dispatch_calibrate_budget = 300 * NS_MS; /* this test's process only */
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"a.bin", 64 << 10, 0}, {"b.bin", 64 << 10, 0}, {"c.bin", 64 << 10, 0}, {"d.bin", 64 << 10, 0});
	copier_options o = opts(jn(base, "e.txt"));
	o.queue = 0;
	char *dst = jn(base, "d");
	copier *e = RUN_WITH(o, sleep_100ms, NULL, slash(src), dst);
	check_run(e, 4, src, dst);
	status_snapshot s = snap(e);
	CHECK(s.queue == 32 && strcmp(status_str(s.queue_how), "default") == 0, "queue %d (%s); want 32, not measured", s.queue,
	      status_str(s.queue_how));
}

typedef struct {
	pthread_mutex_t mu;
	cp_strmap marked;
	bool recovered;
} marks;

static void mark_quarantined(void *ctx, int64_t at, const status_snapshot *s)
{
	(void)at;
	marks *m = ctx;
	pthread_mutex_lock(&m->mu);
	for (size_t i = 0; i < s->active.n; i++)
		if (s->active.v[i].quarantined)
			cp_strmap_put(&m->marked, status_str(s->active.v[i].show), NULL);
	pthread_mutex_unlock(&m->mu);
}

/* The display's file list learns from the snapshot which files are
 * quarantined (paused): slow files waiting for the slow lane (of 1 here);
 * never the fresh ones. */
TEST(snapshot_marks_quarantined_files)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"a-slow-0.bin", 4 << 16, 0}, {"a-slow-1.bin", 4 << 16, 0}, {"a-slow-2.bin", 4 << 16, 0},
	          {"a-slow-3.bin", 4 << 16, 0}, {"b-0.bin", 4 << 16, 0}, {"b-1.bin", 4 << 16, 0}, {"b-2.bin", 4 << 16, 0},
	          {"b-3.bin", 4 << 16, 0});
	drive *d = new_drive(slow_prefix_a, NULL, 100 * NS_MS, 10 * NS_MS, 16);
	marks m = {PTHREAD_MUTEX_INITIALIZER, {0}, false};
	char *dst = jn(base, "d");
	copier *e = run_polled((const char *const[]){slash(src), dst, NULL}, lanes(jn(base, "e.txt"), 4, 1, 8, PLAN_ORDER_DFS),
	                       drive_read, d, mark_quarantined, &m);
	check_run(e, 8, src, dst);
	int n = 0;
	for (size_t i = 0; i < m.marked.cap; i++) {
		if (m.marked.used[i] != 1)
			continue;
		if (str_has_prefix(m.marked.keys[i], "a-"))
			n++;
		if (str_has_prefix(m.marked.keys[i], "b-"))
			t_fail(__FILE__, __LINE__, "fresh file %s was shown as quarantined", m.marked.keys[i]);
	}
	CHECK(n >= 2, "%d slow files were shown as quarantined; with a slow lane of 1, most should wait", n);
}

static bool slow_first_mib(void *ctx, const char *show, int64_t off)
{
	(void)ctx, (void)show;
	return off < 1 << 20;
}

static void mark_recovered(void *ctx, int64_t at, const status_snapshot *s)
{
	(void)at;
	marks *m = ctx;
	pthread_mutex_lock(&m->mu);
	for (size_t i = 0; i < s->active.n; i++)
		m->recovered = m->recovered || s->active.v[i].recovered;
	pthread_mutex_unlock(&m->mu);
}

/* A file whose start is old and whose middle is fresh is reported as
 * recovered while its fresh region is read. */
TEST(snapshot_marks_recovered_files)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"big.bin", 4 << 20, 0}); /* 4 regions of 1 MiB, 16 chunks each */
	drive *d = new_drive(slow_first_mib, NULL, 200 * NS_MS, 20 * NS_MS, 48);
	copier_options o = lanes(jn(base, "e.txt"), 4, 2, 12, PLAN_ORDER_DFS);
	o.region_size = 1 << 20;
	marks m = {PTHREAD_MUTEX_INITIALIZER, {0}, false};
	char *dst = jn(base, "d");
	copier *e = run_polled((const char *const[]){slash(src), dst, NULL}, o, drive_read, d, mark_recovered, &m);
	check_run(e, 1, src, dst);
	CHECK(m.recovered, "the file was never shown as recovered while its fresh regions were read");
}

typedef struct {
	pthread_mutex_t mu;
	int exploring, filled, probing, all;
} fill_marks;

static void mark_fill(void *ctx, int64_t at, const status_snapshot *s)
{
	(void)at;
	fill_marks *m = ctx;
	pthread_mutex_lock(&m->mu);
	if (s->in_try > 0)
		m->exploring = QC_MAX(m->exploring, s->in_slow);
	else
		m->filled = QC_MAX(m->filled, s->in_slow);
	m->probing = QC_MAX(m->probing, s->in_probe);
	m->all = QC_MAX(m->all, s->in_fly + s->in_slow + s->in_try + s->in_probe);
	pthread_mutex_unlock(&m->mu);
}

static int sleep_80ms(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)ctx, (void)show, (void)off, (void)n, (void)err;
	sleep_ns(80 * NS_MS);
	return 0;
}

/* With a slow lane of 1, while there's more to explore only one slow file at
 * a time gets slow-lane reads; once everything is explored and nothing is
 * fresh, slow reads fill the queue (5), but probes come first on the
 * reserve's 2 slots. */
TEST(quarantine_then_fill)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	spec specs[12];
	char names[12][16];
	for (int i = 0; i < 12; i++) {
		snprintf(names[i], sizeof names[i], "a-%02d.bin", i);
		specs[i] = (spec){names[i], 6 << 16, 0};
	}
	make_tree(src, specs, 12);
	fill_marks m = {PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0};
	char *dst = jn(base, "d");
	copier *e = run_polled((const char *const[]){slash(src), dst, NULL}, lanes(jn(base, "e.txt"), 4, 1, 5, PLAN_ORDER_DFS),
	                       sleep_80ms, NULL, mark_fill, &m);
	check_run(e, 12, src, dst);
	t_logf("slow-lane reads at once: at most %d while exploring, %d after; up to %d probes, %d reads in all", m.exploring,
	       m.filled, m.probing, m.all);
	CHECK(m.exploring <= 1, "%d slow-lane reads at once while there was more to explore; the lane is 1", m.exploring);
	CHECK(m.filled >= 3, "only %d slow-lane reads at once after everything was explored; slow work should fill the queue of 5 around the probes",
	      m.filled);
	CHECK(m.probing == 2 && m.all <= 5, "up to %d probes and %d reads at once; the reserve of 2 should probe, within the queue of 5",
	      m.probing, m.all);
}
