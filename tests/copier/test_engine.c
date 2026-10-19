/* test_engine.c: Go's engine_test.go. */
#include "helpers.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

TEST(copies_tree_exactly)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "source");
	MAKE_TREE(src, {"big.bin", (5 << 20) + 12345, 0}, /* many chunks, odd tail */
	          {"exact.bin", 1 << 20, 0},              /* exact multiple of the chunk */
	          {"empty.txt", 0, 0},                    /* zero bytes */
	          {"sub/deeper/a.txt", 777, 0600},        /* private mode */
	          {"sub/script.sh", 4096, 0755});         /* executable */
	char *many = jn(src, "many");
	for (int i = 0; i < 200; i++) { /* many small files side by side */
		char name[64], xs[8] = {0};
		memset(xs, 'x', (size_t)(i % 5));
		snprintf(name, sizeof name, "d%c/f%s%c.dat", 'a' + i % 7, xs, 'A' + i % 26);
		spec one = {name, 1000 + i * 37, 0};
		make_tree(many, &one, 1);
	}
	char *ed = jn(src, "empty-dir");
	mkdir(ed, 0750);
	symlink("big.bin", jn(src, "link-to-big"));
	symlink("/nonexistent/target", jn(src, "dangling"));
	int64_t old = 1325473445LL * NS_S; /* 2012-01-02 03:04:05 UTC */
	set_mtime(jn(src, "sub"), old);
	set_mtime(ed, old);

	char *dst = jn(base, "dst");
	char *err_file = jn(base, "errors.txt");
	status_snapshot s = {0};
	RUN(opts(err_file), &s, src, dst);
	int n = same_tree(src, jn(dst, "source"));
	REQUIRE(s.files_done == n && s.files_failed == 0 && s.errors == 0, "done %lld of %d, failed %lld, errors %lld (%s)",
	        (long long)s.files_done, n, (long long)s.files_failed, (long long)s.errors, status_str(s.last_error));
	REQUIRE(s.bytes_done == s.bytes_total, "bytes done %lld of %lld", (long long)s.bytes_done, (long long)s.bytes_total);
	REQUIRE(!exists(err_file), "a clean run should not create the error file");
	no_partials(dst);
}

TEST(contents_and_multiple_sources)
{
	const char *base = t_tmpdir();
	MAKE_TREE(jn(base, "a"), {"one.txt", 10, 0}, {"x/two.txt", 20, 0});
	MAKE_TREE(jn(base, "b"), {"three.txt", 30, 0});
	MAKE_TREE(base, {"lone.txt", 40, 0});
	char *dst = jn(base, "dst");
	RUN(opts(jn(base, "e.txt")), NULL, slash(jn(base, "a")), jn(base, "b"), jn(base, "lone.txt"), dst);
	const char *want[] = {"one.txt", "x/two.txt", "b/three.txt", "lone.txt"};
	for (size_t i = 0; i < QC_LEN(want); i++)
		CHECK(exists(jn(dst, want[i])), "missing %s", want[i]);
	CHECK(!exists(jn(dst, "a")), "a/ (trailing slash) should copy contents, not the directory");
}

TEST(skips_unchanged_on_rerun)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"a.bin", 300000, 0}, {"b.bin", 1000, 0});
	char *dst = jn(base, "d");
	RUN(opts(jn(base, "e.txt")), NULL, slash(src), dst);
	/* Change one file's contents and size. */
	t_write_file(jn(src, "b.bin"), "changed", 7);
	status_snapshot s = {0};
	RUN(opts(jn(base, "e.txt")), &s, slash(src), dst);
	REQUIRE(s.files_skipped == 1 && s.files_done == 1, "skipped %lld, copied %lld; want 1 and 1",
	        (long long)s.files_skipped, (long long)s.files_done);
	char *got = read_all(jn(dst, "b.bin"), NULL);
	REQUIRE(strcmp(got, "changed") == 0, "b.bin = \"%s\"", got);
}

/* An unreadable region at 2 MiB, as a dying drive returns: EIO every
 * time. */
static int bad_sector_fault(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)ctx;
	if (strcmp(show, "bad-sector.bin") == 0 && off + n > 2 << 20)
		return qerr_set(err, EIO, "input/output error");
	return 0;
}

