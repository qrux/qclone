/* test_ssdread.c: the v8 healthy-SSD reader on real temporary files: bytes
 * arrive in order and whole (T2's tails), bounds hold over many files (T1's
 * shape, scaled down), a starved pool neither stalls nor deadlocks (T6), a
 * forced open-file cap shows as the shortfall's reason (T7), a read that
 * never completes gets a stall record naming it (T8), and failures, drops
 * and stops each end their files the right way. */
#include "t.h"

#include "blake3.h"
#include "ssdread/ssdread.h"

#include <fcntl.h>
#include <unistd.h>

typedef struct {
	char path[512];
	uint64_t size;
	uint64_t expect; /* next offset the consumer should see */
	blake3_hasher h;
	atomic_int in_consume;
	ssr_end end;
	bool finished, order_ok;
	uint8_t want[32], got[32];
} tfile;

typedef struct {
	tfile *files;
	int n;
	atomic_int consumers, max_consumers, finished;
	atomic_int stalls, troubles;
	char stall_text[2048];
	pthread_mutex_t m;
	/* faults */
	int fail_read_file, short_read_file, drop_file, fail_open_file, block_file;
	atomic_bool release_block;
	int64_t read_delay_ns, consume_delay_ns;
} tctx;

static void fill_file(tfile *f, const char *dir, int i, uint64_t size)
{
	snprintf(f->path, sizeof f->path, "%s/f%04d", dir, i);
	uint8_t *d = xmalloc(size ? size : 1);
	uint64_t x = (uint64_t)i * 0x9E3779B97F4A7C15ULL + 7;
	for (uint64_t k = 0; k < size; k++) {
		x ^= x << 13;
		x ^= x >> 7;
		x ^= x << 17;
		d[k] = (uint8_t)x;
	}
	t_write_file(f->path, d, size);
	blake3_hasher h;
	blake3_hasher_init(&h);
	blake3_hasher_update(&h, d, size);
	blake3_hasher_finalize(&h, f->want, 32);
	free(d);
	f->size = size;
	f->order_ok = true;
	blake3_hasher_init(&f->h);
}

static int idx(tctx *c, void *file) { return (int)((tfile *)file - c->files); }

static int cb_open(void *ctx, void *file, qerr *err)
{
	tctx *c = ctx;
	if (idx(c, file) == c->fail_open_file)
		return qerr_set(err, EACCES, "open: denied");
	int fd = open(((tfile *)file)->path, O_RDONLY);
	if (fd < 0)
		qerr_sys(err, errno, "open", ((tfile *)file)->path);
	return fd;
}

static ssize_t cb_read(void *ctx, void *file, int fd, void *buf, size_t n, uint64_t off, qerr *err)
{
	tctx *c = ctx;
	int i = idx(c, file);
	if (c->read_delay_ns)
		sleep_ns(c->read_delay_ns);
	if (i == c->fail_read_file && off > 0)
		return qerr_set(err, EIO, "read: Input/output error");
	if (i == c->block_file && off == 0)
		while (!atomic_load(&c->release_block))
			sleep_ns(5 * NS_MS);
	ssize_t got = pread_full(fd, buf, n, (off_t)off);
	if (i == c->short_read_file && got > 0 && off + (uint64_t)got == ((tfile *)file)->size)
		got--;
	return got;
}

static bool cb_consume(void *ctx, void *file, const uint8_t *b, size_t n, uint64_t off)
{
	tctx *c = ctx;
	tfile *f = file;
	if (atomic_fetch_add(&f->in_consume, 1) != 0)
		f->order_ok = false; /* two workers on one file */
	int now = atomic_fetch_add(&c->consumers, 1) + 1;
	int m = atomic_load(&c->max_consumers);
	while (now > m && !atomic_compare_exchange_weak(&c->max_consumers, &m, now)) {
	}
	if (off != f->expect)
		f->order_ok = false;
	f->expect = off + n;
	blake3_hasher_update(&f->h, b, n);
	if (c->consume_delay_ns)
		sleep_ns(c->consume_delay_ns);
	atomic_fetch_sub(&c->consumers, 1);
	atomic_fetch_sub(&f->in_consume, 1);
	return idx(c, file) != c->drop_file || off == 0 ? true : false;
}

