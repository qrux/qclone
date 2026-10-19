/* test_finish.c: Go's finish_test.go: every file reaches done, whatever its
 * size against the chunk sizes, and the descriptors come back (Q, on a
 * stalled real run); holes don't stall the hold. v8: the sizes are around
 * qachunk's minimum, normal (49,152), mean (about 64 KiB; FastCDC's was
 * 74,800) and maximum. */
#include "helpers.h"

/* chunk_sizes are file sizes at and around the chunker's minimum, its
 * normal and average sizes, its maximum, and a region's edge. */
static size_t chunk_sizes(size_t *out)
{
	qac_params p = qac_params_default();
	size_t at[] = {p.min, p.normal, 65536, p.max, 2 * (size_t)p.max, 32 << 20};
	size_t n = 0;
	for (size_t i = 0; i < QC_LEN(at); i++) {
		out[n++] = at[i] - 1;
		out[n++] = at[i];
		out[n++] = at[i] + 1;
	}
	size_t more[] = {0, 1, 4095, 4096, 4097, 5 * (size_t)p.max + 17};
	for (size_t i = 0; i < QC_LEN(more); i++)
		out[n++] = more[i];
	return n;
}

typedef struct {
	scan_options o;
	recorder *rec;
	run_out r;
	pthread_mutex_t mu;
	pthread_cond_t c;
	bool done;
} within;

static void *run_thread(void *arg)
{
	within *w = arg;
	run_out r = run_scan(w->o, NULL);
	pthread_mutex_lock(&w->mu);
	w->r = r;
	w->done = true;
	pthread_cond_signal(&w->c);
	pthread_mutex_unlock(&w->mu);
	return NULL;
}

/* finish_within runs a scan, failing if it doesn't end within d (a file
 * that never finishes hangs the scan). The recorder is checked here, on the
 * test's own thread. */
static run_out finish_within(scan_options o, recorder *rec, int64_t d)
{
	within *w = xcalloc(1, sizeof *w);
	w->o = o;
	pthread_mutex_init(&w->mu, NULL);
	pthread_cond_init(&w->c, NULL);
	pthread_t t = thread_start(run_thread, w);
	int64_t until = mono_ns() + d;
	pthread_mutex_lock(&w->mu);
	while (!w->done && mono_ns() < until)
		cond_wait_ns(&w->c, &w->mu, until - mono_ns());
	bool done = w->done;
	pthread_mutex_unlock(&w->mu);
	REQUIRE(done, "the scan didn't finish within %llds: a file never finished", (long long)(d / NS_S));
	pthread_join(t, NULL);
	if (rec != NULL)
		rec_check(rec);
	REQUIRE(w->r.s != NULL, "refused");
	run_out r = w->r;
	free(w);
	return r;
}

/* check_finished: every file reached done, nothing is held, nothing is
 * being read, and the descriptors are back where they were. */
static void check_finished(const char *what, scan *s, int base, int64_t files)
{
	CHECK(atomic_load(&s->c.applied) == files, "%s: %lld of %lld files done", what,
	      (long long)atomic_load(&s->c.applied), (long long)files);
	size_t n = ft_len(s->ft);
	for (size_t i = 0; i < n; i++) {
		scan_file *f = ft_get(s->ft, (uint32_t)i);
		if (atomic_load(&f->state) == ST_FOUND) {
			char *p = scan_path_of(s, f->open);
			CHECK(false, "%s: %s never finished", what, p);
			free(p);
		}
	}
	CHECK(atomic_load(&s->held) == 0, "%s: %lld bytes still held", what, (long long)atomic_load(&s->held));
	CHECK(s->active.n == 0, "%s: %zu files still being read", what, s->active.n);
	int now = open_fds();
	CHECK(now == base, "%s: %d descriptors open after the scan, %d before", what, now, base);
}

/* every_file_finishes: through the SSD reader with a small hold and window,
 * the spinning-disk reader, and the simulated spinning disk; with many more
 * files than the window holds. */