TEST(errors_go_to_the_file_not_stderr)
{
	if (geteuid() == 0)
		SKIP("root reads everything");
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"ok.txt", 100, 0}, {"locked.txt", 100, 0}, {"bad-sector.bin", 3 << 20, 0});
	chmod(jn(src, "locked.txt"), 0);
	mkfifo(jn(src, "pipe"), 0644);

	/* Capture stderr to prove nothing goes there. */
	char *cap = jn(base, "stderr.txt");
	int capfd = open(cap, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	REQUIRE(capfd >= 0);
	fflush(stderr);
	int saved = dup(2);
	dup2(capfd, 2);

	char *dst = jn(base, "d");
	char *err_file = jn(base, "errors.txt");
	copier_options o = opts(err_file);
	copier *e = NEW_ENGINE(o, slash(src), dst);
	e->read_fault = bad_sector_fault;
	copier_run(e, NULL, NULL);
	errlog_close(o.errors);
	fflush(stderr);
	dup2(saved, 2);
	close(saved);
	close(capfd);
	chmod(jn(src, "locked.txt"), 0644);

	size_t sn;
	char *serr = read_all(cap, &sn);
	REQUIRE(sn == 0, "wrote to stderr: \"%s\"", serr);
	status_snapshot s = snap(e);
	REQUIRE(s.files_done == 1 && s.files_failed == 2 && s.errors == 3, "done %lld failed %lld errors %lld; want 1, 2, 3",
	        (long long)s.files_done, (long long)s.files_failed, (long long)s.errors);
	char *log = read_all(err_file, NULL);
	const char *wants[] = {"locked.txt",           "permission denied", "bad-sector.bin", "unreadable: ",
	                       "1048576 bytes",        "kept for the next run", "named pipe", "# command: qclone",
	                       "# stopped"};
	for (size_t i = 0; i < QC_LEN(wants); i++)
		CHECK(strstr(log, wants[i]) != NULL, "error file lacks \"%s\":\n%s", wants[i], log);
	CHECK(!exists(jn(dst, "bad-sector.bin")), "a file that failed must not appear at the destination");
	CHECK(s.retries >= 2, "retries = %lld, want the bad chunk retried", (long long)s.retries);
	CHECK(s.bad_bytes == 1 << 20 && s.bad_files == 1, "bad bytes %lld in %lld files; want the last 1 MiB of one file",
	      (long long)s.bad_bytes, (long long)s.bad_files);
	/* The readable 2 MiB are kept for the next run. */
	int n = partials(dst);
	CHECK(n == 2, "%d .qclone- files kept; want the part and its map", n);
}

typedef struct {
	stoptok *stop;
	int64_t after;
} canceler;

static void *cancel_after(void *arg)
{
	canceler *c = arg;
	sleep_ns(c->after);
	stop_cancel(c->stop);
	return NULL;
}

/* Ctrl-C keeps what was copied of a file in flight, and the next run carries
 * on from there instead of reading it all again. */
TEST(cancel_keeps_progress_and_resumes)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"old/slow.bin", 24 << 20, 0});
	char *dst = jn(base, "d");
	copier_options o = opts(jn(base, "e.txt"));
	sim_device *dev = sim_device_new(sim_degraded()); /* "old/" is slow: about 0.6 MB/s per read */
	o.sim = sim_device_drive(dev);
	copier *e = NEW_ENGINE(o, slash(src), dst);
	stoptok stop;
	stop_init(&stop);
	canceler c = {&stop, 2 * NS_S};
	pthread_t t = thread_start(cancel_after, &c);
	copier_run(e, &stop, NULL);
	pthread_join(t, NULL);
	status_snapshot s = snap(e);
	REQUIRE(s.canceled && s.errors == 0, "canceled %d errors %lld (%s)", s.canceled, (long long)s.errors,
	        status_str(s.last_error));
	REQUIRE(!exists(jn(dst, "old/slow.bin")), "canceled file was installed");
	int n = partials(dst);
	REQUIRE(n == 2, "%d .qclone- files after cancel; want the part and its map", n);
	int64_t first = atomic_load(&e->read_bytes);

	copier_options o2 = opts(jn(base, "e2.txt"));
	sim_device *dev2 = sim_device_new(sim_degraded());
	o2.sim = sim_device_drive(dev2);
	copier *e2 = NEW_ENGINE(o2, slash(src), dst);
	copier_run(e2, NULL, NULL);
	status_snapshot s2 = snap(e2);
	REQUIRE(s2.files_done == 1 && s2.errors == 0, "rerun: done %lld errors %lld (%s)", (long long)s2.files_done,
	        (long long)s2.errors, status_str(s2.last_error));
	REQUIRE(s2.bytes_resumed != 0 && s2.bytes_resumed <= first, "resumed %lld bytes; the first run read %lld",
	        (long long)s2.bytes_resumed, (long long)first);
	int64_t got = atomic_load(&e2->read_bytes);
	REQUIRE(got + s2.bytes_resumed == 24 << 20, "rerun read %lld + resumed %lld, want exactly the file's %d",
	        (long long)got, (long long)s2.bytes_resumed, 24 << 20);
	same_tree(src, dst);
	no_partials(dst);
}

