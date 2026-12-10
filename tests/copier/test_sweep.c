/* test_sweep.c: Go's sweep_test.go: a spinning source. */
#include "helpers.h"

static cp_piece pc(int64_t key) { return (cp_piece){NULL, key, 10, key}; }

static void take_n(cp_elevator *el, int k, VEC(int64_t) * got)
{
	for (int i = 0; i < k; i++) {
		cp_piece q;
		REQUIRE(cp_elevator_take(el, NULL, &q), "ran dry");
		vec_push(got, q.key);
	}
}

TEST(elevator_one_way)
{
	cp_elevator el;
	cp_elevator_init(&el);
	cp_piece a[] = {pc(40), pc(10), pc(70), pc(20)};
	cp_elevator_add(&el, a, 4);
	VEC(int64_t) got = {0};
	take_n(&el, 2, (void *)&got); /* 10, 20; the head is at 30 */
	cp_piece b[] = {pc(5), pc(60), pc(30)};
	cp_elevator_add(&el, b, 3);   /* 5 is behind: next sweep; 30 and 60 join this one */
	take_n(&el, 4, (void *)&got); /* 30, 40, 60, 70 */
	take_n(&el, 1, (void *)&got); /* back to the lowest: 5 */
	int64_t want[] = {10, 20, 30, 40, 60, 70, 5};
	bool same = got.n == QC_LEN(want);
	for (size_t i = 0; same && i < got.n; i++)
		same = got.v[i] == want[i];
	REQUIRE(same, "served the wrong order");
	REQUIRE(cp_elevator_sweep_count(&el) == 2, "%d sweeps", cp_elevator_sweep_count(&el));
	/* Skip-ahead drops what's within the jump, and nothing past it. */
	cp_piece c[] = {pc(100), pc(120), pc(200)};
	cp_elevator_add(&el, c, 3);
	got.n = 0;
	take_n(&el, 1, (void *)&got); /* 100; the head is at 110 */
	cp_pieces skipped = cp_elevator_skip(&el, 50);
	REQUIRE(skipped.n == 1 && skipped.v[0].key == 120, "skipped %zu pieces", skipped.n);
	take_n(&el, 1, (void *)&got);
	REQUIRE(got.v[1] == 200, "after the skip: %lld", (long long)got.v[1]);
	cp_elevator_destroy(&el);
}

TEST(plan_units)
{
	struct {
		const char *show;
		int64_t n;
	} mk[] = {
	    {"r/a/1", 30},   {"r/a/2", 30}, /* a: 60, fits */
	    {"r/b/x/1", 50}, {"r/b/x/2", 50}, {"r/b/3", 20}, {"r/b/huge", 500}, /* b doesn't: descend */
	    {"r/c", 10},
	};
	cp_file files[QC_LEN(mk)];
	cp_file *fs[QC_LEN(mk)];
	memset(files, 0, sizeof files);
	for (size_t i = 0; i < QC_LEN(mk); i++) {
		files[i].show = (char *)mk[i].show;
		files[i].todo = mk[i].n;
		fs[i] = &files[i];
	}
	cp_units us = cp_plan_units(fs, QC_LEN(fs), 100);
	strvec got = {0};
	for (size_t i = 0; i < us.n; i++) {
		sbuf b = {0};
		sb_printf(&b, "%s:", us.v[i].name);
		for (size_t k = 0; k < us.v[i].n; k++)
			sb_printf(&b, "%s%s", k ? "," : "", us.v[i].files[k]->show);
		if (us.v[i].stream)
			sb_add(&b, " (stream)");
		strvec_push(&got, sb_str(&b));
		sb_free(&b);
	}
	const char *want[] = {
	    "r/a/:r/a/1,r/a/2", "r/b/x/:r/b/x/1,r/b/x/2", "r/b/:r/b/3", "r/b/:r/b/huge (stream)", "r/:r/c",
	};
	bool same = got.n == QC_LEN(want);
	for (size_t i = 0; same && i < got.n; i++)
		same = strcmp(got.v[i], want[i]) == 0;
	strvec wv = {0};
	for (size_t i = 0; i < QC_LEN(want); i++)
		strvec_push(&wv, want[i]);
	REQUIRE(same, "units:\n%s\nwant:\n%s", joined(&got, "\n"), joined(&wv, "\n"));
	cp_units_free(&us);
}

/* spinning is a fast simulated disk for the tests: 1/100th of real time. */
static sim_hdd_profile spinning(void)
{
	sim_hdd_profile p = sim_spinning();
	p.size = 8LL << 30;
	p.scale = 0.01;
	return p;
}

