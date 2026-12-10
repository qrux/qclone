/* test_ordered.c: Go's ordered_test.go: the ordered writer, for a spinning
 * destination. */
#include "helpers.h"

#include <dirent.h>
#include <sys/resource.h>

/* run_ordered copies to a destination treated as spinning, recording
 * writes. */
static copier *run_ordered(const char *const *args, copier_options o, fault_fn fault, void *ctx, write_log *l)
{
	o.dst_medium = "hdd";
	copier *e = new_engine(args, o);
	REQUIRE(e->ordered != NULL, "no ordered writer for a spinning destination");
	write_log_init(l);
	e->ordered->on_write = write_log_hook;
	e->ordered->on_write_ctx = l;
	e->read_fault = fault;
	e->read_fault_ctx = ctx;
	run_engine(e, &o, NULL);
	return e;
}
#define RUN_ORDERED(o, fault, ctx, l, ...) run_ordered((const char *const[]){__VA_ARGS__, NULL}, o, fault, ctx, l)

static void ordered_tree(const char *src)
{
	MAKE_TREE(src, {"B/z.bin", (3 << 20) + 1, 0}, {"B/IMG_10.jpg", 70000, 0}, {"B/IMG_2.jpg", 70000, 0},
	          {"a.txt", 1000, 0}, {"C.txt", 1000, 0}, {"B/sub/deep.bin", 200000, 0}, {"empty", 0, 0});
}

/* One writer, in the layout's order: every file written in one run from its
 * start, one after another, and nothing written before the walk has made
 * every folder. */
TEST(ordered_writer_keeps_layout_order)
{
	plan_layout layouts[] = {PLAN_LAYOUT_FINDER, PLAN_LAYOUT_UNIX};
	const char *wants[] = {
	    "a.txt C.txt B/IMG_2.jpg B/IMG_10.jpg B/z.bin B/sub/deep.bin",
	    "B/IMG_10.jpg B/IMG_2.jpg B/sub/deep.bin B/z.bin C.txt a.txt",
	};
	for (int k = 0; k < 2; k++) {
		const char *ln = plan_layout_string(layouts[k]);
		char *base = sub(ln);
		char *src = jn(base, "s"), *dst = jn(base, "d");
		ordered_tree(src);
		copier_options o = opts(jn(base, "e.txt"));
		o.layout = layouts[k];
		o.chunk = 64 << 10;
		write_log l;
		copier *e = RUN_ORDERED(o, NULL, NULL, &l, slash(src), dst);
		status_snapshot s = snap(e);
		REQUIRE(s.errors == 0 && s.files_done == 7, "%s: done %lld, errors %lld (%s)", ln, (long long)s.files_done,
		        (long long)s.errors, status_str(s.last_error));
		same_tree(src, dst);
		no_partials(dst);
		char *got = joined(&l.files, " ");
		CHECK(strcmp(got, wants[k]) == 0, "%s: written in the order %s, want %s", ln, got, wants[k]);
		CHECK(l.back.n == 0, "%s: the head went back: %s", ln, joined(&l.back, ", "));
		CHECK(l.walking == 0, "%s: %d writes before the skeleton was done", ln, l.walking);
		const char *ps[] = {"B/z.bin", "a.txt", "empty"};
		for (size_t i = 0; i < QC_LEN(ps); i++) {
			no_record(jn(dst, ps[i]));
			no_record(jn(src, ps[i]));
		}
		CHECK(s.batches >= 1, "%s: %lld batches", ln, (long long)s.batches);
		/* Where they landed is the file system's doing (APFS here); the check
		 * must at least have run on every file after the first with bytes. */
		t_logf("%s: %lld landed right after the one before, %lld apart, %lld split", ln, (long long)s.landed_adjacent,
		       (long long)s.landed_apart, (long long)s.landed_split);
		CHECK(s.landed_adjacent + s.landed_apart == 5, "%s: landing checked on %lld files, want 5", ln,
		      (long long)(s.landed_adjacent + s.landed_apart));
	}
}