typedef struct {
	copier *e;
	stoptok done;
	int frames, zero;
} rate_frames;

static void *count_frames(void *arg)
{
	rate_frames *r = arg;
	while (!stop_sleep(&r->done, 50 * NS_MS)) {
		status_snapshot s = snap(r->e);
		if (s.bytes_done > 0) {
			r->frames++;
			if (!s.rate_ok || s.rate <= 0)
				r->zero++;
		}
		status_snapshot_free(&s);
	}
	return NULL;
}

/* Under the simulated degraded drive, the rate shown is positive at every
 * frame once bytes have moved, and the copy is still exact. */
TEST(rate_never_zero_on_simulated_degraded_drive)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"old/a.bin", 1 << 20, 0}, {"old/b.bin", 1 << 20, 0}, {"new/c.bin", 8 << 20, 0});
	char *dst = jn(base, "d");
	copier_options o = opts(jn(base, "e.txt"));
	sim_device *dev = sim_device_new(sim_degraded());
	o.sim = sim_device_drive(dev);
	copier *e = NEW_ENGINE(o, slash(src), dst);
	rate_frames r = {.e = e};
	stop_init(&r.done);
	pthread_t t = thread_start(count_frames, &r);
	copier_run(e, NULL, NULL);
	stop_cancel(&r.done);
	pthread_join(t, NULL);
	REQUIRE(r.frames >= 10 && r.zero == 0, "%d frames after the first byte, %d with no positive rate", r.frames, r.zero);
	same_tree(src, dst);
}

/* Two sources whose files differ only by letter case land on one file on a
 * disk that ignores case: the second is skipped and logged, and the first is
 * installed whole (they used to share a temp file and mix). */
TEST(case_collision_skips_second)
{
	const char *base = t_tmpdir();
	if (cp_case_sensitive(base))
		SKIP("temp folder is on a case-sensitive volume");
	MAKE_TREE(jn(base, "a"), {"Docs/x.bin", 3 << 20, 0});
	MAKE_TREE(jn(base, "b"), {"docs/x.bin", 1 << 20, 0});
	char *dst = jn(base, "dst");
	status_snapshot s = {0};
	RUN(opts(jn(base, "e.txt")), &s, slash(jn(base, "a")), slash(jn(base, "b")), dst);
	REQUIRE(s.files_done == 1 && s.errors == 1, "done %lld errors %lld (%s); want 1 and 1", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
	REQUIRE(same_file(jn(dst, "Docs/x.bin"), jn(base, "a/Docs/x.bin")), "destination does not hold the first source's file");
	no_partials(dst);
}

static int flaky_fault(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)ctx, (void)off, (void)n;
	if (str_has_suffix(show, "flaky.bin"))
		return qerr_set(err, EIO, "input/output error");
	return 0;
}

static void chmod_dirs(const char *root)
{
	char *cmd[] = {"/bin/chmod", "-R", "u+rwx", (char *)root, NULL};
	t_run(cmd, NULL, NULL, NULL);
}

/* A read-only source directory must not stop a rerun from retrying a file
 * that failed in it. */
