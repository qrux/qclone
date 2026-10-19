/* test_rate.c: the meter: steady rates, stalls that never read zero,
 * recovery, sparse slow devices, bounded memory. */
#include "t.h"

#include "rate/internal.h"

#include <math.h>

/* Any instant will do: the meter only takes differences. */
static const int64_t t0 = 1000 * NS_S;

static int64_t at(double s) { return t0 + (int64_t)(s * (double)NS_S); }

TEST(not_ok_before_first_byte)
{
	rate_meter *m = rate_new(t0);
	double r = -1;
	CHECK(!rate_meter_rate(m, at(10), &r), "rate reported before any byte");
	CHECK(r == 0);
	rate_meter_free(m);
}

TEST(steady_rate)
{
	rate_meter *m = rate_new(t0);
	/* 100 MB/s in 1 MB pieces. */
	for (int i = 1; i <= 2000; i++)
		rate_meter_add(m, 1000000, at((double)i * 0.01));
	double r;
	bool ok = rate_meter_rate(m, at(20), &r);
	CHECK(ok && fabs(r - 100e6) / 100e6 <= 0.02, "steady rate = %.0f, want about 100e6", r);
	rate_meter_free(m);
}

/* The case rclone gets wrong: a read takes far longer than any fixed window. */
TEST(never_zero_during_stall)
{
	rate_meter *m = rate_new(t0);
	for (int i = 1; i <= 10; i++)
		rate_meter_add(m, 1 << 20, at((double)i * 0.5)); /* 2 MiB/s */
	double prev = INFINITY;
	for (double s = 5.0; s <= 600; s += 0.25) { /* a ten-minute stall */
		double r;
		bool ok = rate_meter_rate(m, at(s), &r);
		REQUIRE(ok && r > 0, "rate %.3f (ok=%d) at %.2fs, want positive", r, ok, s);
		REQUIRE(!(r > prev + 1e-9), "rate rose during a stall at %.2fs: %.1f > %.1f", s, r, prev);
		prev = r;
	}
	rate_meter_free(m);
}

/* After a stall, the rate comes back up as soon as data flows again. */
TEST(recovers_after_stall)
{
	rate_meter *m = rate_new(t0);
	rate_meter_add(m, 1 << 20, at(1));
	for (int i = 0; i < 400; i++)
		rate_meter_add(m, 1 << 20, at(60 + (double)i * 0.01)); /* 100 MiB/s burst */
	double r;
	rate_meter_rate(m, at(64.1), &r);
	CHECK(r >= 80.0 * (1 << 20), "rate after recovery = %.0f, want near 100 MiB/s", r);
	rate_meter_free(m);
}

TEST(sparse_slow_device)
{
	rate_meter *m = rate_new(t0);
	/* One 256 KiB completion every 3 s (about 87 KB/s): slower than the window. */
	for (int i = 1; i <= 40; i++) {
		rate_meter_add(m, 256 << 10, at((double)i * 3));
		for (double s = (double)i * 3; s < (double)(i + 1) * 3; s += 0.5) {
			double r;
			bool ok = rate_meter_rate(m, at(s), &r);
			REQUIRE(ok && r > 0, "zero rate at %.1fs", s);
		}
	}
	double r;
	rate_meter_rate(m, at(121), &r);
	double want = (double)(256 << 10) / 3;
	CHECK(fabs(r - want) / want <= 0.35, "sparse rate = %.0f, want about %.0f", r, want);
	rate_meter_free(m);
}

TEST(pruning_keeps_memory_bounded)
{
	rate_meter *m = rate_new(t0);
	for (int i = 1; i <= 200000; i++)
		rate_meter_add(m, 4096, at((double)i * 0.001));
	size_t n = m->ev.n - m->head;
	CHECK(n <= 6000, "meter kept %zu events for a 4 s window at 1000/s", n);
	double r;
	rate_meter_rate(m, at(200), &r);
	CHECK(fabs(r - 4096e3) / 4096e3 <= 0.02, "rate after pruning = %.0f", r);
	rate_meter_free(m);
}

TEST(average_and_idle)
{
	rate_meter *m = rate_new(t0);
	rate_meter_add(m, 1000, at(5));
	double a;
	rate_meter_average(m, at(10), &a);
	CHECK(fabs(a - 100) <= 1e-9, "average = %g", a);
	int64_t d = rate_meter_idle(m, at(8));
	CHECK(d == 3 * NS_S, "idle = %lld ns", (long long)d);
	rate_meter_free(m);
}

TEST(settled)
{
	int64_t start = mono_ns();
	rate_meter *m = rate_new(start);
	for (int i = 1; i <= RATE_DEFAULT_MIN_EVENTS; i++) {
		rate_meter_add(m, 100, start + i * NS_S);
		REQUIRE(!rate_meter_settled(m), "settled after %d completions; the window still reaches back to the start", i);
	}
	rate_meter_add(m, 100, start + 10 * NS_S);
	CHECK(rate_meter_settled(m), "not settled after more completions than the window needs");
	rate_meter_free(m);
}

/* Not in the Go tests (go test -race had nothing concurrent to watch here
 * either): writers and readers at once, for the thread sanitizer. */
typedef struct {
	rate_meter *m;
	int64_t start;
} conc_arg;

static void *conc_writer(void *p)
{
	conc_arg *a = p;
	for (int i = 1; i <= 20000; i++)
		rate_meter_add(a->m, 4096, a->start + (int64_t)i * NS_MS);
	return NULL;
}

TEST(concurrent_use)
{
	conc_arg a = {rate_new(t0), t0};
	pthread_t w[4];
	for (size_t i = 0; i < QC_LEN(w); i++)
		w[i] = thread_start(conc_writer, &a);
	for (int i = 0; i < 2000; i++) {
		double r;
		rate_meter_rate(a.m, t0 + 20 * NS_S, &r);
		rate_meter_average(a.m, t0 + 20 * NS_S, &r);
		rate_meter_idle(a.m, t0 + 20 * NS_S);
		rate_meter_settled(a.m);
	}
	for (size_t i = 0; i < QC_LEN(w); i++)
		pthread_join(w[i], NULL);
	CHECK_INT(rate_meter_total(a.m), 4LL * 20000 * 4096);
	rate_meter_free(a.m);
}
