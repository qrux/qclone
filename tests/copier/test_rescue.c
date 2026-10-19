/* test_rescue.c: Go's rescue_test.go. */
#include "helpers.h"

#include <unistd.h>

static bool ranges_eq(const cp_ranges *r, const cp_span *want, size_t n)
{
	if (r->n != n)
		return false;
	for (size_t i = 0; i < n; i++)
		if (r->v[i].off != want[i].off || r->v[i].len != want[i].len)
			return false;
	return true;
}

static char *ranges_str(const cp_ranges *r)
{
	sbuf b = {0};
	sb_add(&b, "[");
	for (size_t i = 0; i < r->n; i++)
		sb_printf(&b, "%s{%lld %lld}", i ? " " : "", (long long)r->v[i].off, (long long)r->v[i].len);
	sb_add(&b, "]");
	return sb_take(&b);
}

TEST(ranges)
{
	cp_ranges r = {0};
	cp_ranges_add(&r, 100, 50);  /* [100,150) */
	cp_ranges_add(&r, 0, 10);    /* [0,10) */
	cp_ranges_add(&r, 150, 10);  /* touches: [100,160) */
	cp_ranges_add(&r, 5, 100);   /* bridges: [0,160) */
	cp_ranges_add(&r, 300, 0);   /* empty: ignored */
	cp_ranges_add(&r, 200, 100); /* [200,300) */
	cp_span want[] = {{0, 160}, {200, 100}};
	REQUIRE(ranges_eq(&r, want, 2), "ranges = %s", ranges_str(&r));
	REQUIRE(cp_ranges_total(&r) == 260 && cp_ranges_last(&r) == 300, "total %lld last %lld",
	        (long long)cp_ranges_total(&r), (long long)cp_ranges_last(&r));
	cp_ranges g = cp_ranges_gaps(&r, 400);
	cp_span wg[] = {{160, 40}, {300, 100}};
	REQUIRE(ranges_eq(&g, wg, 2), "gaps = %s", ranges_str(&g));
	cp_ranges none = {0};
	cp_ranges g2 = cp_ranges_gaps(&none, 10);
	cp_span wg2[] = {{0, 10}};
	REQUIRE(ranges_eq(&g2, wg2, 1), "gaps of nothing = %s", ranges_str(&g2));
	cp_ranges pairs = {0}, out;
	vec_push(&pairs, ((cp_span){0, 10}));
	vec_push(&pairs, ((cp_span){5, 20}));
	REQUIRE(!cp_ranges_from_pairs(&pairs, 20, &out), "a range past the end must be refused");
}