/* A buffer much smaller than the files: big files stream through it, and the
 * readers never run further ahead than it allows. */
TEST(ordered_small_buffer)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"f0.bin", 3 << 20, 0}, {"f1.bin", 3 << 20, 0}, {"f2.bin", 3 << 20, 0}, {"f3.bin", 3 << 20, 0},
	          {"f4.bin", 3 << 20, 0}, {"f5.bin", 3 << 20, 0});
	copier_options o = opts(jn(base, "e.txt"));
	o.chunk = 64 << 10;
	o.buffer = 512 << 10;
	write_log l;
	copier *e = RUN_ORDERED(o, NULL, NULL, &l, slash(src), dst);
	status_snapshot s = snap(e);
	REQUIRE(s.errors == 0 && s.files_done == 6, "done %lld, errors %lld (%s)", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
	same_tree(src, dst);
	CHECK(l.back.n == 0, "the head went back: %s", joined(&l.back, ", "));
	/* Only the writer's own next few chunks may go past the budget. */
	int64_t most = o.buffer + 2 * CP_HEAD_DEPTH * (int64_t)o.chunk;
	CHECK(s.buffer_peak <= most, "buffer peaked at %lld, budget %lld", (long long)s.buffer_peak, (long long)o.buffer);
}

static int entries(const char *dir)
{
	DIR *d = opendir(dir);
	if (d == NULL)
		return 0;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0)
			n++;
	closedir(d);
	return n;
}

/* What the RAM can't hold goes through the scratch folder, which is gone
 * when the run ends. */
TEST(ordered_scratch)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d"), *sc = jn(base, "scratch");
	mkdir(sc, 0755);
	MAKE_TREE(src, {"f0.bin", 1 << 20, 0}, {"f1.bin", 1 << 20, 0}, {"f2.bin", 1 << 20, 0}, {"f3.bin", 1 << 20, 0},
	          {"f4.bin", 1 << 20, 0}, {"f5.bin", 1 << 20, 0}, {"f6.bin", 1 << 20, 0}, {"f7.bin", 1 << 20, 0});
	copier_options o = opts(jn(base, "e.txt"));
	o.chunk = 64 << 10;
	o.buffer = 128 << 10;
	o.scratch = sc;
	write_log l;
	copier *e = RUN_ORDERED(o, NULL, NULL, &l, slash(src), dst);
	status_snapshot s = snap(e);
	REQUIRE(s.errors == 0 && s.files_done == 8, "done %lld, errors %lld (%s)", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
	same_tree(src, dst);
	CHECK(atomic_load(&e->ordered->scratch_total) != 0, "nothing went through scratch");
	int n = entries(sc);
	CHECK(n == 0, "scratch left %d entries", n);
}

/* Many small files: batches of at most 1,000. */
TEST(ordered_batches)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	spec *files = xcalloc(2300, sizeof *files);
	char (*names)[32] = xcalloc(2300, 32);
	for (int i = 0; i < 2300; i++) {
		snprintf(names[i], 32, "d%d/f%04d", i / 500, i);
		files[i] = (spec){names[i], 100, 0};
	}
	make_tree(src, files, 2300);
	write_log l;
	copier *e = RUN_ORDERED(opts(jn(base, "e.txt")), NULL, NULL, &l, slash(src), dst);
	status_snapshot s = snap(e);
	REQUIRE(s.errors == 0 && s.files_done == 2300, "done %lld, errors %lld (%s)", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
	CHECK(s.batches >= 3, "%lld batches for 2,300 files", (long long)s.batches);
	CHECK(l.back.n == 0, "the head went back %zu times", l.back.n);
	same_tree(src, dst);
}

/* soft_limit sets this test's soft open-files limit (each test is its own
 * process) and returns the one before. */