#define SPIN_FILES 42
static char spin_names[SPIN_FILES][32];

static size_t spinning_tree(const char *src, spec *files)
{
	for (int i = 0; i < 40; i++) {
		snprintf(spin_names[i], sizeof spin_names[i], "d%d/f%02d.bin", i % 4, i);
		files[i] = (spec){spin_names[i], 200000 + i * 30011, 0};
	}
	files[40] = (spec){"big/one.bin", 5 << 20, 0};
	files[41] = (spec){"empty", 0, 0};
	make_tree(src, files, SPIN_FILES);
	return SPIN_FILES;
}

static copier *run_spinning(const char *const *args, copier_options o, void (*hook)(copier *, void *), void *ctx)
{
	copier *e = new_engine(args, o);
	REQUIRE(e->sw != NULL, "no sweeper for a spinning source");
	if (hook)
		hook(e, ctx);
	run_engine(e, &o, NULL);
	return e;
}
#define RUN_SPINNING(o, hook, ctx, ...) run_spinning((const char *const[]){__VA_ARGS__, NULL}, o, hook, ctx)

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* travel_in_order is how far the head would go reading every file in S
 * order, by the simulator's own map. */
static int64_t travel_in_order(sim_hdd *d, const char *src, const spec *files, size_t n)
{
	strvec shows = {0};
	for (size_t i = 0; i < n; i++)
		strvec_push(&shows, files[i].path);
	qsort(shows.v, shows.n, sizeof shows.v[0], cmp_str);
	int64_t travel = 0, head = 0;
	extent_vec es = {0};
	for (size_t i = 0; i < shows.n; i++) {
		struct stat st;
		stat(jn(src, shows.v[i]), &st);
		sim_hdd_extents(d, shows.v[i], st.st_size, &es);
		for (size_t k = 0; k < es.n; k++) {
			travel += es.v[k].physical > head ? es.v[k].physical - head : head - es.v[k].physical;
			head = es.v[k].physical + es.v[k].length;
		}
	}
	vec_free(&es);
	return travel;
}

/* The sweep reads in disk order: the head crosses the disk about once,
 * against back and forth for every file in S order. (The files sit at random
 * places, so each is a seek either way; what disk order saves is travel.) */
TEST(sweep_reads_in_disk_order)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	spec files[SPIN_FILES];
	size_t nf = spinning_tree(src, files);
	xattr_set(jn(src, "d1/f05.bin"), "user.ai.treeflow.test.walk", "read in the walk", 16, NULL);
	tag_add(jn(src, "d2/f10.bin"), NULL); /* its own yellow, which the copy keeps */
	sim_hdd *d = sim_hdd_new(spinning());
	copier_options o = opts(jn(base, "e.txt"));
	o.sim = sim_hdd_drive(d);
	copier *e = RUN_SPINNING(o, NULL, NULL, slash(src), dst);
	size_t vn;
	uint8_t *v = xattr_get(jn(dst, "d1/f05.bin"), "user.ai.treeflow.test.walk", &vn, NULL);
	CHECK(v && vn == 16 && memcmp(v, "read in the walk", 16) == 0, "attribute missing");
	if (tag_enabled)
		CHECK(yellow(jn(dst, "d2/f10.bin")) && !yellow(jn(dst, "d1/f05.bin")),
		      "yellow tags: the source's own should stay, ours should go");
	status_snapshot s = snap(e);
	REQUIRE(s.errors == 0 && s.files_done == (int64_t)nf, "done %lld of %zu, errors %lld (%s)", (long long)s.files_done,
	        nf, (long long)s.errors, status_str(s.last_error));
	same_tree(src, dst);
	no_partials(dst);
	CHECK(strcmp(status_str(s.src_profile), "hdd") == 0 && strcmp(status_str(s.phase), CP_PHASE_SWEEP) == 0 &&
	          s.sweeps == 1 && s.skipped_ranges == 0,
	      "profile %s, phase \"%s\", %d sweeps, %lld skipped", status_str(s.src_profile), status_str(s.phase), s.sweeps,
	      (long long)s.skipped_ranges);
	int64_t seeks, travel;
	sim_hdd_seeks(d, &seeks, &travel);
	int64_t in_s = travel_in_order(d, src, files, nf);
	t_logf("%lld seeks; the head travels %.1f GB in disk order, %.1f GB reading S in order", (long long)seeks,
	       (double)travel / 1e9, (double)in_s / 1e9);
	/* About one crossing: a read that reaches the drive behind one issued
	 * after it (three are in flight) costs a short seek back. */
	CHECK(!(travel * 5 > in_s || travel > 12LL << 30), "travel %lld: not about one crossing of the 8 GiB disk, against S order's %lld",
	      (long long)travel, (long long)in_s);
	no_record(jn(dst, "big/one.bin"));
	no_record(jn(src, "big/one.bin"));
}

