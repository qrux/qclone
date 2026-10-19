/* test_probe.c: Go's probe_test.go: the chunk, the reserve, probes, and
 * R's tuner, seen from copy mode. */
#include "helpers.h"

/* With no --chunk, a read is the largest the source disk takes in one
 * command: at most 256 KiB, in whole 4 KiB, at least 16 KiB. */
TEST(chunk_is_one_command)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"f.bin", 100, 0});
	struct {
		const char *name;
		int chunk;
		sim_profile p;
		int want;
		const char *how;
	} cases[6] = {
	    {"bridge of 64K", 0, sim_bridged(), 64 << 10, "disk"},
	    {"no limit known", 0, sim_degraded(), 256 << 10, "default"},
	    {"disk takes 1M", 0, sim_degraded(), 256 << 10, "disk"},
	    {"odd limit", 0, sim_degraded(), 100 << 10, "disk"},
	    {"tiny limit", 0, sim_degraded(), 16 << 10, "disk"},
	    {"--chunk given", 1 << 20, sim_bridged(), 1 << 20, "set"},
	};
	cases[2].p.max_transfer = 1 << 20;
	cases[3].p.max_transfer = (100 << 10) + 3;
	cases[4].p.max_transfer = 6000;
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		copier_options o = opts(jn(base, "e.txt"));
		sim_device *dev = sim_device_new(cases[i].p);
		o.chunk = cases[i].chunk;
		o.sim = sim_device_drive(dev);
		copier *e = NEW_ENGINE(o, slash(src), jn(base, "d"));
		status_snapshot s = snap(e);
		CHECK(s.chunk == cases[i].want && strcmp(status_str(s.chunk_how), cases[i].how) == 0,
		      "%s: chunk %d (%s); want %d (%s)", cases[i].name, s.chunk, status_str(s.chunk_how), cases[i].want,
		      cases[i].how);
		status_snapshot_free(&s);
		engine_free(e);
		sim_device_free(dev);
	}
}

/* Slow work never gets the reserve (dispatch's own tests have the numbers):
 * R stays under Q less the reserve whatever --slow-lane asks for. */
TEST(reserve)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"f.bin", 100, 0});
	copier_options o = opts(jn(base, "e.txt"));
	o.slow_lane = 64;
	copier *e = NEW_ENGINE(o, slash(src), jn(base, "d"));
	struct {
		int q;
		int64_t want;
	} cases[] = {{32, 24}, {16, 8}, {8, 4}, {2, 1}, {1, 0}};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		dispatch_set_queue(e->d, cases[i].q, "set");
		dispatch_stats ds;
		dispatch_get_stats(e->d, mono_ns(), &ds);
		CHECK(ds.slow_lane <= cases[i].want, "queue %d: slow lane up to %d; want at most %lld", cases[i].q, ds.slow_lane,
		      (long long)cases[i].want);
	}
}

typedef struct {
	int64_t t0, busy;
} busy_start;

static bool misjudged(void *ctx, const char *show, int64_t off)
{
	(void)off;
	busy_start *b = ctx;
	return str_has_prefix(show, "a-") || mono_ns() - b->t0 < b->busy;
}

typedef struct {
	pthread_mutex_t mu;
	int64_t t0;
	int64_t b_done, a_done;
	int64_t fresh;
} probe_marks;

static void mark_probes(void *ctx, int64_t at, const status_snapshot *s)
{
	probe_marks *m = ctx;
	pthread_mutex_lock(&m->mu);
	bool a_left = false, b_left = false;
	for (size_t i = 0; i < s->active.n; i++) {
		a_left = a_left || str_has_prefix(status_str(s->active.v[i].show), "a-");
		b_left = b_left || str_has_prefix(status_str(s->active.v[i].show), "b-");
	}
	if (!b_left && m->b_done == 0)
		m->b_done = at - m->t0;
	if (!a_left && m->a_done == 0 && s->files_done > 0)
		m->a_done = at - m->t0;
	m->fresh = QC_MAX(m->fresh, s->probed_fresh);
	pthread_mutex_unlock(&m->mu);
}