TEST(every_file_finishes)
{
	char *root = P("%s/tree", temp_dir());
	int64_t files = 0;
	size_t sizes[32];
	size_t ns = chunk_sizes(sizes);
	for (size_t i = 0; i < ns; i++) {
		int copies = sizes[i] > 1 << 20 ? 1 : 3; /* copies, so the sizes come out as duplicates too */
		for (int c = 0; c < copies; c++) {
			char *p = P("%s/s%02zu/%zu-%d.bin", root, i, sizes[i], c);
			write_gen(p, 600 + i * 3 + (uint64_t)c, sizes[i]);
			free(p);
			files++;
		}
	}
	for (int i = 0; i < 600; i++) {
		char *p = P("%s/many/%d/m%04d", root, i / 100, i);
		write_gen(p, 9000 + (uint64_t)i, 100 + (size_t)i * 37);
		free(p);
		files++;
	}
	struct {
		const char *name, *medium;
		bool sim;
		scan_mode mode;
	} cases[] = {{"ssd", "ssd", false, SCAN_FULL},
	             {"ssd, study", "ssd", false, SCAN_STUDY},
	             {"ssd, files only", "ssd", false, SCAN_FILES_ONLY},
	             {"hdd", "hdd", false, SCAN_FULL},
	             {"simulated hdd", NULL, true, SCAN_FULL}};
	for (size_t c = 0; c < QC_LEN(cases); c++) {
		int base = open_fds();
		recorder *rec = rec_new(root, NULL);
		scan_options o = opts(rec, temp_dir(), root, NULL);
		o.mode = cases[c].mode;
		o.medium_src = cases[c].medium;
		o.chunk = 1 << 20;
		scan_hooks h = {.hold = 64 << 20}; /* N = 16 files open at once */
		o.hooks = &h;
		sim_hdd *hdd = NULL;
		sim_drive d = {0};
		if (cases[c].sim) {
			hdd = sim_hdd_new(fast_spinning());
			d = sim_hdd_drive(hdd);
			o.sim = &d;
			o.nsim = 1;
		}
		run_out r = finish_within(o, rec, 120 * NS_S);
		CHECK(r.code == 0, "%s: exit %d\n%s", cases[c].name, r.code, r.term);
		int64_t want = files;
		if (cases[c].mode == SCAN_FILES_ONLY) {
			want = atomic_load(&r.s->c.applied); /* unique sizes aren't read; every other file must be done */
			size_t n = ft_len(r.s->ft);
			for (size_t i = 0; i < n; i++) {
				uint32_t st = atomic_load(&ft_get(r.s->ft, (uint32_t)i)->state);
				CHECK(st == ST_DONE || st == ST_UNIQUE, "%s: a file in state %u", cases[c].name, st);
			}
		}
		check_finished(cases[c].name, r.s, base, want);
		run_free(&r);
		sim_hdd_free(hdd);
	}
}

/* fail_ssd is a simulated SSD whose reads of some files fail, or come up
 * short (the file seems to have shrunk), at their first byte. */
typedef struct {
	sim_device *dev;
	sim_drive inner;
	bool (*fail)(const char *key);
	bool (*short_)(const char *key);
} fail_ssd;

static devstat_info fs_info(void *ctx) { return sim_device_info(((fail_ssd *)ctx)->dev); }
static int fs_stats(void *ctx, devstat_stats *out, qerr *err) { return sim_device_stats(((fail_ssd *)ctx)->dev, out, err); }

static ssize_t fs_read_at(void *ctx, const char *key, int64_t size, int fd, void *buf, size_t n, int64_t off, qerr *err)
{
	fail_ssd *d = ctx;
	if (off == 0 && d->fail(key))
		return qerr_set(err, EINVAL, "invalid argument");
	if (off == 0 && d->short_(key))
		return 0;
	return sim_device_read_at(d->dev, key, size, fd, buf, n, off, err);
}

static sim_drive fail_drive(fail_ssd *d)
{
	d->dev = sim_device_new(sim_degraded());
	return (sim_drive){.ctx = d, .info = fs_info, .stats = fs_stats, .read_at = fs_read_at};
}

static bool fail_13(const char *k) { return str_has_suffix(k, "big1.bin") || str_has_suffix(k, "big3.bin"); }
static bool short_5(const char *k) { return str_has_suffix(k, "big5.bin"); }

/* hole_doesnt_stall: a read that never delivers its bytes (it failed, or
 * came up short) leaves a hole before the rest of its file. The file must
 * still finish (as unreadable, or changed), give back what it held and its
 * descriptor, and not stall the others behind a full hold. */