/* weak_at puts a weak stretch inside the file named show, at its byte off. */
static void weak_at(sim_hdd *d, sim_hdd_profile *p, const char *src, const char *show, int64_t off, int fails)
{
	struct stat st;
	stat(jn(src, show), &st);
	extent_vec es = {0};
	sim_hdd_extents(d, show, st.st_size, &es);
	int64_t run;
	int64_t lba = cp_locate(es.v, es.n, off, &run);
	vec_free(&es);
	sim_hdd_profile_add_weak(p, (sim_weak){.at = lba, .len = 8192, .stall = 20 * NS_S, .fails = fails});
}

/* A weak spot that reads on a later try is skipped in the sweep and picked
 * up by the gentle return; one that never reads goes through the grind,
 * which narrows it to 4 KiB; the file keeps its part, as in v5 without
 * --rescue. */
TEST(skip_ahead_and_phases)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	spec files[SPIN_FILES];
	size_t nf = spinning_tree(src, files);
	sim_hdd_profile p = spinning();
	sim_hdd *probe = sim_hdd_new(p);
	weak_at(probe, &p, src, "d1/f05.bin", 100000, 1);  /* fails once, then reads */
	weak_at(probe, &p, src, "d2/f10.bin", 150000, -1); /* never reads */
	sim_hdd *d = sim_hdd_new(p);
	copier_options o = opts(jn(base, "e.txt"));
	o.sim = sim_hdd_drive(d);
	o.stall_line = 50 * NS_MS; /* the weak spots stall 200 ms at this scale */
	copier *e = RUN_SPINNING(o, NULL, NULL, slash(src), dst);
	status_snapshot s = snap(e);
	t_logf("skipped %lld ranges (%lld bytes), returned %lld, ground %lld, bad %lld ranges (%lld bytes); phase %s; problem \"%s\"",
	       (long long)s.skipped_ranges, (long long)s.skipped_bytes, (long long)s.returned, (long long)s.ground,
	       (long long)s.bad_ranges, (long long)s.bad_bytes, status_str(s.phase), status_str(s.src_problem));
	REQUIRE(s.skipped_ranges != 0 && s.returned != 0 && strcmp(status_str(s.phase), CP_PHASE_GRIND) == 0,
	        "skip-ahead or the gentle return didn't happen");
	/* 8 KiB from byte 100,000 of the file touches three of its 4 KiB
	 * sectors. */
	REQUIRE(s.bad_ranges == 1 && s.bad_bytes == 3 * 4096 && s.files_failed == 1 && s.files_done == (int64_t)nf - 1,
	        "bad %lld ranges of %lld bytes, failed %lld, done %lld", (long long)s.bad_ranges, (long long)s.bad_bytes,
	        (long long)s.files_failed, (long long)s.files_done);
	REQUIRE(status_str(s.src_problem)[0] != 0, "a source that stalled must be in the problem state");
	REQUIRE(same_file(jn(src, "d1/f05.bin"), jn(dst, "d1/f05.bin")), "the file with the flaky spot wasn't copied whole");
	REQUIRE(!exists(jn(dst, "d2/f10.bin")), "the file with the dead spot was installed without --rescue");
	REQUIRE(partials(dst) != 0, "the dead spot's part wasn't kept");
}

typedef struct {
	copier *e;
	stoptok *stop;
} return_stopper;

static int stop_at_return(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)show, (void)off, (void)n;
	return_stopper *r = ctx;
	const char *ph = atomic_load(&r->e->sw->phase);
	if (ph != NULL && strcmp(ph, CP_PHASE_RETURN) == 0) {
		stop_cancel(r->stop);
		return qerr_set(err, ECANCELED, "context canceled");
	}
	return 0;
}

/* Stopped during the gentle return, a rerun starts at the gentle return for
 * what was skipped: the map keeps the skipped ranges. */
