/* test_calibrate.c: measuring the queue length on a simulated drive (copy
 * mode's TestQueueMeasured and TestQueueNotMeasuredWithoutFreshData test it
 * through whole copies; these test the dispatcher alone). */
#include "fake.h"

/* A drive that takes 8 commands at once, each 2 ms: reads per second stop
 * climbing at 8 in flight, so Q is measured at 8 (12 allowed: one step's
 * noise). */
TEST(queue_measured)
{
	fake fk;
	fake_init(&fk);
	fk.slots = 8;
	fk.at_ns = 2 * NS_MS;
	fake_add(&fk, 4 << 20, 0);
	fake_add(&fk, 1 << 20, 1);
	/* stuck_after widened from 50 ms to 250 ms: at 64 in flight a read waits
	 * about 16 ms for a slot, and on a loaded machine (tests in parallel,
	 * TSan) scheduling pushed the odd one past 50 ms, which (rightly) ends
	 * the measurement as "not fresh data". */
	dispatch_options o = {.chunk = 64 << 10, .region_size = 1 << 20, .stuck_after = 250 * NS_MS};
	fk.d = dispatch_new(&fk.caller, NULL, o, mono_ns());
	dispatch_stats s;
	dispatch_get_stats(fk.d, mono_ns(), &s);
	CHECK(s.queue == 32 && strcmp(s.queue_how, "default") == 0, "before measuring: queue %d (%s)", s.queue,
	      s.queue_how);
	fake_push_all(&fk, true);
	dispatch_run(fk.d, NULL);
	fake_check(&fk, true);
	dispatch_get_stats(fk.d, mono_ns(), &s);
	t_logf("queue %d, %s", s.queue, s.queue_how);
	CHECK(strcmp(s.queue_how, "measured") == 0 && s.queue >= 8 && s.queue <= 12, "queue %d (%s); want 8 measured",
	      s.queue, s.queue_how);
	CHECK(atomic_load(&fk.opened) >= 1, "nothing was opened to measure on");
	dispatch_free(fk.d);
	fake_destroy(&fk);
}

/* With no fresh data to measure on, the queue stays at 32. */
TEST(queue_not_measured_without_fresh_data)
{
	int64_t budget = dispatch_calibrate_budget;
	dispatch_calibrate_budget = 300 * NS_MS;
	fake fk;
	fake_init(&fk);
	fk.at_slow_ns = 100 * NS_MS;
	for (int i = 0; i < 4; i++)
		fake_add(&fk, 64 << 10, (uint64_t)i);
	dispatch_options o = {.chunk = 64 << 10};
	fk.d = dispatch_new(&fk.caller, NULL, o, mono_ns());
	fake_push_all(&fk, true);
	dispatch_run(fk.d, NULL);
	fake_check(&fk, true);
	dispatch_stats s;
	dispatch_get_stats(fk.d, mono_ns(), &s);
	CHECK(s.queue == 32 && strcmp(s.queue_how, "default") == 0, "queue %d (%s); want 32, not measured", s.queue,
	      s.queue_how);
	dispatch_free(fk.d);
	fake_destroy(&fk);
	dispatch_calibrate_budget = budget;
}

/* A stop while measuring ends the run at once, the queue unmeasured. */
TEST(queue_measure_stopped)
{
	fake fk;
	fake_init(&fk);
	fk.slots = 8;
	fk.at_ns = 2 * NS_MS;
	fake_add(&fk, 4 << 20, 0);
	fk.d = dispatch_new(&fk.caller, NULL, (dispatch_options){.chunk = 64 << 10}, mono_ns());
	fake_push_all(&fk, false);
	stoptok stop;
	stop_init(&stop);
	stop_cancel(&stop);
	int64_t t0 = mono_ns();
	dispatch_run(fk.d, &stop);
	CHECK(mono_ns() - t0 < NS_S, "the run took %lld ms to stop", (long long)((mono_ns() - t0) / NS_MS));
	fake_check(&fk, false);
	dispatch_stats s;
	dispatch_get_stats(fk.d, mono_ns(), &s);
	CHECK_STR(s.queue_how, "default");
	stop_destroy(&stop);
	dispatch_free(fk.d);
	fake_destroy(&fk);
}