TEST(hole_doesnt_stall)
{
	char *root = P("%s/tree", temp_dir());
	for (int i = 0; i < 6; i++) {
		char *p = P("%s/big%d.bin", root, i);
		write_gen(p, 700 + (uint64_t)i, 40 << 20); /* two regions */
		free(p);
	}
	for (int i = 0; i < 300; i++) {
		char *p = P("%s/small/s%03d", root, i);
		write_gen(p, 800 + (uint64_t)i, 70000);
		free(p);
	}
	int base = open_fds();
	fail_ssd fs = {.fail = fail_13, .short_ = short_5};
	sim_drive d = fail_drive(&fs);
	recorder *rec = rec_new(root, NULL);
	scan_options o = opts(rec, temp_dir(), root, NULL);
	o.sim = &d;
	o.nsim = 1;
	/* 64 KiB reads in a 64 MiB hold: with 256 files open their near reads
	 * reserve all of it, so a read far from its file's cursor never goes:
	 * the state of Q's run, where 1,024 files reserved 1 GiB of 4. */
	o.chunk = 64 << 10;
	scan_hooks h = {.hold = 64 << 20};
	o.hooks = &h;
	run_out r = finish_within(o, rec, 120 * NS_S);
	CHECK(r.code == 1 && atomic_load(&r.s->c.unreadable) == 2 && atomic_load(&r.s->c.changed) == 1,
	      "exit %d, %lld unreadable, %lld changed; want 1, 2, 1\n%s", r.code, (long long)atomic_load(&r.s->c.unreadable),
	      (long long)atomic_load(&r.s->c.changed), r.term);
	check_finished("holes", r.s, base, 303); /* 300 small and 3 big; 3 big ones failed */
	run_free(&r);
	sim_device_free(fs.dev);
}

static bool fail_024(const char *k)
{
	return str_has_suffix(k, "0.bin") || str_has_suffix(k, "2.bin") || str_has_suffix(k, "4.bin");
}
static bool short_68(const char *k) { return str_has_suffix(k, "6.bin") || str_has_suffix(k, "8.bin"); }

/* many_holes_dont_stall: many files stuck behind holes at once, as on Q's
 * run: the window full of them, their near reads reserving all of the hold.
 * Scaled down: 256 KiB regions, 1 MiB files, an 8 MiB hold, 64 KiB reads
 * (N = 32). */
TEST(many_holes_dont_stall)
{
	char *root = P("%s/tree", temp_dir());
	for (int i = 0; i < 80; i++) {
		char *p = P("%s/f%02d.bin", root, i);
		write_gen(p, 900 + (uint64_t)i, 1 << 20);
		free(p);
	}
	int base = open_fds();
	fail_ssd fs = {.fail = fail_024, .short_ = short_68};
	sim_drive d = fail_drive(&fs);
	recorder *rec = rec_new(root, NULL);
	scan_options o = opts(rec, temp_dir(), root, NULL);
	o.sim = &d;
	o.nsim = 1;
	o.chunk = 64 << 10;
	scan_hooks h = {.hold = 8 << 20, .region_size = 256 << 10};
	o.hooks = &h;
	run_out r = finish_within(o, rec, 120 * NS_S);
	CHECK(r.code == 1 && atomic_load(&r.s->c.unreadable) == 24 && atomic_load(&r.s->c.changed) == 16,
	      "exit %d, %lld unreadable, %lld changed; want 1, 24, 16\n%s", r.code,
	      (long long)atomic_load(&r.s->c.unreadable), (long long)atomic_load(&r.s->c.changed), r.term);
	check_finished("many holes", r.s, base, 40);
	run_free(&r);
	sim_device_free(fs.dev);
}

/* tight_hold_no_holes: the same tight hold with no holes at all: every file
 * finishes. */
TEST(tight_hold_no_holes)
{
	char *root = P("%s/tree", temp_dir());
	int64_t files = 0;
	for (int i = 0; i < 200; i++) {
		char *p = P("%s/f%03d.bin", root, i);
		write_gen(p, 1100 + (uint64_t)i, (1 << 20) + (size_t)i * 4099);
		free(p);
		files++;
	}
	int base = open_fds();
	sim_device *dev = sim_device_new(sim_degraded());
	sim_drive d = sim_device_drive(dev);
	recorder *rec = rec_new(root, NULL);
	scan_options o = opts(rec, temp_dir(), root, NULL);
	o.sim = &d;
	o.nsim = 1;
	o.chunk = 64 << 10;
	scan_hooks h = {.hold = 8 << 20, .region_size = 256 << 10};
	o.hooks = &h;
	run_out r = finish_within(o, rec, 120 * NS_S);
	CHECK(r.code == 0, "exit %d\n%s", r.code, r.term);
	check_finished("tight hold", r.s, base, files);
	CHECK(atomic_load(&r.s->hold_peak) <= r.s->hold, "the hold peaked at %lld, over its %lld",
	      (long long)atomic_load(&r.s->hold_peak), (long long)r.s->hold);
	run_free(&r);
	sim_device_free(dev);
}