/* Every file is judged slow at first: for the first 400 ms the drive takes
 * 100 ms a read (as a busy drive does, whatever the data). After that, the
 * b- files read in 2 ms; the a- files stay old. Everything is explored early,
 * so slow work fills the queue but for the reserve, whose probes find the b-
 * files fresh again: they're done long before the slow lane would have
 * reached them (without probes, about 1.8 s), while the a- files are still
 * grinding. */
TEST(probes_find_misjudged_files)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	spec specs[12];
	char names[12][16];
	for (int i = 0; i < 6; i++) {
		snprintf(names[2 * i], 16, "a-%d.bin", i);
		snprintf(names[2 * i + 1], 16, "b-%d.bin", i);
		specs[2 * i] = (spec){names[2 * i], 16 << 16, 0};
		specs[2 * i + 1] = (spec){names[2 * i + 1], 16 << 16, 0};
	}
	make_tree(src, specs, 12);
	const int64_t busy = 400 * NS_MS;
	busy_start bs = {0, busy};
	drive *d = new_drive(misjudged, &bs, 100 * NS_MS, 2 * NS_MS, 0);
	probe_marks m = {PTHREAD_MUTEX_INITIALIZER, 0, 0, 0, 0};
	char *dst = jn(base, "d");
	bs.t0 = m.t0 = mono_ns();
	copier *e = run_polled((const char *const[]){slash(src), dst, NULL}, lanes(jn(base, "e.txt"), 4, 2, 8, PLAN_ORDER_DFS),
	                       drive_read, d, mark_probes, &m);
	check_run(e, 12, src, dst);
	if (m.a_done == 0) /* the run ended between polls */
		m.a_done = mono_ns() - m.t0;
	t_logf("b- files done at %lld ms, a- files at %lld ms; %lld probes came back fresh", (long long)(m.b_done / NS_MS),
	       (long long)(m.a_done / NS_MS), (long long)m.fresh);
	CHECK(m.fresh >= 1, "no probe came back fresh");
	CHECK(m.b_done != 0 && m.b_done <= busy + 900 * NS_MS,
	      "the b- files were done at %lld ms; probes should have found them fresh soon after %lld ms",
	      (long long)(m.b_done / NS_MS), (long long)(busy / NS_MS));
	CHECK(m.a_done >= m.b_done + 400 * NS_MS,
	      "the a- files were done at %lld ms, too soon after the b- files (%lld ms) for this to show anything",
	      (long long)(m.a_done / NS_MS), (long long)(m.b_done / NS_MS));
}

typedef struct {
	pthread_mutex_t mu;
	cp_strmap marked;
} quarantine_marks;

static void mark_q(void *ctx, int64_t at, const status_snapshot *s)
{
	(void)at;
	quarantine_marks *m = ctx;
	pthread_mutex_lock(&m->mu);
	for (size_t i = 0; i < s->active.n; i++)
		if (s->active.v[i].quarantined)
			cp_strmap_put(&m->marked, status_str(s->active.v[i].show), NULL);
	pthread_mutex_unlock(&m->mu);
}

/* On the bridged drive (64 KiB commands, 32 in the drive, macOS's queue in
 * front), reads of one command each never queue in macOS, so fresh files are
 * judged by the drive, not by the wait behind old reads: none is ever
 * quarantined, while every old one is. */
