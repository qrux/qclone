/* test_sim.c: Go's sim_test.go (10.9, 10.10): simulated disks: a spinning
 * disk's order and stalls, a degraded SSD through copy mode's lanes, an
 * unreadable sector, several roots on one disk and on two. */
#include "counts.h"

#include "ssdread/ssdread.h"

/* read_rec is one read a simulated disk served. */
typedef struct {
	char *key;
	int64_t off;
	size_t n;
	int64_t at;
	const char *disk;
} read_rec;

typedef struct {
	pthread_mutex_t mu;
	VEC(read_rec) reads;
} read_log;

static read_log *log_new(void)
{
	read_log *l = xcalloc(1, sizeof *l);
	pthread_mutex_init(&l->mu, NULL);
	return l;
}

static void log_add(read_log *l, const char *key, int64_t off, size_t n, const char *disk)
{
	read_rec r = {xstrdup(key), off, n, mono_ns(), disk};
	pthread_mutex_lock(&l->mu);
	vec_push(&l->reads, r);
	pthread_mutex_unlock(&l->mu);
}

/* rec_drive wraps a simulated disk (a sim_hdd or a sim_device), records
 * its reads, and fails or shortens some (Go's recHDD, recSSD and
 * failSSD). */
typedef struct {
	sim_drive inner;
	const char *name;
	read_log *log;
	bool (*fail)(const char *key, int64_t off, size_t n);  /* EIO */
	bool (*first_fail)(const char *key);                   /* at its first byte: "invalid argument" */
	bool (*first_short)(const char *key);                  /* at its first byte: 0 bytes, the end of the file */
	bool (*stall)(const char *key, int64_t off);           /* this read waits 700 ms first (past the stall line), once */
	atomic_bool stalled;
} rec_drive;

static devstat_info rd_info(void *ctx) { return ((rec_drive *)ctx)->inner.info(((rec_drive *)ctx)->inner.ctx); }
static int rd_stats(void *ctx, devstat_stats *out, qerr *err)
{
	rec_drive *d = ctx;
	return d->inner.stats(d->inner.ctx, out, err);
}
static void rd_extents(void *ctx, const char *key, int64_t size, extent_vec *out)
{
	rec_drive *d = ctx;
	d->inner.extents(d->inner.ctx, key, size, out);
}

static ssize_t rd_read_at(void *ctx, const char *key, int64_t size, int fd, void *buf, size_t n, int64_t off,
                          qerr *err)
{
	rec_drive *d = ctx;
	if (d->log != NULL)
		log_add(d->log, key, off, n, d->name);
	if (d->fail != NULL && d->fail(key, off, n))
		return qerr_set(err, EIO, "input/output error");
	if (off == 0 && d->first_fail != NULL && d->first_fail(key))
		return qerr_set(err, EINVAL, "invalid argument");
	if (off == 0 && d->first_short != NULL && d->first_short(key))
		return 0;
	if (d->stall != NULL && d->stall(key, off) && !atomic_exchange(&d->stalled, true))
		sleep_ns(700 * NS_MS);
	return d->inner.read_at(d->inner.ctx, key, size, fd, buf, n, off, err);
}

static sim_drive rec_wrap(rec_drive *d)
{
	return (sim_drive){.ctx = d,
	                   .info = rd_info,
	                   .stats = rd_stats,
	                   .read_at = rd_read_at,
	                   .extents = d->inner.extents ? rd_extents : NULL};
}

static int64_t size_of(const char *p)
{
	struct stat st;
	REQUIRE(stat(p, &st) == 0, "stat: %s", strerror(errno));
	return st.st_size;
}

static int by_i64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return x < y ? -1 : x > y;
}

/* spinning_disk_order (10.9): files are read in ascending device order of
 * their first byte, and the head travels no more than 1.5 sweeps. */