static void cb_finish(void *ctx, void *file, ssr_end how, const qerr *err)
{
	tctx *c = ctx;
	tfile *f = file;
	(void)err;
	f->end = how;
	f->finished = true;
	blake3_hasher_finalize(&f->h, f->got, 32);
	atomic_fetch_add(&c->finished, 1);
}

static void cb_stall(void *ctx, void *file, const char *name, const char *details)
{
	tctx *c = ctx;
	(void)file;
	pthread_mutex_lock(&c->m);
	snprintf(c->stall_text, sizeof c->stall_text, "stall: %s: %s", name ? name : "?", details);
	pthread_mutex_unlock(&c->m);
	atomic_fetch_add(&c->stalls, 1);
}

static char *cb_describe(void *ctx, void *file)
{
	(void)ctx;
	return xstrdup(((tfile *)file)->path);
}

static void cb_trouble(void *ctx, const char *why)
{
	(void)why;
	atomic_fetch_add(&((tctx *)ctx)->troubles, 1);
}

static tctx *make(int n, const uint64_t *sizes)
{
	tctx *c = xcalloc(1, sizeof *c);
	c->files = xcalloc((size_t)n, sizeof(tfile));
	c->n = n;
	c->fail_read_file = c->short_read_file = c->drop_file = c->fail_open_file = c->block_file = -1;
	pthread_mutex_init(&c->m, NULL);
	for (int i = 0; i < n; i++)
		fill_file(&c->files[i], t_tmpdir(), i, sizes[i]);
	return c;
}

static ssdread_opts opts_for(tctx *c)
{
	ssdread_opts o = {0};
	o.ctx = c;
	o.open = cb_open;
	o.read = cb_read;
	o.consume = cb_consume;
	o.finish = cb_finish;
	o.stall = cb_stall;
	o.describe = cb_describe;
	o.trouble = cb_trouble;
	o.read_size = 16384;
	o.workers = 4;
	o.target = 16;
	o.max_target = 32;
	o.slow_ns = 10 * NS_S;
	return o;
}

static ssdread *run_all(tctx *c, ssdread_opts o, ssdread_stats *end)
{
	ssdread *r = ssdread_new(&o);
	for (int i = 0; i < c->n; i++)
		ssdread_push(r, &c->files[i], c->files[i].size);
	ssdread_close_queue(r);
	ssdread_wait(r);
	ssdread_stats_get(r, end, 0);
	return r;
}

static void check_all_done(tctx *c)
{
	for (int i = 0; i < c->n; i++) {
		tfile *f = &c->files[i];
		CHECK(f->finished, "file %d not finished", i);
		CHECK(f->end == SSR_DONE, "file %d ended %d", i, f->end);
		CHECK(f->order_ok, "file %d: bytes out of order or two workers at once", i);
		CHECK(f->expect == f->size, "file %d: %llu of %llu bytes", i, (unsigned long long)f->expect,
		      (unsigned long long)f->size);
		CHECK(memcmp(f->want, f->got, 32) == 0, "file %d: bytes differ", i);
	}
}

TEST(tails_arrive_whole_and_in_order)
{
	const uint64_t C = 16384;
	uint64_t sizes[] = {0, 1, C - 1, C, C + 1, 10 * C + 7, 3 * C, 2};
	tctx *c = make((int)QC_LEN(sizes), sizes);
	ssdread_stats s;
	ssdread *r = run_all(c, opts_for(c), &s);
	check_all_done(c);
	CHECK_INT(s.files_done, QC_LEN(sizes));
	CHECK_INT(s.stalls, 0);
	CHECK_INT(s.pool_free, s.pool);
	CHECK_INT(s.open, 0);
	ssdread_free(r);
}

