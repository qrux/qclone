/* test_status.c: the Go package had no tests; these are new. They drive a
 * watcher with a scripted devstat_source (as internal/sim's port will
 * implement one) and check the peak and the snapshot's memory. */
#include "t.h"

#include "status/status.h"

/* fake is a scripted disk: the test sets its counters; stats fails while
 * broken. */
typedef struct {
	pthread_mutex_t mu;
	devstat_stats s;
	bool broken;
	int closed;
} fake;

static devstat_info fake_info(void *ctx)
{
	(void)ctx;
	devstat_info i = {.max_read = 1 << 20, .simulated = true};
	snprintf(i.name, sizeof i.name, "sim0");
	snprintf(i.medium, sizeof i.medium, "Solid State");
	return i;
}

static int fake_stats(void *ctx, devstat_stats *out, qerr *err)
{
	fake *f = ctx;
	pthread_mutex_lock(&f->mu);
	bool broken = f->broken;
	*out = f->s;
	pthread_mutex_unlock(&f->mu);
	if (broken)
		return qerr_set(err, 0, "sim0: no statistics");
	return 0;
}

static void fake_close(void *ctx) { ((fake *)ctx)->closed++; }

static devstat_source fake_source(fake *f)
{
	pthread_mutex_init(&f->mu, NULL);
	return (devstat_source){.ctx = f, .info = fake_info, .stats = fake_stats, .close = fake_close};
}

static void fake_read(fake *f, uint64_t bytes)
{
	pthread_mutex_lock(&f->mu);
	f->s.read_bytes += bytes;
	f->s.read_ops++;
	f->s.read_time += 10 * NS_MS;
	pthread_mutex_unlock(&f->mu);
}

TEST(watcher_rates_and_idle)
{
	fake f = {0};
	status_watcher *w = status_watcher_new("source", fake_source(&f));
	int64_t t0 = mono_ns();
	status_device_view v = status_watcher_view(w);
	CHECK_STR(v.role, "source");
	CHECK_STR(v.info.name, "sim0");
	CHECK(v.info.simulated);
	CHECK(!v.ok, "ok after one sample");

	/* 10 MB over 2 s */
	fake_read(&f, 10000000);
	status_watcher_poll(w, t0 + 2 * NS_S, false);
	v = status_watcher_view(w);
	CHECK(v.ok && !v.idle, "ok %d idle %d", v.ok, v.idle);
	CHECK(v.rates.read_bps > 4.9e6 && v.rates.read_bps < 5.1e6, "read %g B/s, want about 5e6", v.rates.read_bps);

	/* Within the second: not sampled again. */
	fake_read(&f, 10000000);
	status_watcher_poll(w, t0 + 2 * NS_S + 500 * NS_MS, false);
	CHECK(status_watcher_view(w).rates.read_bps == v.rates.read_bps, "polled again within a second");

	/* The read made within that second shows at the next sample, measured
	 * back to the last sample at least a second old. */
	status_watcher_poll(w, t0 + 4 * NS_S, false);
	v = status_watcher_view(w);
	CHECK(!v.idle);
	CHECK(v.window == 2 * NS_S, "window %lld ns, want 2 s", (long long)v.window);
	CHECK(v.rates.read_bps > 4.9e6 && v.rates.read_bps < 5.1e6, "read %g B/s, want about 5e6", v.rates.read_bps);

	/* Nothing moves for over the history kept: idle, and the window is how
	 * long. */
	for (int s = 5; s <= 200; s++)
		status_watcher_poll(w, t0 + s * NS_S, false);
	v = status_watcher_view(w);
	CHECK(v.ok && v.idle, "ok %d idle %d after 196 s of nothing", v.ok, v.idle);
	CHECK(v.window >= 120 * NS_S, "idle window %lld ns", (long long)v.window);

	/* A slow trickle after the idle stretch shows as a small rate, not zero. */
	fake_read(&f, 4096);
	status_watcher_poll(w, t0 + 210 * NS_S, false);
	v = status_watcher_view(w);
	CHECK(!v.idle && v.rates.read_bps > 0, "idle %d read %g B/s", v.idle, v.rates.read_bps);

	status_watcher_free(w);
	CHECK_INT(f.closed, 1);
}

TEST(watcher_roles)
{
	fake f = {0};
	status_watcher *w = status_watcher_new("dest", fake_source(&f));
	int64_t t0 = mono_ns();
	fake_read(&f, 1 << 20);
	status_watcher_poll(w, t0 + 2 * NS_S, false);
	CHECK(status_watcher_view(w).idle, "a destination moved on reads");
	pthread_mutex_lock(&f.mu);
	f.s.write_bytes += 1 << 20;
	pthread_mutex_unlock(&f.mu);
	status_watcher_poll(w, t0 + 4 * NS_S, false);
	CHECK(!status_watcher_view(w).idle, "a destination didn't move on writes");
	status_watcher_free(w);
}