TEST(spinning_disk_order)
{
	char *root = P("%s/tree", temp_dir());
	spin_tree(root, 40);
	sim_hdd_profile p = fast_spinning();
	/* One piece a file: the scan reads a file whole, so a fragmented file
	 * costs a seek per extra piece, which it accepts (5.7.4); the head's
	 * travel is checked on files in one piece. */
	p.frag_every = 0;
	sim_hdd *probe = sim_hdd_new(p), *hdd = sim_hdd_new(p);
	read_log *log = log_new();
	rec_drive rd = {.inner = sim_hdd_drive(hdd), .name = "a", .log = log};
	sim_drive d = rec_wrap(&rd);
	recorder *rec = rec_new(root, NULL);
	scan_options o = opts(rec, temp_dir(), root, NULL);
	o.sim = &d;
	o.nsim = 1;
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL && r.code == 0, "exit %d\n%s", r.code, r.term);
	REQUIRE(r.s->groups.v[0]->hdd, "the simulated spinning disk wasn't read as one");
	VEC(int64_t) starts = {0};
	strvec firsts = {0};
	for (size_t i = 0; i < log->reads.n; i++) {
		read_rec *x = &log->reads.v[i];
		bool seen = false;
		for (size_t k = 0; k < firsts.n && !seen; k++)
			seen = strcmp(firsts.v[k], x->key) == 0;
		if (x->off != 0 || seen)
			continue;
		strvec_push(&firsts, x->key);
		extent_vec es = {0};
		sim_hdd_extents(probe, x->key, size_of(x->key), &es);
		REQUIRE(es.n > 0);
		vec_push(&starts, es.v[0].physical);
		vec_free(&es);
	}
	CHECK(starts.n == 40, "%zu files read, want 40", starts.n);
	int64_t *sorted = xmalloc(starts.n * sizeof *sorted + 1);
	memcpy(sorted, starts.v, starts.n * sizeof *sorted);
	qsort(sorted, starts.n, sizeof *sorted, by_i64);
	CHECK(memcmp(sorted, starts.v, starts.n * sizeof *sorted) == 0, "files not read in disk order");
	int64_t travel;
	sim_hdd_seeks(hdd, NULL, &travel);
	CHECK(travel <= p.size * 3 / 2, "the head traveled %lld, over 1.5 sweeps of %lld", (long long)travel,
	      (long long)p.size);
	run_free(&r);
	sim_hdd_free(probe);
	sim_hdd_free(hdd);
}

/* spinning_stall: a stall (a read past 500 ms) defers its file; the second
 * pass, one read at a time with ordinary patience, reads it, and it's
 * counted. Reads in flight behind the weak spot stall with it, as on a real
 * drive, so their files are deferred too. */
TEST(spinning_stall)
{
	char *root = P("%s/tree", temp_dir());
	spin_tree(root, 40);
	sim_hdd_profile p = fast_spinning();
	sim_hdd *probe = sim_hdd_new(p);
	char *stalled = P("%s/d1/f005.bin", root);
	extent_vec es = {0};
	sim_hdd_extents(probe, stalled, size_of(stalled), &es);
	REQUIRE(es.n > 0);
	sim_hdd_profile_add_weak(&p, (sim_weak){.at = es.v[0].physical, .len = 8192, .stall = 100 * NS_S, .fails = 0});
	vec_free(&es);
	sim_hdd *hdd = sim_hdd_new(p); /* 1 s at this scale */
	rec_drive rd = {.inner = sim_hdd_drive(hdd), .name = "a", .log = log_new()};
	sim_drive d = rec_wrap(&rd);
	recorder *rec = rec_new(root, NULL);
	scan_options o = opts(rec, temp_dir(), root, NULL);
	o.sim = &d;
	o.nsim = 1;
	o.duplog = P("%s/dup.jsonl", temp_dir());
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL && r.code == 0, "exit %d\n%s", r.code, r.term);
	scan_group *g = r.s->groups.v[0];
	int64_t n = atomic_load(&g->deferred);
	CHECK(n >= 1 && n <= SCAN_HDD_READERS && atomic_load(&g->stalls) >= 1,
	      "%lld deferred, %lld stalls; want the stalled file (and at most the reads behind it)", (long long)n,
	      (long long)atomic_load(&g->stalls));
	char *prob = scan_group_problem(g);
	CHECK(prob[0] != 0, "a stall didn't put the disk in the problem state");
	free(prob);
	ref_counts ft = footer_counts(o.duplog);
	CHECK(ft.inodes == 40, "%lld files counted, want 40: the deferred ones too", (long long)ft.inodes);
	vec_free(&ft.ext);
	run_free(&r);
	sim_hdd_free(probe);
	sim_hdd_free(hdd);
}

/* same_contents: two dup logs hold the same entries and the same footer
 * counts (times and roots aside). */
static bool same_contents(const char *a, const char *b)
{
	jlines la = log_lines(a), lb = log_lines(b);
	bool same = la.n == lb.n;
	for (size_t i = 0; same && i < la.n; i++) {
		const char *keys[] = {"started", "stopped", "roots"};
		for (size_t k = 0; k < QC_LEN(keys); k++) {
			json_del(la.v[i], keys[k]);
			json_del(lb.v[i], keys[k]);
		}
		if (i > 0)
			same = json_equal(la.v[i], lb.v[i]);
	}
	jlines_free(&la);
	jlines_free(&lb);
	return same;
}

typedef struct {
	int max_open, max_slow, cap;
	bool fallback;
	scan_group *g;
} degraded_seen;