TEST(bad_sectors_mapped_then_rescued_then_patched)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"disk.img", 6 << 20, 0});
	char *dst = jn(base, "d");
	cp_ranges bad = {0};
	vec_push(&bad, ((cp_span){(2 << 20) + 8192, 4096}));
	vec_push(&bad, ((cp_span){5 << 20, 16384}));
	char *s_ = slash(src);
	char *srcimg = jn(src, "disk.img"), *dstimg = jn(dst, "disk.img");
	size_t on;
	char *orig = read_all(srcimg, &on);

	/* 1. Without --rescue: exact ranges found, file not installed, progress
	 * kept. */
	char *err1 = jn(base, "e1.txt");
	copier *e = RUN_WITH(opts(err1), bad_drive, &bad, s_, dst);
	status_snapshot s = snap(e);
	REQUIRE(s.bad_ranges == 2 && s.bad_bytes == 20480 && s.files_failed == 1 && s.files_done == 0,
	        "run 1: bad %lld ranges %lld bytes, failed %lld, done %lld", (long long)s.bad_ranges,
	        (long long)s.bad_bytes, (long long)s.files_failed, (long long)s.files_done);
	REQUIRE(!exists(dstimg), "run 1 installed a file with unreadable ranges");
	char *log1 = read_all(err1, NULL);
	const char *wants[] = {"4096 bytes at 2105344", "16384 bytes at 5242880", "(2 ranges, 20480 bytes)", "add --rescue"};
	for (size_t i = 0; i < QC_LEN(wants); i++)
		CHECK(strstr(log1, wants[i]) != NULL, "run 1 error file lacks \"%s\":\n%s", wants[i], log1);
	char *b = cp_tmp_base(e, dstimg);
	char *mp = cp_map_path(b);
	cp_map_file m;
	qerr err = {0};
	REQUIRE(cp_load_map(mp, &m, &err) == 0, "run 1 left no map: %s", err.msg);
	cp_ranges got;
	cp_ranges_from_pairs(&m.bad, 6 << 20, &got);
	REQUIRE(ranges_eq(&got, bad.v, bad.n), "map's bad ranges %s, want %s", ranges_str(&got), ranges_str(&bad));
	status_snapshot_free(&s);
	engine_free(e);

	/* 2. --rescue, drive no better: only the holes are read again, the file
	 * is installed with zeros exactly there, and a marker remembers them. */
	copier_options o2 = opts(jn(base, "e2.txt"));
	o2.rescue = true;
	e = RUN_WITH(o2, bad_drive, &bad, s_, dst);
	s = snap(e);
	REQUIRE(s.files_rescued == 1 && s.files_done == 1 && s.bad_bytes == 20480 && s.bytes_resumed == (6 << 20) - 20480,
	        "run 2: rescued %lld done %lld bad %lld resumed %lld", (long long)s.files_rescued, (long long)s.files_done,
	        (long long)s.bad_bytes, (long long)s.bytes_resumed);
	REQUIRE(atomic_load(&e->read_bytes) == 0,
	        "run 2 read %lld bytes; only the bad ranges should have been tried, and they fail",
	        (long long)atomic_load(&e->read_bytes));
	size_t gn;
	char *gotb = read_all(dstimg, &gn);
	char *want = xmalloc(on);
	memcpy(want, orig, on);
	for (size_t i = 0; i < bad.n; i++)
		memset(want + bad.v[i].off, 0, (size_t)bad.v[i].len);
	REQUIRE(gn == on && memcmp(gotb, want, on) == 0,
	        "run 2: installed file is not the source with zeros in exactly the bad ranges");
	REQUIRE(mtime_of(dstimg) == TREE_MTIME, "run 2: mtime %lld", (long long)mtime_of(dstimg));
	char *mk = cp_marker_path(b);
	REQUIRE(exists(mk), "run 2 left no .bad marker");
	REQUIRE(!exists(mp), "run 2 left the .map behind after installing");
	status_snapshot_free(&s);
	engine_free(e);

	/* 3. The drive reads the sectors now: the marker makes qclone re-read
	 * just those ranges, even though size and time match, and the file is
	 * whole. */
	e = RUN_WITH(opts(jn(base, "e3.txt")), NULL, NULL, s_, dst);
	s = snap(e);
	REQUIRE(s.files_done == 1 && s.files_skipped == 0 && s.errors == 0, "run 3: done %lld skipped %lld errors %lld (%s)",
	        (long long)s.files_done, (long long)s.files_skipped, (long long)s.errors, status_str(s.last_error));
	REQUIRE(atomic_load(&e->read_bytes) == 20480, "run 3 read %lld bytes, want just the 20480 that were missing",
	        (long long)atomic_load(&e->read_bytes));
	same_tree(src, dst);
	no_partials(dst);
	status_snapshot_free(&s);
	engine_free(e);

	/* 4. And now it's simply unchanged. */
	e = RUN_WITH(opts(jn(base, "e4.txt")), NULL, NULL, s_, dst);
	s = snap(e);
	REQUIRE(s.files_skipped == 1 && s.files_done == 0, "run 4: skipped %lld done %lld", (long long)s.files_skipped,
	        (long long)s.files_done);
	status_snapshot_free(&s);
	engine_free(e);
}

typedef struct {
	_Atomic int reads;
	cp_ranges bad;
} counting;

static int count_reads(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	counting *c = ctx;
	atomic_fetch_add(&c->reads, 1);
	return bad_drive(&c->bad, show, off, n, err);
}

/* A bad sector in a big chunk costs a handful of reads, not one per
 * sector. */
TEST(bisection_is_cheap)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"f.bin", 1 << 20, 0});
	counting c = {0};
	vec_push(&c.bad, ((cp_span){(777 * 1024) & ~4095, 4096}));
	copier_options o = opts(jn(base, "e.txt"));
	o.chunk = 1 << 20;
	o.rescue = true;
	RUN_WITH(o, count_reads, &c, slash(src), jn(base, "d"));
	/* 3 tries of the whole chunk, then about two reads per level of
	 * halving. */
	int reads = atomic_load(&c.reads);
	REQUIRE(reads <= 3 + 2 * 8, "%d reads to find one bad sector in 1 MiB", reads);
}