static rlim_t soft_limit(rlim_t n)
{
	struct rlimit lim;
	REQUIRE(getrlimit(RLIMIT_NOFILE, &lim) == 0, "getrlimit");
	rlim_t was = lim.rlim_cur;
	lim.rlim_cur = n;
	REQUIRE(setrlimit(RLIMIT_NOFILE, &lim) == 0, "setrlimit %llu", (unsigned long long)n);
	return was;
}

static spec *many_files(char (**names)[32], int n)
{
	spec *files = xcalloc((size_t)n, sizeof *files);
	*names = xcalloc((size_t)n, 32);
	for (int i = 0; i < n; i++) {
		snprintf((*names)[i], 32, "d%d/f%04d", i / 500, i);
		files[i] = (spec){(*names)[i], 100, 0};
	}
	return files;
}

/* Many small files under a limit of 256 open files: the batches shrink to
 * fit it, with and without --verify, and nothing fails with "too many open
 * files" (a batch of 1,000 open parts did, in a shell). */
TEST(ordered_batches_low_limit)
{
	for (int k = 0; k < 2; k++) {
		const char *base = t_tmpdir();
		char *top = jn(base, k ? "verify" : "plain");
		mkdir(top, 0755);
		char *src = jn(top, "s"), *dst = jn(top, "d");
		char(*names)[32];
		spec *files = many_files(&names, 2300);
		make_tree(src, files, 2300);
		rlim_t was = soft_limit(256); /* macOS's default for a program started from a shell */
		copier_options o = opts(jn(top, "e.txt"));
		o.verify = k == 1;
		write_log l;
		copier *e = RUN_ORDERED(o, NULL, NULL, &l, slash(src), dst);
		status_snapshot s = snap(e);
		soft_limit(was);
		REQUIRE(e->ordered->batch_files < CP_BATCH_FILES, "a batch of %d files under a limit of 256",
		        e->ordered->batch_files);
		REQUIRE(s.errors == 0 && s.files_done == 2300, "verify %d: done %lld, errors %lld (%s)", k,
		        (long long)s.files_done, (long long)s.errors, status_str(s.last_error));
		same_tree(src, dst);
	}
}

/* The same files to a destination treated as an SSD: the readers' open
 * files fit the limit too. */
TEST(copy_low_limit)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	char(*names)[32];
	spec *files = many_files(&names, 2300);
	make_tree(src, files, 2300);
	rlim_t was = soft_limit(256);
	copier_options o = opts(jn(base, "e.txt"));
	o.dst_medium = "ssd";
	copier *e = run((const char *const[]){slash(src), dst, NULL}, o, NULL);
	status_snapshot s = snap(e);
	soft_limit(was);
	REQUIRE(e->ordered == NULL, "an ordered writer for an SSD destination");
	REQUIRE(s.errors == 0 && s.files_done == 2300, "done %lld, errors %lld (%s)", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
	same_tree(src, dst);
}

/* The split of the limit: the readers' half and the batches' half, the
 * batches halved again for --verify, and never below one. */
TEST(fd_split)
{
	int mo, bf;
	cp_fd_split(256, true, false, &mo, &bf);
	CHECK(mo == 96 && bf == 96, "256, ordered: %d readers, %d a batch", mo, bf);
	cp_fd_split(256, true, true, &mo, &bf);
	CHECK(mo == 96 && bf == 48, "256, ordered, verify: %d readers, %d a batch", mo, bf);
	cp_fd_split(256, false, false, &mo, &bf);
	CHECK(mo == 96 && bf == CP_BATCH_FILES, "256, unordered: %d readers, %d a batch", mo, bf);
	cp_fd_split(1 << 20, true, true, &mo, &bf);
	CHECK(mo == DISPATCH_MAX_OPEN_FILES && bf == CP_BATCH_FILES, "a big limit: %d readers, %d a batch", mo, bf);
	cp_fd_split(10, true, true, &mo, &bf);
	CHECK(mo == 1 && bf == 1, "a tiny limit: %d readers, %d a batch", mo, bf);
}