TEST(bridged_drive_keeps_fresh_fresh)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	spec specs[28];
	char names[28][16];
	for (int i = 0; i < 12; i++) {
		snprintf(names[i], 16, "old/%02d.bin", i);
		specs[i] = (spec){names[i], 8 << 16, 0};
	}
	for (int i = 0; i < 16; i++) {
		snprintf(names[12 + i], 16, "new/%02d.bin", i);
		specs[12 + i] = (spec){names[12 + i], 32 << 16, 0};
	}
	make_tree(src, specs, 28);
	copier_options o = opts(jn(base, "e.txt"));
	sim_device *dev = sim_device_new(sim_bridged());
	o.chunk = 0;
	o.sim = sim_device_drive(dev);
	o.order = PLAN_ORDER_HASH;
	quarantine_marks m = {PTHREAD_MUTEX_INITIALIZER, {0}};
	char *dst = jn(base, "d");
	copier *e = run_polled((const char *const[]){slash(src), dst, NULL}, o, NULL, NULL, mark_q, &m);
	check_run(e, 28, src, dst);
	status_snapshot s = snap(e);
	int old = 0, fresh = 0;
	for (size_t i = 0; i < m.marked.cap; i++) {
		if (m.marked.used[i] != 1)
			continue;
		if (str_has_prefix(m.marked.keys[i], "old/"))
			old++;
		else {
			fresh++;
			t_fail(__FILE__, __LINE__, "fresh file quarantined: %s", m.marked.keys[i]);
		}
	}
	t_logf("chunk %d (%s); quarantined: %d old, %d fresh", s.chunk, status_str(s.chunk_how), old, fresh);
	CHECK(s.chunk == 64 << 10, "chunk %d; want the bridge's 64K", s.chunk);
	CHECK(old >= 6, "only %d of 12 old files were quarantined", old);
}

typedef struct {
	copier *e;
	stoptok *stop;
	VEC(tuner_decision) decided;
	stoptok quit;
	int64_t deadline; /* Go's context.WithTimeout(10 s) */
} decision_watch;

static void *watch_decisions(void *arg)
{
	decision_watch *w = arg;
	while (!stop_done(w->stop) && !stop_done(&w->quit)) {
		if (mono_ns() >= w->deadline) {
			stop_cancel(w->stop);
			break;
		}
		tuner_status st;
		tuner_get_status(dispatch_slow_tuner(w->e->d), 0, &st);
		for (int i = 0; i < st.nhistory; i++) {
			tuner_decision d = st.history[i];
			if (strcmp(d.note, "kept") == 0 || strcmp(d.note, "not kept") == 0) {
				vec_push(&w->decided, d);
				stop_cancel(w->stop);
				break;
			}
		}
		sleep_ns(5 * NS_MS);
	}
	return NULL;
}

/* A drive that serves one read at a time, 20 ms each: its total is fixed, so
 * giving the slow lane more slots only takes them from the tries. R's tuner
 * is judged on every read, so it sees no gain and keeps R at 4; judged on the
 * slow lane's reads alone it took the tries' share and called it a gain
 * (4 -> 8 here, about +100%). The copy (60 MiB, over 10 s of work, so the
 * tuners don't hold for the end) stops once R's first test is decided. */
TEST(slow_lane_cant_win_by_starving_tries)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	spec specs[60];
	char names[60][16];
	for (int i = 0; i < 60; i++) {
		snprintf(names[i], 16, "a-%02d.bin", i);
		specs[i] = (spec){names[i], 16 << 16, 0};
	}
	make_tree(src, specs, 60);
	copier_options o = opts(jn(base, "e.txt"));
	o.queue = 16;
	o.chunk = 64 << 10;
	o.region_size = 256 << 10; /* 4 regions a file, 4 chunks a region */
	o.order = PLAN_ORDER_DFS;
	tuner_config cfg = dispatch_slow_tuner_config(DISPATCH_MAX_QUEUE);
	/* Settle past a read's wait (16 x 20 ms); after a start with nothing slow
	 * yet ("starved"), back in 0.5 s. */
	cfg.window = NS_S;
	cfg.settle = 500 * NS_MS;
	cfg.recheck = 3 * NS_S;
	o.slow_tuner_set = true;
	o.slow_tuner = cfg;
	copier *e = NEW_ENGINE(o, slash(src), jn(base, "d"));
	dispatch_set_queue(e->d, 16, "set");
	stoptok stop;
	stop_init(&stop);
	slots_drive one;
	slots_init(&one, 1, 20 * NS_MS);
	e->read_fault = slots_read;
	e->read_fault_ctx = &one;
	decision_watch w = {e, &stop, {0}, {0}, mono_ns() + 10 * NS_S};
	stop_init(&w.quit);
	pthread_t t = thread_start(watch_decisions, &w);
	run_engine(e, &o, &stop);
	stop_cancel(&w.quit);
	pthread_join(t, NULL);
	tuner_status st;
	tuner_get_status(dispatch_slow_tuner(e->d), 0, &st);
	for (int i = 0; i < st.nhistory; i++)
		t_logf("%5.1fs R %d -> %d: %+.0f%% %s", (double)st.history[i].at / 1e9, st.history[i].from, st.history[i].to,
		       st.history[i].gain * 100, st.history[i].note);
	REQUIRE(w.decided.n > 0, "R's first test wasn't decided within 10 s");
	tuner_decision d = w.decided.v[0];
	CHECK(!d.kept, "R %d -> %d kept (%+.0f%%); the drive's total can't grow, so it should have stayed at 4", d.from, d.to,
	      d.gain * 100);
}

