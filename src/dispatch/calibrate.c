/* calibrate.c: measuring the queue length Q.
 *
 * The queue length Q is measured, not assumed: a drive reports its command
 * queue, but a bridge in an enclosure can take fewer commands than the drive
 * does, or pass them along one at a time. Small reads of fresh data show it:
 * a SATA SSD's small reads per second keep climbing with reads in flight, all
 * the way to its queue (spec sheets: about 10k 4 KiB reads a second with 1 in
 * flight, 90-100k with 32), and past the real limit only the wait grows. */
#include "dispatch/internal.h"

int64_t dispatch_calibrate_budget = 5 * NS_S; /* how long to look for fresh data before settling for 32 */

#define CALIBRATE_STEP (150 * NS_MS)  /* per count of reads in flight */
#define CALIBRATE_SETTLE (30 * NS_MS) /* of each step, not counted */
#define CALIBRATE_READ (4 << 10)

static const int calibrate_counts[] = {1, 2, 4, 8, 12, 16, 24, 32, 48, 64};

/* full_read reads n bytes of f at off through the caller: true only when all
 * of them came (a short read is Go's io.EOF: a failure). */
static bool full_read(dispatch *d, dispatch_file *f, void *b, size_t n, int64_t off)
{
	ssize_t got = d->c.read_at(d->c.ctx, f, b, n, off, NULL);
	return got >= 0 && (size_t)got == n;
}

/* One count's readers share this. */
typedef struct {
	dispatch *d;
	dispatch_file *f;
	uint64_t blocks;
	_Atomic uint64_t *next;
	int64_t from, to; /* mono_ns: the reads that end in [from, to) count */
	_Atomic int64_t counted;
	atomic_bool bad, stop;
} cal_step;

static void *cal_reader(void *arg)
{
	cal_step *st = arg;
	dispatch_buf b = {0};
	void *buf = dispatch_aligned_buf(&b, CALIBRATE_READ);
	while (!atomic_load(&st->stop)) {
		uint64_t k = atomic_fetch_add(st->next, 1) + 1;
		int64_t off = (int64_t)(k * 2654435761ULL % st->blocks) * CALIBRATE_READ;
		int64_t t0 = mono_ns();
		if (!full_read(st->d, st->f, buf, CALIBRATE_READ, off)) {
			atomic_store(&st->bad, true);
			break;
		}
		int64_t t1 = mono_ns();
		if (t1 - t0 > st->d->stuck_after)
			atomic_store(&st->bad, true);
		if (t1 >= st->from && t1 < st->to)
			atomic_fetch_add(&st->counted, 1);
	}
	dispatch_buf_free(&b);
	return NULL;
}

/* calibrate reads 4 KiB pieces of f, scattered over its first 64 MiB, at each
 * count of reads in flight in calibrate_counts, and puts in *q the smallest
 * count that gets 95% of the best rate seen. false if any read took longer
 * than stuck_after (not fresh data after all) or failed. */
static bool calibrate(dispatch *d, dispatch_file *f, int *q)
{
	uint64_t blocks = (uint64_t)(QC_MIN(f->size, (int64_t)64 << 20) / CALIBRATE_READ);
	if (blocks == 0)
		return false;
	enum { N = QC_LEN(calibrate_counts) };
	double rates[N] = {0}, best = 0;
	_Atomic uint64_t next = 0;
	for (int i = 0; i < N; i++) {
		int k = calibrate_counts[i];
		int64_t start = mono_ns();
		cal_step st = {.d = d, .f = f, .blocks = blocks, .next = &next};
		st.from = start + CALIBRATE_SETTLE;
		st.to = start + CALIBRATE_STEP;
		atomic_init(&st.counted, 0);
		atomic_init(&st.bad, false);
		atomic_init(&st.stop, false);
		pthread_t ts[64];
		for (int g = 0; g < k; g++)
			ts[g] = thread_start(cal_reader, &st);
		stop_sleep(d->stop, st.to - mono_ns());
		atomic_store(&st.stop, true);
		for (int g = 0; g < k; g++)
			pthread_join(ts[g], NULL);
		if (stop_done(d->stop) || atomic_load(&st.bad))
			return false;
		rates[i] = (double)atomic_load(&st.counted) / ((double)(CALIBRATE_STEP - CALIBRATE_SETTLE) / 1e9);
		best = QC_MAX(best, rates[i]);
	}
	for (int i = 0; i < N; i++)
		if (rates[i] >= 0.95 * best) {
			*q = calibrate_counts[i];
			return true;
		}
	*q = calibrate_counts[N - 1];
	return true;
}

/* measure_queue sets Q before reading starts. It takes files from the walk,
 * starting them as usual, and reads the first 4 KiB of each until one comes
 * back fast; then it measures on that file (calibrate). Nothing else is in
 * flight meanwhile. With no fresh data within dispatch_calibrate_budget, Q
 * stays at 32. */
void dispatch_measure_queue(dispatch *d, region_vec *open, bool *walk_done)
{
	int64_t deadline = mono_ns() + dispatch_calibrate_budget;
	dispatch_buf b = {0};
	void *buf = dispatch_aligned_buf(&b, CALIBRATE_READ);
	while (mono_ns() < deadline && !stop_done(d->stop)) {
		bool done;
		dispatch_file *f = dispatch_queue_try_pop(&d->q, mono_ns(), &done);
		if (f == NULL) {
			if (done) {
				*walk_done = true;
				break;
			}
			dispatch_wait_event(d, DISPATCH_TICK);
			continue;
		}
		region_vec rs = dispatch_start_file(d, f);
		vec_reserve(open, open->n + rs.n);
		memcpy(open->v + open->n, rs.v, rs.n * sizeof *rs.v);
		open->n += rs.n;
		vec_free(&rs);
		if (f->size < CALIBRATE_READ || d->c.open(d->c.ctx, f, NULL) != 0)
			continue;
		int64_t t0 = mono_ns();
		if (!full_read(d, f, buf, CALIBRATE_READ, 0) || mono_ns() - t0 > d->stuck_after)
			continue;
		int q;
		if (calibrate(d, f, &q))
			dispatch_set_queue(d, q, "measured");
		break;
	}
	dispatch_buf_free(&b);
}