TEST(many_files_stay_within_bounds)
{
	enum { N = 300 };
	uint64_t sizes[N];
	for (int i = 0; i < N; i++)
		sizes[i] = 300000 + (uint64_t)i * 37; /* not multiples of the read size */
	tctx *c = make(N, sizes);
	ssdread_opts o = opts_for(c);
	o.open_cap = 12;
	ssdread_stats s;
	ssdread *r = run_all(c, o, &s);
	check_all_done(c);
	CHECK_INT(s.stalls, 0);
	CHECK(s.open_peak <= 12, "open peak %d over the cap", s.open_peak);
	CHECK(s.open_peak >= 4, "open peak %d: the workers weren't fed", s.open_peak);
	CHECK_INT(s.pool, 12 * 8 + 4);
	CHECK_INT(s.pool_free, s.pool);
	CHECK(atomic_load(&c->max_consumers) <= 4, "more consumers than workers");
	ssdread_free(r);
}

TEST(default_cap_follows_workers_and_target)
{
	uint64_t sizes[] = {5};
	tctx *c = make(1, sizes);
	ssdread_opts o = opts_for(c);
	o.workers = 8;
	o.max_target = 24;
	ssdread_stats s;
	ssdread *r = run_all(c, o, &s);
	CHECK_INT(s.open_cap, 32); /* max(4 x 8, 24) */
	ssdread_free(r);
	o.max_target = 300;
	r = ssdread_new(&o);
	ssdread_close_queue(r);
	ssdread_wait(r);
	ssdread_stats_get(r, &s, 0);
	CHECK_INT(s.open_cap, 256); /* never above 256 */
	ssdread_free(r);
}

TEST(starved_pool_no_stall_no_deadlock)
{
	enum { N = 40 };
	uint64_t sizes[N];
	for (int i = 0; i < N; i++)
		sizes[i] = 100000 + (uint64_t)i * 1001;
	for (int pool = 1; pool <= 3; pool++) {
		tctx *c = make(N, sizes);
		ssdread_opts o = opts_for(c);
		o.pool = pool;
		ssdread_stats s;
		int64_t t0 = mono_ns();
		ssdread *r = run_all(c, o, &s);
		check_all_done(c);
		CHECK_INT(s.stalls, 0);
		CHECK(s.open_peak <= pool, "pool %d: %d files open, each needs a reserved buffer", pool,
		      s.open_peak);
		CHECK(mono_ns() - t0 < 20 * NS_S, "pool %d took too long", pool);
		ssdread_free(r);
	}
}

TEST(forced_cap_shows_as_the_shortfall)
{
	enum { N = 30 };
	uint64_t sizes[N];
	for (int i = 0; i < N; i++)
		sizes[i] = 2000000;
	tctx *c = make(N, sizes);
	c->read_delay_ns = 2 * NS_MS;
	ssdread_opts o = opts_for(c);
	o.open_cap = 2;
	o.target = 24;
	o.max_target = 24;
	ssdread *r = ssdread_new(&o);
	for (int i = 0; i < N; i++)
		ssdread_push(r, &c->files[i], c->files[i].size);
	ssdread_close_queue(r);
	int seen_cap = 0, samples = 0;
	for (int k = 0; k < 40; k++) {
		sleep_ns(10 * NS_MS);
		ssdread_stats s;
		ssdread_stats_get(r, &s, 0);
		samples++;
		if (s.shortfall == SSR_SHORT_CAP)
			seen_cap++;
		CHECK(s.actual <= 16, "%d in flight with 2 files of 8", s.actual);
	}
	ssr_short why = SSR_SHORT_NONE;
	CHECK(ssdread_take_shortfall(r, &why), "a shortfall was flagged");
	CHECK_STR(ssdread_short_name(why), "open-file cap");
	CHECK(seen_cap > samples / 2, "open-file cap seen %d of %d times", seen_cap, samples);
	ssdread_wait(r);
	check_all_done(c);
	ssdread_free(r);
}