TEST(rerun_retries_under_read_only_directory)
{
	if (geteuid() == 0)
		SKIP("root writes everywhere");
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"ro/flaky.bin", 1 << 20, 0}, {"ro/fine.txt", 10, 0});
	chmod(jn(src, "ro"), 0555);
	char *dst = jn(base, "d");
	copier_options o = opts(jn(base, "e1.txt"));
	copier *e = NEW_ENGINE(o, slash(src), dst);
	e->read_fault = flaky_fault;
	copier_run(e, NULL, NULL);
	errlog_close(o.errors);
	struct stat st;
	stat(jn(dst, "ro"), &st);
	if ((st.st_mode & 0777) != 0555) {
		chmod_dirs(dst);
		chmod(jn(src, "ro"), 0755);
		REQUIRE(false, "dir mode %o after the run, want the source's 0555", (unsigned)(st.st_mode & 0777));
	}
	status_snapshot s = {0};
	RUN(opts(jn(base, "e2.txt")), &s, slash(src), dst);
	bool ok = s.files_done == 1 && s.files_skipped == 1 && s.errors == 0;
	if (ok)
		same_tree(src, dst);
	chmod_dirs(dst); /* so the temporary folder can be cleaned up */
	chmod(jn(src, "ro"), 0755);
	REQUIRE(ok, "rerun: done %lld skipped %lld errors %lld (%s)", (long long)s.files_done, (long long)s.files_skipped,
	        (long long)s.errors, status_str(s.last_error));
}

static int always_eio(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)ctx, (void)show, (void)off, (void)n;
	return qerr_set(err, EIO, "input/output error");
}

/* Ctrl-C while a bad chunk is waiting to be retried is a cancel, not an
 * error. */
TEST(cancel_during_retry_is_not_an_error)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"bad.bin", 1 << 20, 0});
	char *dst = jn(base, "d");
	copier_options o = opts(jn(base, "e.txt"));
	o.retries = 50;
	copier *e = NEW_ENGINE(o, slash(src), dst);
	e->read_fault = always_eio;
	stoptok stop;
	stop_init(&stop);
	canceler c = {&stop, 600 * NS_MS};
	pthread_t t = thread_start(cancel_after, &c);
	copier_run(e, &stop, NULL);
	pthread_join(t, NULL);
	status_snapshot s = snap(e);
	REQUIRE(s.canceled && s.files_failed == 0 && s.errors == 0, "canceled %d failed %lld errors %lld (%s)", s.canceled,
	        (long long)s.files_failed, (long long)s.errors, status_str(s.last_error));
	no_partials(dst);
}

/* A symlink where the destination needs a directory is not followed. */
TEST(destination_symlink_not_followed)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"sub/f.txt", 10, 0}, {"top.txt", 10, 0});
	char *outside = jn(base, "outside");
	mkdir(outside, 0755);
	char *dst = jn(base, "d");
	mkdir(dst, 0755);
	symlink(outside, jn(dst, "sub"));
	status_snapshot s = {0};
	RUN(opts(jn(base, "e.txt")), &s, slash(src), dst);
	int n = 0;
	DIR *d = opendir(outside);
	for (struct dirent *de; d && (de = readdir(d)) != NULL;)
		n += strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0;
	if (d)
		closedir(d);
	REQUIRE(n == 0, "wrote %d entries through the symlink, outside the destination", n);
	REQUIRE(s.files_done == 1 && s.errors == 1, "done %lld errors %lld (%s)", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
}

/* A partial file left by an interrupted run is replaced, not left behind. */
TEST(reuses_leftover_partial)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	MAKE_TREE(src, {"a.bin", 500000, 0});
	char *dst = jn(base, "d");
	mkdir(dst, 0755);
	plan *p = plan_new(dst);
	copier *e = copier_new(p, opts(jn(base, "x.txt")));
	char *stale, *b;
	cp_claim_tmp(e, jn(dst, "a.bin"), &stale, &b);
	t_write_file(stale, "old partial", 11);
	chmod(stale, 0600);
	RUN(opts(jn(base, "e.txt")), NULL, slash(src), dst);
	same_tree(src, dst);
	no_partials(dst);
}