static void degraded_tick(scan *s, void *ctx)
{
	degraded_seen *seen = ctx;
	scan_group *g = s->groups.v[0];
	dispatch *d = g->d;
	dispatch_stats st;
	dispatch_get_stats(d, mono_ns(), &st);
	int open = dispatch_open_files(d);
	pthread_mutex_lock(&g->h_mu);
	if (g->rd != NULL) {
		ssdread_stats rs;
		ssdread_stats_get(g->rd, &rs, 0);
		open += rs.open;
		seen->cap = rs.open_cap;
	}
	seen->fallback = seen->fallback || g->fallback;
	pthread_mutex_unlock(&g->h_mu);
	seen->max_open = QC_MAX(seen->max_open, open);
	seen->max_slow = QC_MAX(seen->max_slow, st.in_slow + st.stuck);
}

static bool first_old_read(const char *key, int64_t off) { return str_has_suffix(key, "o00.bin") && off == 0; }

/* degraded_fallback (v8 T9; Go's TestDegradedSSD, 10.9, read the whole run
 * through copy mode's lanes): the scan starts on the healthy reader; a read
 * past the stall line is trouble, and the group falls back to the cautious
 * dispatcher for the rest of the run. Its lanes run (slow reads seen); every
 * file is still read front to back (each read within 8 reads of the lowest
 * byte its file hasn't had read: no breadth-first jump to its middle); the
 * bounds hold (files open never over the healthy reader's cap, the hold never
 * over H); and the counts are those of a plain read of the same files. */
TEST(degraded_fallback)
{
	enum { FSIZE = 4 << 20, CHUNK = 256 << 10 };
	char *root = P("%s/tree", temp_dir());
	for (int i = 0; i < 12; i++) {
		char *a = P("%s/old/o%02d.bin", root, i), *b = P("%s/new/n%02d.bin", root, i);
		write_gen(a, 200 + (uint64_t)i, FSIZE + 1000 * (uint64_t)i);
		write_gen(b, 200 + (uint64_t)i, FSIZE + 1000 * (uint64_t)i); /* same bytes: copies */
		free(a);
		free(b);
	}
	char *plain = P("%s/plain.jsonl", temp_dir());
	recorder *rec = rec_new(root, NULL);
	scan_options o = opts(rec, temp_dir(), root, NULL);
	o.duplog = plain;
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL);
	run_free(&r);
	sim_device *dev = sim_device_new(sim_degraded());
	rec_drive rd = {.inner = sim_device_drive(dev), .name = "ssd", .log = log_new(), .stall = first_old_read};
	sim_drive d = rec_wrap(&rd);
	rec = rec_new(root, NULL);
	o = opts(rec, temp_dir(), root, NULL);
	o.sim = &d;
	o.nsim = 1;
	o.chunk = CHUNK;
	o.duplog = P("%s/dup.jsonl", temp_dir());
	degraded_seen seen = {0};
	scan_hooks h = {.tick = degraded_tick, .ctx = &seen};
	o.hooks = &h;
	r = run_scan(o, rec);
	REQUIRE(r.s != NULL && r.code == 0, "exit %d\n%s", r.code, r.term);
	scan_group *g = r.s->groups.v[0];
	CHECK(!g->hdd, "an SSD");
	CHECK(seen.fallback, "the stall didn't move the group to the dispatcher");
	CHECK(seen.max_slow > 0, "no read was ever slow or in the slow lane: the lanes didn't run");
	CHECK(seen.cap > 0 && seen.max_open <= seen.cap, "%d files open at once, over the cap %d", seen.max_open,
	      seen.cap);
	CHECK(atomic_load(&r.s->hold_peak) <= r.s->hold, "the hold peaked at %lld, over H = %lld",
	      (long long)atomic_load(&r.s->hold_peak), (long long)r.s->hold);
	/* front to back: each read starts within 8 reads of the lowest byte its
	 * file hadn't had read when it began (reads are logged as they start) */
	read_log *lg = rd.log;
	int jumps = 0;
	for (size_t i = 0; i < lg->reads.n; i++) {
		read_rec *x = &lg->reads.v[i];
		int64_t low = 0;
		bool moved = true;
		while (moved) {
			moved = false;
			for (size_t k = 0; k < i; k++) {
				read_rec *y = &lg->reads.v[k];
				if (strcmp(y->key, x->key) == 0 && y->off <= low && low < y->off + (int64_t)y->n) {
					low = y->off + (int64_t)y->n;
					moved = true;
				}
			}
		}
		if (x->off > low + 8 * (int64_t)CHUNK)
			jumps++;
	}
	CHECK(jumps == 0, "%d reads jumped past their file's window (breadth first?)", jumps);
	CHECK(same_contents(plain, o.duplog), "the degraded drive's counts differ from a plain read's");
	run_free(&r);
	sim_device_free(dev);
}