TEST(skipped_ranges_survive_a_stop)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	spec files[SPIN_FILES];
	spinning_tree(src, files);
	sim_hdd_profile p = spinning();
	sim_hdd *probe = sim_hdd_new(p);
	weak_at(probe, &p, src, "d1/f05.bin", 100000, 1);
	copier_options o = opts(jn(base, "e.txt"));
	sim_hdd *d = sim_hdd_new(p);
	o.sim = sim_hdd_drive(d);
	o.stall_line = 50 * NS_MS;
	copier *e = NEW_ENGINE(o, slash(src), dst);
	stoptok stop;
	stop_init(&stop);
	return_stopper r = {e, &stop};
	e->read_fault = stop_at_return;
	e->read_fault_ctx = &r;
	copier_run(e, &stop, NULL);
	errlog_close(o.errors);
	status_snapshot s = snap(e);
	REQUIRE(s.skipped_ranges != 0 && s.canceled, "skipped %lld, canceled %d", (long long)s.skipped_ranges, s.canceled);
	copier_options o2 = opts(jn(base, "e2.txt"));
	p.nweak = 0; /* the drive's own retries got it, since */
	sim_hdd *d2 = sim_hdd_new(p);
	o2.sim = sim_hdd_drive(d2);
	o2.stall_line = 50 * NS_MS;
	copier *e2 = RUN_SPINNING(o2, NULL, NULL, slash(src), dst);
	status_snapshot s2 = snap(e2);
	REQUIRE(s2.skipped_ranges == 0 && s2.returned != 0 && s2.errors == 0, "rerun: skipped %lld, returned %lld, errors %lld (%s)",
	        (long long)s2.skipped_ranges, (long long)s2.returned, (long long)s2.errors, status_str(s2.last_error));
	same_tree(src, dst);
	no_partials(dst);
}

static void hook_log(copier *e, void *ctx)
{
	write_log *l = ctx;
	e->ordered->on_write = write_log_hook;
	e->ordered->on_write_ctx = l;
}

/* hdd -> hdd: units that fit the buffer, read in disk order into it,
 * written in the layout's order; a file bigger than the buffer streams by
 * offset. */
TEST(spinning_to_spinning)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	spec files[SPIN_FILES];
	size_t nf = spinning_tree(src, files);
	copier_options o = opts(jn(base, "e.txt"));
	sim_hdd *d = sim_hdd_new(spinning());
	o.sim = sim_hdd_drive(d);
	o.dst_medium = "hdd";
	o.layout = PLAN_LAYOUT_UNIX;
	o.buffer = 3 << 20;
	write_log l;
	write_log_init(&l);
	copier *e = RUN_SPINNING(o, hook_log, &l, slash(src), dst);
	status_snapshot s = snap(e);
	REQUIRE(s.errors == 0 && s.files_done == (int64_t)nf, "done %lld of %zu, errors %lld (%s)", (long long)s.files_done,
	        nf, (long long)s.errors, status_str(s.last_error));
	same_tree(src, dst);
	no_partials(dst);
	CHECK(l.back.n == 0, "the writer went back: %s", joined(&l.back, ", "));
	strvec want = {0};
	for (size_t i = 0; i < nf; i++)
		if (files[i].size > 0)
			strvec_push(&want, files[i].path);
	qsort(want.v, want.n, sizeof want.v[0], cmp_str);
	char *gw = joined(&l.files, " "), *ww = joined(&want, " ");
	CHECK(strcmp(gw, ww) == 0, "written in the order %s", gw);
	CHECK(s.units >= 5 && s.units_in == s.units, "%lld units, %lld admitted", (long long)s.units, (long long)s.units_in);
	int64_t most = o.buffer + (int64_t)CP_SWEEP_READERS * CP_SWEEP_CHUNK;
	CHECK(s.buffer_peak <= most, "buffer peaked at %lld, budget %lld", (long long)s.buffer_peak, (long long)o.buffer);
}

/* The simulator's map is what qclone reads: a check that locate agrees with
 * it. */
TEST(locate)
{
	extent es[] = {{.logical = 0, .physical = 1000, .length = 10}, {.logical = 10, .physical = 5000, .length = 5}};
	struct {
		int64_t off, lba, run;
	} cases[] = {{0, 1000, 10}, {9, 1009, 1}, {10, 5000, 5}, {14, 5004, 1}};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		int64_t run;
		int64_t lba = cp_locate(es, 2, cases[i].off, &run);
		CHECK(lba == cases[i].lba && run == cases[i].run, "locate(%lld) = %lld, %lld; want %lld, %lld",
		      (long long)cases[i].off, (long long)lba, (long long)run, (long long)cases[i].lba, (long long)cases[i].run);
	}
	int64_t run;
	CHECK(cp_locate(es, 2, 15, &run) == -1, "past the end");
}
