/* test_diag.c: Go's diag_test.go. A diagnostic, not a test: it copies the
 * ~1 GB demo tree through the simulated degraded drive and prints how long
 * each copy took, the queue it measured, what was in flight in each lane, and
 * every decision both tuners made: in hash order, in dfs order, and the way
 * rclone copies (4 files at once, one 1 MiB read each, no lanes, never
 * tuned). Then twice through the bridged drive (64 KiB commands, 32 in the
 * drive, macOS's queue in front): with 256 KiB reads, as v4 read, and with
 * one command per read, as v5 does; each prints how many of the fresh files
 * (recent/) were ever quarantined, and what the probes found. It skips
 * unless QCLONE_DIAG_SRC names the demo tree; run it with `make tuner-diag`
 * (several minutes). */
#include "helpers.h"

typedef struct {
	copier *e;
	stoptok done;
	int samples, fly, slow, try, probe, stuck;
	cp_strmap fresh_quarantined;
} diag_watch;

static void *diag_sample(void *arg)
{
	diag_watch *w = arg;
	while (!stop_sleep(&w->done, 100 * NS_MS)) {
		status_snapshot s = snap(w->e);
		w->samples++;
		w->fly += s.in_fly;
		w->slow += s.in_slow;
		w->try += s.in_try;
		w->probe += s.in_probe;
		w->stuck += s.stuck;
		for (size_t i = 0; i < s.active.n; i++)
			if (s.active.v[i].quarantined && str_has_prefix(status_str(s.active.v[i].show), "recent/"))
				cp_strmap_put(&w->fresh_quarantined, status_str(s.active.v[i].show), NULL);
		status_snapshot_free(&s);
	}
	return NULL;
}

TEST(diag_runs)
{
	const char *src = getenv("QCLONE_DIAG_SRC");
	if (src == NULL || src[0] == 0)
		SKIP("QCLONE_DIAG_SRC isn't set");
	struct {
		const char *name;
		bool bridged;
		plan_order order;
		bool rclone;
		int chunk;
	} cases[] = {
	    {"hash", false, PLAN_ORDER_HASH, false, 0},
	    {"dfs", false, PLAN_ORDER_DFS, false, 0},
	    {"rclone-shape", false, PLAN_ORDER_DFS, true, 1 << 20},
	    {"bridged, 256K reads (v4)", true, PLAN_ORDER_HASH, false, 256 << 10},
	    {"bridged, one command per read (v5)", true, PLAN_ORDER_HASH, false, 0},
	};
	for (size_t c = 0; c < QC_LEN(cases); c++) {
		char dirname[16];
		snprintf(dirname, sizeof dirname, "case%zu", c);
		char *dst = sub(dirname);
		copier_options o = opts(jn(dst, "e.txt"));
		o.tuner = tuner_default_config();
		o.queue = 0;
		o.chunk = 0;
		sim_device *dev = sim_device_new(cases[c].bridged ? sim_bridged() : sim_degraded());
		o.sim = sim_device_drive(dev);
		o.order = cases[c].order;
		if (cases[c].rclone)
			o.fixed = o.no_lanes = true;
		o.chunk = cases[c].chunk;
		copier *e = NEW_ENGINE(o, slash(src), jn(dst, "d"));
		diag_watch w = {.e = e};
		stop_init(&w.done);
		pthread_t t = thread_start(diag_sample, &w);
		int64_t t0 = mono_ns();
		copier_run(e, NULL, NULL);
		double el = (double)(mono_ns() - t0) / 1e9;
		stop_cancel(&w.done);
		pthread_join(t, NULL);
		status_snapshot s = snap(e);
		double n = (double)QC_MAX(w.samples, 1);
		printf("== %s: %.0fs, %.1f MB/s, %lld files, %lld errors\n", cases[c].name, el, (double)s.bytes_done / el / 1e6,
		       (long long)s.files_done, (long long)s.errors);
		printf("   x %dK (%s), queue %d (%s); on average %.1f flying, %.1f slow, %.1f trying, %.1f probing, %.1f stuck; at most %d stuck; at the end W %d, R %d\n",
		       s.chunk >> 10, status_str(s.chunk_how), s.queue, status_str(s.queue_how), w.fly / n, w.slow / n,
		       w.try / n, w.probe / n, w.stuck / n, s.peak_stuck, s.tuner.readers, s.slow_lane);
		printf("   fresh files (recent/) ever quarantined: %zu of 300; %lld probes, %lld came back fresh\n",
		       w.fresh_quarantined.n, (long long)s.probed, (long long)s.probed_fresh);
		for (int i = 0; i < s.tuner.nhistory; i++) {
			tuner_decision d = s.tuner.history[i];
			printf("   %6.1fs W %2d -> %2d: %+5.0f%% %s\n", (double)d.at / 1e9, d.from, d.to, d.gain * 100, d.note);
		}
		for (int i = 0; i < s.slow_tuner.nhistory; i++) {
			tuner_decision d = s.slow_tuner.history[i];
			printf("   %6.1fs R %2d -> %2d: %+5.0f%% %s\n", (double)d.at / 1e9, d.from, d.to, d.gain * 100, d.note);
		}
		fflush(stdout);
		status_snapshot_free(&s);
		engine_free(e);
		sim_device_free(dev);
	}
}