static bool bad_sector(const char *key, int64_t off, size_t n)
{
	return str_has_suffix(key, "bad.bin") && off <= 500000 && 500000 < off + (int64_t)n;
}

/* unreadable_sector (10.9): a sector that never reads is one error, with no
 * narrowing down. */
TEST(unreadable_sector)
{
	char *root = P("%s/tree", temp_dir());
	char *bad = P("%s/bad.bin", root), *good = P("%s/good.bin", root);
	write_gen(bad, 300, 1 << 20);
	write_gen(good, 301, 1 << 20);
	sim_device *dev = sim_device_new(sim_degraded());
	rec_drive rd = {.inner = sim_device_drive(dev), .name = "ssd", .log = log_new(), .fail = bad_sector};
	sim_drive d = rec_wrap(&rd);
	recorder *rec = rec_new(root, NULL);
	scan_options o = opts(rec, temp_dir(), root, NULL);
	o.sim = &d;
	o.nsim = 1;
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL);
	CHECK(r.code == 1 && errlog_count(r.s->errs) == 1 && atomic_load(&r.s->c.unreadable) == 1,
	      "exit %d, %lld errors, %lld unreadable; want 1, 1, 1", r.code, (long long)errlog_count(r.s->errs),
	      (long long)atomic_load(&r.s->c.unreadable));
	run_free(&r);
	sim_device_free(dev);
}

static void delay_group1(int g, void *ctx)
{
	if (g == 1)
		sleep_ns(200 * NS_MS);
}

/* several_roots (10.10): on two simulated disks they're read at the same
 * time (their reads interleave); on one, one after the other. The counts are
 * the same either way, and with one group delayed. */
TEST(several_roots)
{
	char *base = temp_dir();
	char *r1 = P("%s/one", base), *r2 = P("%s/two", base);
	spin_tree(r1, 16);
	spin_tree(r2, 16);
	struct {
		const char *name;
		bool together, delay;
	} cases[] = {{"two disks", true, false}, {"one disk", false, false}, {"two disks, one delayed", true, true}};
	strvec logs = {0};
	char *p1 = P("%s/", r1), *p2 = P("%s/", r2);
	for (size_t c = 0; c < QC_LEN(cases); c++) {
		read_log *rl = log_new();
		sim_hdd *ha = sim_hdd_new(fast_spinning()), *hb = NULL;
		rec_drive a = {.inner = sim_hdd_drive(ha), .name = "a", .log = rl};
		rec_drive b = {0};
		sim_drive drives[2];
		drives[0] = rec_wrap(&a);
		if (cases[c].together) {
			hb = sim_hdd_new(fast_spinning());
			b = (rec_drive){.inner = sim_hdd_drive(hb), .name = "b", .log = rl};
			drives[1] = rec_wrap(&b);
		} else {
			drives[1] = drives[0];
		}
		recorder *rec = rec_new(base, NULL);
		scan_options o = opts(rec, temp_dir(), r1, r2, NULL);
		o.sim = drives;
		o.nsim = 2;
		o.duplog = P("%s/dup.jsonl", temp_dir());
		scan_hooks h = {.delay = delay_group1};
		if (cases[c].delay)
			o.hooks = &h;
		run_out r = run_scan(o, rec);
		REQUIRE(r.s != NULL && r.code == 0, "%s: exit %d\n%s", cases[c].name, r.code, r.term);
		size_t want = cases[c].together ? 2 : 1;
		CHECK(r.s->groups.n == want, "%s: %zu disk groups, want %zu", cases[c].name, r.s->groups.n, want);
		/* Interleaving: a read of root 2 between the first and last of
		 * root 1. */
		int64_t first1 = 0, last1 = 0;
		bool inter = false;
		for (size_t i = 0; i < rl->reads.n; i++)
			if (str_has_prefix(rl->reads.v[i].key, p1)) {
				if (first1 == 0)
					first1 = rl->reads.v[i].at;
				last1 = rl->reads.v[i].at;
			}
		for (size_t i = 0; i < rl->reads.n; i++)
			if (str_has_prefix(rl->reads.v[i].key, p2) && rl->reads.v[i].at > first1 && rl->reads.v[i].at < last1)
				inter = true;
		if (cases[c].together && !cases[c].delay)
			CHECK(inter, "%s: the two disks weren't read at the same time", cases[c].name);
		if (!cases[c].together)
			CHECK(!inter, "%s: two roots on one disk were read at the same time", cases[c].name);
		strvec_push(&logs, o.duplog);
		run_free(&r);
		sim_hdd_free(ha);
		sim_hdd_free(hb);
	}
	for (size_t i = 1; i < logs.n; i++)
		CHECK(same_contents(logs.v[0], logs.v[i]), "the dup log differs between the arrangements");
	strvec_free(&logs);
}