/* --verify reads each batch back before it's installed. */
TEST(ordered_verify)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	ordered_tree(src);
	copier_options o = opts(jn(base, "e.txt"));
	o.verify = true;
	write_log l;
	copier *e = RUN_ORDERED(o, NULL, NULL, &l, slash(src), dst);
	status_snapshot s = snap(e);
	REQUIRE(s.errors == 0 && s.files_done == 7, "done %lld, errors %lld (%s)", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
	same_tree(src, dst);
	no_partials(dst);
}

static int z_bad(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	if (str_has_suffix(show, "z.bin"))
		return bad_drive(ctx, show, off, n, err);
	return 0;
}

/* Unreadable sectors: without --rescue the file stays a part with its map;
 * with it, it's installed with zeros; the rest are copied either way. */
TEST(ordered_bad_sectors)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	ordered_tree(src);
	cp_ranges bad = {0};
	vec_push(&bad, ((cp_span){1 << 20, 4096}));
	write_log l;
	copier *e = RUN_ORDERED(opts(jn(base, "e.txt")), z_bad, &bad, &l, slash(src), dst);
	status_snapshot s = snap(e);
	REQUIRE(s.files_done == 6 && s.files_failed == 1 && s.bad_ranges == 1, "done %lld, failed %lld, bad ranges %lld",
	        (long long)s.files_done, (long long)s.files_failed, (long long)s.bad_ranges);
	REQUIRE(partials(dst) != 0, "the unreadable file's part wasn't kept");
	copier_options o = opts(jn(base, "e2.txt"));
	o.rescue = true;
	write_log l2;
	e = RUN_ORDERED(o, z_bad, &bad, &l2, slash(src), dst);
	status_snapshot s2 = snap(e);
	REQUIRE(s2.files_rescued == 1 && s2.files_skipped == 6, "rescued %lld, skipped %lld", (long long)s2.files_rescued,
	        (long long)s2.files_skipped);
	struct stat st;
	REQUIRE(stat(jn(dst, "B/z.bin"), &st) == 0 && st.st_size == (3 << 20) + 1, "not installed");
}

typedef struct {
	stoptok *stop;
	atomic_bool once;
	pthread_t t;
} cancel_once;

static void *do_cancel(void *arg)
{
	stop_cancel(arg);
	return NULL;
}

static int cancel_at_f2(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)n, (void)err;
	cancel_once *c = ctx;
	if (strcmp(show, "f2.bin") == 0 && off >= 1 << 20) {
		bool f = false;
		if (atomic_compare_exchange_strong(&c->once, &f, true))
			c->t = thread_start(do_cancel, c->stop); /* Go: once.Do(func() { go cancel() }) */
		sleep_ns(20 * NS_MS);
	}
	return 0;
}

/* Stopped partway, a rerun finishes the copy from what was kept. */
TEST(ordered_cancel_resumes)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"f0.bin", 4 << 20, 0}, {"f1.bin", 4 << 20, 0}, {"f2.bin", 4 << 20, 0}, {"f3.bin", 4 << 20, 0});
	copier_options o = opts(jn(base, "e.txt"));
	o.dst_medium = "hdd";
	o.chunk = 64 << 10;
	copier *e = NEW_ENGINE(o, slash(src), dst);
	stoptok stop;
	stop_init(&stop);
	cancel_once c = {.stop = &stop};
	e->read_fault = cancel_at_f2;
	e->read_fault_ctx = &c;
	run_engine(e, &o, &stop);
	if (atomic_load(&c.once))
		pthread_join(c.t, NULL);
	status_snapshot s = snap(e);
	REQUIRE(s.canceled, "not canceled");
	copier_options o2 = opts(jn(base, "e2.txt"));
	o2.dst_medium = "hdd";
	status_snapshot s2 = {0};
	RUN(o2, &s2, slash(src), dst);
	REQUIRE(s2.errors == 0, "rerun: %s", status_str(s2.last_error));
	same_tree(src, dst);
	no_partials(dst);
}