TEST(watcher_trouble_and_errors)
{
	fake f = {0};
	f.s.read_errors = 5; /* before qclone started: not counted */
	status_watcher *w = status_watcher_new("source+dest", fake_source(&f));
	int64_t t0 = mono_ns();
	CHECK(!status_watcher_poll(w, t0 + 2 * NS_S, false));
	pthread_mutex_lock(&f.mu);
	f.s.read_errors += 2;
	f.s.write_retries += 1;
	pthread_mutex_unlock(&f.mu);
	CHECK(status_watcher_poll(w, t0 + 4 * NS_S, false), "not troubled after new errors");
	status_device_view v = status_watcher_view(w);
	CHECK_INT(v.errors, 2);
	CHECK_INT(v.retries, 1);
	/* Throttled polls still say so. */
	CHECK(status_watcher_poll(w, t0 + 4 * NS_S + NS_MS, false));
	/* A failed sample: not ok, not troubled. */
	f.broken = true;
	CHECK(!status_watcher_poll(w, t0 + 6 * NS_S, false));
	CHECK(!status_watcher_view(w).ok);
	f.broken = false;
	/* Closed: the last view stays, later polls find no counters. */
	status_watcher_close(w);
	CHECK_INT(f.closed, 1);
	CHECK_INT(status_watcher_view(w).errors, 2);
	CHECK(!status_watcher_poll(w, t0 + 8 * NS_S, true));
	status_watcher_free(w);
	CHECK_INT(f.closed, 1);
}

typedef struct {
	fake *f;
	status_watcher *w;
	status_peak *p;
} conc_arg;

static void *conc_disk(void *p)
{
	conc_arg *a = p;
	for (int i = 0; i < 5000; i++) {
		fake_read(a->f, 4096);
		status_peak_see(a->p, (double)i);
	}
	return NULL;
}

/* The display polls and views while the engine's threads move the disk and
 * note rates, for the thread sanitizer. */
TEST(watcher_and_peak_concurrent)
{
	fake f = {0};
	status_peak peak = {0};
	conc_arg a = {&f, status_watcher_new("source", fake_source(&f)), &peak};
	pthread_t t[3];
	for (size_t i = 0; i < QC_LEN(t); i++)
		t[i] = thread_start(conc_disk, &a);
	int64_t t0 = mono_ns();
	for (int i = 1; i <= 2000; i++) {
		status_watcher_poll(a.w, t0 + (int64_t)i * NS_S, false);
		status_watcher_view(a.w);
		status_peak_get(&peak);
	}
	for (size_t i = 0; i < QC_LEN(t); i++)
		pthread_join(t[i], NULL);
	CHECK(status_peak_get(&peak) == 4999, "peak %g", status_peak_get(&peak));
	status_watcher_free(a.w);
}

TEST(peak)
{
	status_peak p = {0};
	CHECK(status_peak_get(&p) == 0);
	status_peak_see(&p, 5);
	status_peak_see(&p, 3);
	CHECK(status_peak_get(&p) == 5, "peak %g", status_peak_get(&p));
	status_peak_see(&p, 7.5);
	CHECK(status_peak_get(&p) == 7.5, "peak %g", status_peak_get(&p));
}

TEST(snapshot_copy_and_free)
{
	status_snapshot s = {0};
	CHECK_STR(status_str(s.mode), "");
	status_set(&s.mode, "scan");
	status_set(&s.unit, "entries");
	status_set(&s.erc, "capped at 7 s");
	status_set(&s.erc, "not supported");
	strvec_push(&s.extra, "1,234 files");
	status_active a = {.size = 10, .done = 4, .reading = true};
	status_set(&a.show, "dir/file");
	vec_push(&s.active, a);
	status_device_view d = {.ok = true};
	snprintf(d.role, sizeof d.role, "source");
	vec_push(&s.devices, d);
	snprintf(s.slow_tuner.mode, sizeof s.slow_tuner.mode, "off");
	s.files_total = 99;

	status_snapshot c;
	status_snapshot_copy(&c, &s);
	status_snapshot_free(&s);
	CHECK(s.mode == NULL && s.active.n == 0 && s.extra.n == 0);
	CHECK_STR(c.mode, "scan");
	CHECK_STR(c.unit, "entries");
	CHECK_STR(c.erc, "not supported");
	CHECK_STR(status_str(c.layout), "");
	REQUIRE(c.extra.n == 1 && c.active.n == 1 && c.devices.n == 1);
	CHECK_STR(c.extra.v[0], "1,234 files");
	CHECK_STR(c.active.v[0].show, "dir/file");
	CHECK(c.active.v[0].reading && c.active.v[0].done == 4);
	CHECK_STR(c.devices.v[0].role, "source");
	CHECK_STR(c.slow_tuner.mode, "off");
	CHECK_INT(c.files_total, 99);
	status_snapshot_free(&c);
	status_snapshot_free(NULL);
}