typedef struct {
	pthread_mutex_t mu;
	int64_t t0;
	int first_chunk;
	char first_how[16];
	int64_t shrunk;
} split_marks;

static void mark_split(void *ctx, int64_t at, const status_snapshot *s)
{
	split_marks *m = ctx;
	pthread_mutex_lock(&m->mu);
	if (m->first_chunk == 0) {
		m->first_chunk = s->chunk;
		snprintf(m->first_how, sizeof m->first_how, "%s", status_str(s->chunk_how));
	}
	if (m->shrunk == 0 && s->chunk < m->first_chunk)
		m->shrunk = at - m->t0;
	pthread_mutex_unlock(&m->mu);
}

/* A drive that cuts reads into 64 KiB commands without saying so (as the
 * real one v5 ran on did): the chunk starts at 256 KiB, the disk's counters
 * show four ops a read, and it shrinks to 64 KiB. A drive that doesn't cut
 * reads up keeps 256 KiB. */
TEST(split_measured)
{
	sim_profile quiet = sim_bridged();
	quiet.unpublished = true;
	struct {
		const char *name;
		sim_profile p;
		int want;
		const char *how;
	} cases[] = {
	    {"cut into 64K, unpublished", quiet, 64 << 10, "measured"},
	    {"not cut up", sim_degraded(), 256 << 10, "default"},
	};
	for (size_t c = 0; c < QC_LEN(cases); c++) {
		char dirname[16];
		snprintf(dirname, sizeof dirname, "case%zu", c);
		char *base = sub(dirname);
		char *src = jn(base, "s");
		spec specs[12];
		char names[12][16];
		for (int i = 0; i < 12; i++) {
			snprintf(names[i], 16, "old/%02d.bin", i);
			specs[i] = (spec){names[i], 16 << 16, 0};
		}
		make_tree(src, specs, 12);
		copier_options o = opts(jn(base, "e.txt"));
		sim_device *dev = sim_device_new(cases[c].p);
		o.chunk = 0;
		o.sim = sim_device_drive(dev);
		split_marks m = {PTHREAD_MUTEX_INITIALIZER, mono_ns(), 0, "", 0};
		char *dst = jn(base, "d");
		copier *e = run_polled((const char *const[]){slash(src), dst, NULL}, o, NULL, NULL, mark_split, &m);
		check_run(e, 12, src, dst);
		status_snapshot s = snap(e);
		t_logf("%s: chunk %dK (%s) at first, %dK (%s) at the end, shrunk at %lld ms", cases[c].name, m.first_chunk >> 10,
		       m.first_how, s.chunk >> 10, status_str(s.chunk_how), (long long)(m.shrunk / NS_MS));
		CHECK(m.first_chunk == 256 << 10 && s.chunk == cases[c].want && strcmp(status_str(s.chunk_how), cases[c].how) == 0,
		      "%s: chunk %d (%s) at first, %d (%s) at the end; want 256K, then %d (%s)", cases[c].name, m.first_chunk,
		      m.first_how, s.chunk, status_str(s.chunk_how), cases[c].want, cases[c].how);
	}
}