TEST(injected_stall_is_recorded)
{
	uint64_t sizes[] = {50000, 50000, 50000};
	tctx *c = make(3, sizes);
	c->block_file = 1;
	ssdread_opts o = opts_for(c); /* the default stall time: 5 s */
	ssdread *r = ssdread_new(&o);
	for (int i = 0; i < 3; i++)
		ssdread_push(r, &c->files[i], c->files[i].size);
	ssdread_close_queue(r);
	int64_t t0 = mono_ns();
	while (atomic_load(&c->stalls) == 0 && mono_ns() - t0 < 8 * NS_S)
		sleep_ns(20 * NS_MS);
	int64_t took = mono_ns() - t0;
	CHECK_INT(atomic_load(&c->stalls), 1);
	CHECK(took < (int64_t)(5.6 * NS_S), "stall record after %.2fs", (double)took / 1e9);
	ssdread_stats s;
	ssdread_stats_get(r, &s, 0);
	CHECK_INT(s.stalls, 1);
	CHECK_INT(s.stalled_now, 1);
	pthread_mutex_lock(&c->m);
	CHECK(strstr(c->stall_text, c->files[1].path) != NULL, "names the file: %s", c->stall_text);
	CHECK(strstr(c->stall_text, "head read issued") != NULL, "head read: %s", c->stall_text);
	CHECK(strstr(c->stall_text, " 0+16384 (lane fly") != NULL, "names the read: %s", c->stall_text);
	pthread_mutex_unlock(&c->m);
	atomic_store(&c->release_block, true);
	ssdread_wait(r);
	check_all_done(c);
	ssdread_stats_get(r, &s, 0);
	CHECK_INT(s.stalled_now, 0);
	ssdread_free(r);
}

TEST(failures_end_their_files)
{
	uint64_t sizes[] = {100000, 100000, 100000, 100000, 100000};
	tctx *c = make(5, sizes);
	c->fail_read_file = 1;
	c->short_read_file = 2;
	c->drop_file = 3;
	c->fail_open_file = 4;
	ssdread_stats s;
	ssdread *r = run_all(c, opts_for(c), &s);
	CHECK(c->files[0].end == SSR_DONE, "0 ended %d", c->files[0].end);
	CHECK(c->files[1].end == SSR_FAIL_READ, "1 ended %d", c->files[1].end);
	CHECK(c->files[2].end == SSR_SHORT_READ, "2 ended %d", c->files[2].end);
	CHECK(c->files[3].end == SSR_DROPPED, "3 ended %d", c->files[3].end);
	CHECK(c->files[4].end == SSR_FAIL_OPEN, "4 ended %d", c->files[4].end);
	CHECK(atomic_load(&c->troubles) >= 1, "a failed read is trouble");
	CHECK_INT(s.files_done, 1);
	CHECK_INT(s.files_failed, 4);
	CHECK_INT(s.pool_free, s.pool);
	CHECK_INT(s.open, 0);
	ssdread_free(r);
}

TEST(stop_ends_everything)
{
	enum { N = 60 };
	uint64_t sizes[N];
	for (int i = 0; i < N; i++)
		sizes[i] = 400000;
	tctx *c = make(N, sizes);
	c->read_delay_ns = 1 * NS_MS;
	ssdread_opts o = opts_for(c);
	ssdread *r = ssdread_new(&o);
	for (int i = 0; i < N; i++)
		ssdread_push(r, &c->files[i], c->files[i].size);
	sleep_ns(50 * NS_MS);
	ssdread_stop(r);
	ssdread_wait(r);
	int done = 0, stopped = 0;
	for (int i = 0; i < N; i++) {
		CHECK(c->files[i].finished, "file %d not finished", i);
		CHECK(c->files[i].order_ok, "file %d out of order", i);
		if (c->files[i].end == SSR_DONE)
			done++;
		else if (c->files[i].end == SSR_STOPPED)
			stopped++;
	}
	CHECK_INT(done + stopped, N);
	CHECK(stopped > 0, "something was stopped");
	ssdread_stats s;
	ssdread_stats_get(r, &s, 0);
	CHECK_INT(s.pool_free, s.pool);
	ssdread_free(r);
}

TEST(parallelism_comes_from_files)
{
	enum { N = 16 };
	uint64_t sizes[N];
	for (int i = 0; i < N; i++)
		sizes[i] = 200000;
	tctx *c = make(N, sizes);
	c->consume_delay_ns = 2 * NS_MS;
	ssdread_opts o = opts_for(c);
	o.workers = 6;
	ssdread_stats s;
	ssdread *r = run_all(c, o, &s);
	check_all_done(c);
	CHECK(atomic_load(&c->max_consumers) == 6, "max %d consumers at once, want all 6 workers busy",
	      atomic_load(&c->max_consumers));
	CHECK(s.busy_ns > 0, "busy time counted");
	ssdread_free(r);
}