/* A part and map left by a run that was killed outright are picked up. */
TEST(resumes_from_leftover_map)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"f.bin", 3 << 20, 0});
	char *src_file = jn(src, "f.bin");
	int64_t mt = mtime_of(src_file);
	size_t on;
	char *orig = read_all(src_file, &on);
	char *dst = jn(base, "d");
	mkdir(dst, 0755);
	plan *p0 = plan_new(dst);
	copier *e0 = copier_new(p0, opts(jn(base, "x.txt")));
	char *dstf = jn(dst, "f.bin");
	char *b = cp_tmp_base(e0, dstf);
	copier_free(e0);
	char *part = cp_part_path(b), *mp = cp_map_path(b);

	for (int round = 0; round < 2; round++) {
		/* leave: the first MiB, as if copied before the kill. The second time
		 * the map was made for an older version of the source, and is not
		 * trusted. */
		int64_t mtime = round == 0 ? mt : mt - 1;
		t_write_file(part, orig, 1 << 20);
		chmod(part, 0600);
		cp_map_file m = {.v = 1, .name = "f.bin", .name_len = 5, .size = 3 << 20, .mtime = mtime};
		vec_push(&m.done, ((cp_span){0, 1 << 20}));
		REQUIRE(cp_save_map(mp, &m, NULL) == 0);
		vec_free(&m.done);
		copier *e = RUN_WITH(opts(jn(base, round == 0 ? "e1.txt" : "e2.txt")), NULL, NULL, slash(src), dst);
		int64_t want = round == 0 ? 2 << 20 : 3 << 20;
		REQUIRE(atomic_load(&e->read_bytes) == want, "read %lld bytes, want %lld", (long long)atomic_load(&e->read_bytes),
		        (long long)want);
		same_tree(src, dst);
		no_partials(dst);
		engine_free(e);
		unlink(dstf);
	}
}

TEST(describe_limits)
{
	cp_ranges r = {0};
	for (int64_t i = 0; i < 40; i++)
		cp_ranges_add(&r, i * 8192, 4096);
	char *d = cp_ranges_describe(&r, 32);
	int count = 0;
	for (const char *p = d; (p = strstr(p, " bytes at ")) != NULL; p++)
		count++;
	REQUIRE(strstr(d, "and 8 more") != NULL && count == 32, "describe = \"%s\"", d);
}

/* While a big file is copying, its map is rewritten every couple of seconds,
 * and every range it claims really is in the part: what a killed run
 * leaves. */
typedef struct {
	copier *e;
	stoptok *stop;
} bg_run;

static void *bg_main(void *arg)
{
	bg_run *r = arg;
	copier_run(r->e, r->stop, NULL);
	return NULL;
}

TEST(map_flushed_while_running)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"old/big.bin", 32 << 20, 0});
	size_t on;
	char *orig = read_all(jn(src, "old/big.bin"), &on);
	char *dst = jn(base, "d");
	copier_options o = opts(jn(base, "e.txt"));
	sim_device *dev = sim_device_new(sim_degraded());
	o.sim = sim_device_drive(dev);
	copier *e = NEW_ENGINE(o, slash(src), dst);
	stoptok stop;
	stop_init(&stop);
	bg_run r = {e, &stop};
	pthread_t t = thread_start(bg_main, &r);
	char *b = cp_tmp_base(e, jn(dst, "old/big.bin"));
	char *mp = cp_map_path(b), *part = cp_part_path(b);
	cp_map_file m;
	bool have = false;
	for (int64_t deadline = mono_ns() + 8 * NS_S; mono_ns() < deadline; sleep_ns(200 * NS_MS)) {
		if (cp_load_map(mp, &m, NULL) == 0) {
			if (m.done.n > 0) {
				have = true;
				break;
			}
			cp_map_file_free(&m);
		}
	}
	if (!have) {
		stop_cancel(&stop);
		pthread_join(t, NULL);
		REQUIRE(false, "no map written while the copy ran");
	}
	size_t pn;
	char *pb = read_all(part, &pn);
	cp_ranges done;
	REQUIRE(cp_ranges_from_pairs(&m.done, 32 << 20, &done), "map has bad ranges");
	for (size_t i = 0; i < done.n; i++) {
		cp_span s = done.v[i];
		REQUIRE((size_t)cp_span_end(s) <= pn && memcmp(pb + s.off, orig + s.off, (size_t)s.len) == 0,
		        "map claims [%lld,%lld) but the part doesn't hold it", (long long)s.off, (long long)cp_span_end(s));
	}
	stop_cancel(&stop);
	pthread_join(t, NULL);
	engine_free(e);
	sim_device_free(dev);
}
