/* test_dispatch.c: the dispatcher's choices (breadth first, the reserve, the
 * slow lane's picks), front to back (qclone v8 Behavior 7.2), and whole runs
 * against a fake caller: every byte read once, references balanced, stops
 * that let go of everything. */
#include "fake.h"

/* --- Go's dispatch_test.go --------------------------------------------- */

static void order_text(int n, char *out, size_t cap)
{
	int *o = xmalloc((size_t)(n ? n : 1) * sizeof *o);
	dispatch_breadth_first(n, o);
	sbuf b = {0};
	sb_add(&b, "[");
	for (int i = 0; i < n; i++)
		sb_printf(&b, "%s%d", i ? " " : "", o[i]);
	sb_add(&b, "]");
	snprintf(out, cap, "%s", sb_str(&b));
	sb_free(&b);
	free(o);
}

TEST(breadth_first)
{
	char got[256];
	order_text(8, got, sizeof got);
	CHECK_STR(got, "[0 4 2 6 1 3 5 7]");
	order_text(5, got, sizeof got);
	CHECK_STR(got, "[0 2 1 3 4]");
	for (int n = 0; n < 200; n++) {
		int *o = xmalloc((size_t)(n ? n : 1) * sizeof *o);
		bool *seen = xcalloc((size_t)(n ? n : 1), 1);
		for (int i = 0; i < n; i++)
			o[i] = -1;
		dispatch_breadth_first(n, o);
		int listed = 0;
		for (int i = 0; i < n; i++) {
			REQUIRE(o[i] >= 0 && o[i] < n && !seen[o[i]], "breadth_first(%d) has %d out of range or twice", n, o[i]);
			seen[o[i]] = true;
			listed++;
		}
		REQUIRE(listed == n, "breadth_first(%d) lists %d", n, listed);
		free(o);
		free(seen);
	}
}

/* Slow work never gets the reserve: 8 slots, or half a queue of 16 or less. */
TEST(reserve)
{
	static const int64_t cases[][2] = {{1, 0}, {2, 1}, {5, 2}, {8, 4}, {12, 6}, {16, 8}, {17, 8}, {32, 8}, {256, 8}};
	for (size_t i = 0; i < QC_LEN(cases); i++)
		CHECK(dispatch_reserve(cases[i][0]) == cases[i][1], "reserve(%lld) = %lld; want %lld",
		      (long long)cases[i][0], (long long)dispatch_reserve(cases[i][0]), (long long)cases[i][1]);
	/* And the slow lane's ceiling follows (copy mode's TestReserve checks it
	 * through a run). */
	fake fk;
	fake_init(&fk);
	dispatch *d = dispatch_new(&fk.caller, NULL, (dispatch_options){.queue = 32}, mono_ns());
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		int q = (int)cases[i][0];
		dispatch_set_queue(d, q, "set");
		dispatch_stats s;
		dispatch_get_stats(d, mono_ns(), &s);
		CHECK(s.slow_lane <= q - dispatch_reserve(q), "queue %d: slow lane %d", q, s.slow_lane);
		CHECK_STR(s.queue_how, "set");
	}
	dispatch_free(d);
	fake_destroy(&fk);
}

/* The lane's choice: up to r slow files, fewest bytes left first, each kept
 * until its slow work is done; one read each, unless fewer than r files have
 * slow work. */
typedef struct {
	dispatch_file f;
	dispatch_region *r;
} lane_file;

static void mk_lane_file(lane_file *lf, region_vec *open, int64_t size, int64_t done)
{
	dispatch_file_init(&lf->f, size, 0, 0, NULL);
	atomic_store(&lf->f.done, done);
	dispatch_region *r = xcalloc(1, sizeof *r);
	r->f = &lf->f;
	vec_push(&r->todo, ((dispatch_span){done, size - done}));
	atomic_store(&r->last_slow, true);
	atomic_store(&r->proven, true);
	lf->f.regions = xmalloc(sizeof *lf->f.regions);
	lf->f.regions[0] = r;
	lf->f.nregions = 1;
	lf->r = r;
	vec_push(open, r);
}

static dispatch_file *lane_next(dispatch *d, region_vec *open)
{
	dispatch_region *r = dispatch_lane_region(d, open, 2);
	if (r == NULL)
		return NULL;
	atomic_fetch_add(&r->f->slow_out, 1);
	return r->f;
}

TEST(lane_picks_fewest_bytes_left)
{
	dispatch d;
	memset(&d, 0, sizeof d);
	region_vec open = {0};
	lane_file big, small, mid;
	mk_lane_file(&big, &open, 100, 0); /* 100, 20 and 40 bytes left */
	mk_lane_file(&small, &open, 30, 10);
	mk_lane_file(&mid, &open, 60, 20);
	dispatch_file *f = lane_next(&d, &open);
	REQUIRE(f == &small.f, "first pick has %lld bytes left; want the file with the fewest (20)",
	        f ? (long long)dispatch_bytes_left(f) : -1LL);
	f = lane_next(&d, &open);
	REQUIRE(f == &mid.f, "second pick has %lld bytes left; want 40", f ? (long long)dispatch_bytes_left(f) : -1LL);
	f = lane_next(&d, &open);
	REQUIRE(f == NULL, "a third read went out (%lld bytes left) with both lane files' reads still out",
	        (long long)dispatch_bytes_left(f));
	small.r->head = small.r->todo.n; /* small's slow work is done */
	atomic_store(&small.f.slow_out, 0);
	f = lane_next(&d, &open);
	REQUIRE(f == &big.f && !atomic_load(&small.f.in_lane) && atomic_load(&big.f.in_lane),
	        "after the smallest finished, the lane took the wrong file; want the remaining one");
	mid.r->head = mid.r->todo.n;
	big.r->todo.n = big.r->head = 0;
	vec_push(&big.r->todo, ((dispatch_span){0, 100}));
	atomic_store(&mid.f.slow_out, 0);
	f = lane_next(&d, &open);
	REQUIRE(f == &big.f, "with fewer slow files than the lane, the one left should get another read");
	vec_free(&open);
	vec_free(&d.lane);
	dispatch_file_destroy(&big.f);
	dispatch_file_destroy(&small.f);
	dispatch_file_destroy(&mid.f);
}

/* --- picks, step by step ----------------------------------------------- */

/* A dispatcher that isn't run: the test calls pick itself, and plays the
 * workers (begin, end, finish, release). */
typedef struct {
	fake fk;
	region_vec open;
	bool walk_done;
	VEC(dispatch_job) out; /* handed out, not finished */
} stepper;

static void step_init(stepper *s, dispatch_options o)
{
	memset(s, 0, sizeof *s);
	fake_init(&s->fk);
	s->fk.d = dispatch_new(&s->fk.caller, NULL, o, mono_ns());
}

static bool step_pick(stepper *s, dispatch_job *j)
{
	if (!dispatch_pick(s->fk.d, &s->open, &s->walk_done, j))
		return false;
	vec_push(&s->out, *j);
	return true;
}

/* step_finish ends every read out, each fast (or slow), oldest first, as a
 * worker would, and has the fake read its bytes (moving the cursor). */
static void step_finish(stepper *s, bool slow)
{
	dispatch *d = s->fk.d;
	for (size_t i = 0; i < s->out.n; i++) {
		dispatch_job j = s->out.v[i];
		int64_t t = mono_ns() - d->start;
		dispatch_begin_read(d, 0, j.r, j.lane, t);
		dispatch_end_read_at(d, 0, t + (slow ? d->stuck_after * 2 : NS_US));
		fake_file *f = j.f->data;
		pthread_mutex_lock(&f->mu);
		for (int64_t u = j.off / FAKE_UNIT; u * FAKE_UNIT < j.off + j.n; u++) {
			f->hits[u]++;
			f->done_units[u] = 1;
		}
		while (f->cursor < j.f->size && f->done_units[f->cursor / FAKE_UNIT])
			f->cursor += FAKE_UNIT;
		pthread_mutex_unlock(&f->mu);
		dispatch_finished(d, &j);
		s->fk.caller.release(s->fk.caller.ctx, j.f);
	}
	s->out.n = 0;
}

static void step_destroy(stepper *s)
{
	dispatch_free(s->fk.d);
	s->fk.d = NULL;
	fake_destroy(&s->fk);
	vec_free(&s->open);
	vec_free(&s->out);
}

static dispatch_options step_opts(bool ftb)
{
	return (dispatch_options){
	    .queue = 32,
	    .readers = 32,
	    .fixed = true,
	    .chunk = 64 << 10,
	    .region_size = 256 << 10,
	    .front_to_back = ftb,
	    .front_window = 4,
	};
}

/* Without front to back, tries go breadth first: a file's regions' starts,
 * then its middle, its quarters, ... (the old order, unchanged). */
TEST(breadth_first_tries_without_front_to_back)
{
	stepper s;
	step_init(&s, step_opts(false));
	fake_add(&s.fk, 8 * (256 << 10), 0); /* 8 regions */
	fake_push_all(&s.fk, true);
	static const int want[] = {0, 4, 2, 6, 1, 3, 5, 7};
	dispatch_job j;
	for (size_t i = 0; i < QC_LEN(want); i++) {
		REQUIRE(step_pick(&s, &j), "pick %zu: nothing handed out", i);
		CHECK(j.lane == DISPATCH_LANE_TRY, "pick %zu went out in lane %d; want a try", i, j.lane);
		CHECK(j.off == (int64_t)want[i] * (256 << 10), "pick %zu read at %lld; want region %d's start", i,
		      (long long)j.off, want[i]);
	}
	CHECK(!step_pick(&s, &j), "a ninth read went out with every region's try out");
	CHECK(atomic_load(&s.fk.scattered) > 0, "the tries were in offset order");
	step_destroy(&s);
}

/* Front to back: one try of the file's first region, and nothing more of it
 * until that comes back; then its reads go strictly in offset order, never
 * ending past cursor + window x chunk. */
TEST(front_to_back_reads_in_order)
{
	stepper s;
	step_init(&s, step_opts(true));
	fake_file *f = fake_add(&s.fk, 8 * (256 << 10), 0);
	s.fk.check_prefix = true;
	fake_push_all(&s.fk, true);
	const int64_t c = 64 << 10, win = 4 * c;
	dispatch_job j;
	REQUIRE(step_pick(&s, &j), "nothing handed out");
	CHECK(j.lane == DISPATCH_LANE_TRY && j.off == 0, "first read: lane %d at %lld; want a try at 0", j.lane,
	      (long long)j.off);
	CHECK(!step_pick(&s, &j), "a second read (at %lld) went out before the first try came back", (long long)j.off);

	/* The try comes back fast, but the cursor stays at 0 until the test
	 * moves it: the window allows reads up to 4 chunks from 0. */
	step_finish(&s, false);
	pthread_mutex_lock(&f->mu);
	f->cursor = 0;
	pthread_mutex_unlock(&f->mu);
	int64_t last = 0;
	int n = 0;
	while (step_pick(&s, &j)) {
		CHECK(j.off > last, "read at %lld after %lld", (long long)j.off, (long long)last);
		CHECK(j.off + j.n <= win, "read at %lld ends past the window (cursor 0)", (long long)j.off);
		last = j.off;
		n++;
	}
	CHECK(n == 3, "%d reads went out with the cursor at 0; want 3 (64K, 128K, 192K)", n);
	CHECK(atomic_load(&s.fk.d->ineligible) > 0, "the window's waits weren't counted");

	/* Now play it through: finish what's out (the cursor follows), pick all
	 * that may go, until the file is done. Every read is checked at hand-out
	 * (fake.c's ref: a prefix, within the window). */
	int64_t prev = last;
	for (int round = 0; round < 1000 && !(s.walk_done && s.open.n == 0); round++) {
		step_finish(&s, false);
		while (step_pick(&s, &j)) {
			CHECK(j.off > prev, "read at %lld after %lld", (long long)j.off, (long long)prev);
			prev = j.off;
		}
	}
	step_finish(&s, false);
	CHECK(s.walk_done && s.open.n == 0, "the file wasn't all handed out");
	CHECK(prev == 8 * (256 << 10) - c, "the last read was at %lld", (long long)prev);
	CHECK_INT(atomic_load(&s.fk.scattered), 0);
	s.fk.d->closed = true; /* for fake_check: no run, nothing left */
	fake_check(&s.fk, true);
	step_destroy(&s);
}

/* Front to back, a file handed over mid-read starts at its cursor; slow
 * regions still go by the slow lane, one at a time and in order. */
TEST(front_to_back_starts_at_the_cursor)
{
	stepper s;
	dispatch_options o = step_opts(true);
	o.fixed = false;
	o.slow_fixed = true;
	o.slow_lane = 2;
	step_init(&s, o);
	fake_file *f = fake_add(&s.fk, 4 * (256 << 10), 0);
	f->from = 300 << 10; /* in region 1 */
	s.fk.check_prefix = true;
	fake_push_all(&s.fk, true);
	dispatch_job j;
	REQUIRE(step_pick(&s, &j), "nothing handed out");
	CHECK(j.off == 300 << 10, "first read at %lld; want the cursor, %d", (long long)j.off, 300 << 10);
	CHECK(j.n == (int64_t)(512 << 10) - (300 << 10) || j.n == 64 << 10, "first read is %lld long", (long long)j.n);
	/* It comes back slow: the region is slow, the file waits for the slow
	 * lane, which reads it in order too. */
	step_finish(&s, true);
	int64_t prev = j.off;
	for (int round = 0; round < 1000 && !(s.walk_done && s.open.n == 0); round++) {
		while (step_pick(&s, &j)) {
			CHECK(j.off > prev, "read at %lld after %lld", (long long)j.off, (long long)prev);
			prev = j.off;
		}
		step_finish(&s, round % 2 == 0);
	}
	CHECK(s.walk_done && s.open.n == 0, "the file wasn't all handed out");
	s.fk.d->closed = true;
	fake_check(&s.fk, true);
	CHECK(atomic_load(&s.fk.d->peak_stuck) > 0, "no read went out in the slow lane");
	step_destroy(&s);
}

/* The ordered writer's hook goes ahead of every lane, and with no room and
 * nothing it needs, nothing goes. */
typedef struct {
	dispatch_file *f;
	bool room;
	int calls;
} ahead_ctx;

static dispatch_region *ahead_fn(void *ctx, int64_t chunk, int64_t inflight, bool *room)
{
	ahead_ctx *a = ctx;
	a->calls++;
	*room = a->room;
	if (a->f->nregions == 4 && a->calls == 2)
		return a->f->regions[3];
	return NULL;
}

TEST(ahead_goes_first)
{
	stepper s;
	memset(&s, 0, sizeof s);
	fake_init(&s.fk);
	fake_file *f = fake_add(&s.fk, 4 * (256 << 10), 0);
	ahead_ctx a = {.f = &f->df, .room = true};
	dispatch_ahead ah = {.ctx = &a, .ahead = ahead_fn};
	s.fk.d = dispatch_new(&s.fk.caller, &ah, step_opts(false), mono_ns());
	fake_push_all(&s.fk, true);
	dispatch_job j;
	REQUIRE(step_pick(&s, &j), "nothing handed out");
	CHECK(j.off == 0, "first read at %lld; want 0", (long long)j.off);
	REQUIRE(step_pick(&s, &j), "the writer's region wasn't handed out");
	CHECK(j.off == 3 * (256 << 10) && j.lane == DISPATCH_LANE_TRY, "second read at %lld (lane %d); want region 3's try",
	      (long long)j.off, j.lane);
	a.room = false;
	CHECK(!step_pick(&s, &j), "a read went out with no room");
	step_destroy(&s);
}

/* opt.eligible holds reads back, in every lane, and counts the waits. */
static bool only_low(void *ctx, dispatch_region *r, int64_t n)
{
	int64_t off;
	return !dispatch_region_next_off(r, &off) || off < *(int64_t *)ctx;
}

TEST(eligible_holds_reads)
{
	stepper s;
	dispatch_options o = step_opts(false);
	int64_t lim = 512 << 10;
	o.eligible = only_low;
	o.eligible_ctx = &lim;
	step_init(&s, o);
	fake_add(&s.fk, 4 * (256 << 10), 0);
	fake_push_all(&s.fk, true);
	dispatch_job j;
	for (int round = 0; round < 50; round++) {
		while (step_pick(&s, &j))
			CHECK(j.off < lim, "read at %lld went out; not eligible", (long long)j.off);
		step_finish(&s, round % 3 == 0);
	}
	CHECK(atomic_load(&s.fk.d->ineligible) > 0, "no wait was counted");
	CHECK_INT(s.open.n, 2); /* the two regions past the limit */
	step_destroy(&s);
}

/* --- whole runs -------------------------------------------------------- */

typedef struct {
	dispatch *d;
	fake *fk;
	atomic_bool stop;
	int polls;
} ticker;

/* tick_loop is copy mode's control loop and display at once: tick every
 * 20 ms, and read the stats and the files' state. */
static void *tick_loop(void *arg)
{
	ticker *t = arg;
	while (!atomic_load(&t->stop)) {
		int64_t now = mono_ns();
		dispatch_tick(t->d, now, false);
		dispatch_stats s;
		dispatch_get_stats(t->d, now, &s);
		for (int i = 0; i < t->fk->nfiles; i++) {
			fake_file *f = t->fk->files[i];
			if (atomic_load(&f->listed) && !atomic_load(&f->zeroed)) {
				(void)dispatch_file_quarantined(&f->df);
				(void)dispatch_file_recovered(&f->df);
				(void)dispatch_file_in_slow_lane(&f->df);
				(void)dispatch_file_reading(&f->df);
			}
		}
		t->polls++;
		sleep_ns(DISPATCH_TICK);
	}
	return NULL;
}


typedef struct {
	stoptok *s;
	int64_t ns;
} canceller;

static void *cancel_later(void *arg)
{
	canceller *c = arg;
	sleep_ns(c->ns);
	stop_cancel(c->s);
	return NULL;
}

/* run_ticked runs fk's dispatcher with a control loop beside it, and stops
 * it after cancel_ns (0: never). */
static void run_ticked(fake *fk, stoptok *stop, int64_t cancel_ns)
{
	ticker t = {.d = fk->d, .fk = fk};
	atomic_init(&t.stop, false);
	pthread_t th = thread_start(tick_loop, &t);
	canceller c = {stop, cancel_ns};
	pthread_t ct;
	bool cancelling = stop && cancel_ns > 0;
	if (cancelling)
		ct = thread_start(cancel_later, &c);
	dispatch_run(fk->d, stop);
	if (cancelling)
		pthread_join(ct, NULL);
	atomic_store(&t.stop, true);
	pthread_join(th, NULL);
}

static int64_t add_mixed(fake *fk, int slow_files, int64_t slow_ns)
{
	static const int64_t sizes[] = {0, 1 << 10, 63 << 10, 64 << 10, 65 << 10, 300 << 10, 1 << 20, 3 << 20};
	int64_t total = 0;
	for (int i = 0; i < 24; i++) {
		int64_t sz = sizes[i % QC_LEN(sizes)];
		fake_add(fk, sz, hash_u64((uint64_t)i));
		total += sz;
	}
	for (int i = 0; i < slow_files; i++) {
		fake_file *f = fake_add(fk, 512 << 10, hash_u64((uint64_t)(100 + i)));
		f->slow_ns = slow_ns;
		total += 512 << 10;
	}
	return total;
}

/* A run reads every byte once, slow files by the slow lane, and lets go of
 * every file once; a file that's gone is drained without being read. */
TEST(run_reads_every_byte_once)
{
	fake fk;
	fake_init(&fk);
	fk.jitter = true;
	int64_t total = add_mixed(&fk, 6, 15 * NS_MS);
	fake_file *gone = fake_add(&fk, 2 << 20, 7);
	atomic_store(&gone->gone, true);
	dispatch_options o = {
	    .readers = 8,
	    .slow_lane = 4,
	    .queue = 16,
	    .stuck_after = 5 * NS_MS,
	    .stall_line = 12 * NS_MS,
	    .chunk = 64 << 10,
	    .region_size = 256 << 10,
	    .window = DISPATCH_HASH_WINDOW,
	};
	fk.d = dispatch_new(&fk.caller, NULL, o, mono_ns());
	fake_push_all(&fk, true);
	run_ticked(&fk, NULL, 0);
	fake_check(&fk, true);
	CHECK_INT(atomic_load(&fk.bytes), total);
	dispatch_stats s;
	dispatch_get_stats(fk.d, mono_ns(), &s);
	CHECK(s.peak_stuck > 0, "no read was ever stuck");
	CHECK(atomic_load(&fk.troubles) > 0, "no slow read was trouble");
	CHECK(str_has_prefix(fk.trouble_why, "a read took "), "trouble: %s", fk.trouble_why);
	CHECK_STR(s.queue_how, "set");
	CHECK_STR(s.chunk_how, "set");
	CHECK_INT(s.files_open, 0);
	CHECK(dispatch_slow_tuner(fk.d) != NULL, "R isn't tuned");
	dispatch_free(fk.d);
	fake_destroy(&fk);
}

/* rclone's way, to compare: one read at a time per file, in order. */
TEST(run_no_lanes_reads_in_order)
{
	fake fk;
	fake_init(&fk);
	fk.check_prefix = true;
	int64_t total = add_mixed(&fk, 2, 3 * NS_MS);
	dispatch_options o = {.readers = 4, .no_lanes = true, .chunk = 64 << 10, .region_size = 256 << 10};
	fk.d = dispatch_new(&fk.caller, NULL, o, mono_ns());
	fake_push_all(&fk, true);
	run_ticked(&fk, NULL, 0);
	fake_check(&fk, true);
	CHECK_INT(atomic_load(&fk.bytes), total);
	CHECK_INT(atomic_load(&fk.scattered), 0);
	dispatch_stats s;
	dispatch_get_stats(fk.d, mono_ns(), &s);
	CHECK_STR(s.slow_tuner.mode, "off");
	dispatch_free(fk.d);
	fake_destroy(&fk);
}

/* Front to back in a whole run: every file's reads are handed out in offset
 * order and never end past cursor + window x chunk (checked at each hand-out
 * against the cursor then), with reads of uneven speed, slow files, and a
 * gone file whose cursor never moves (drained all the same). Without it, the
 * same files are handed out breadth first. */
static void run_front(bool ftb)
{
	fake fk;
	fake_init(&fk);
	fk.jitter = true;
	fk.fast_ns = 300 * NS_US;
	fk.check_prefix = ftb;
	int64_t total = 0;
	for (int i = 0; i < 10; i++) {
		fake_file *f = fake_add(&fk, (2 << 20) + i * (5 << 10), hash_u64((uint64_t)i));
		if (i < 2)
			f->slow_ns = 12 * NS_MS;
		total += f->df.size;
	}
	fake_file *mid = fake_add(&fk, 1 << 20, 99);
	mid->from = 320 << 10;
	total += mid->df.size - mid->from;
	fake_file *gone = fake_add(&fk, 1 << 20, 98);
	atomic_store(&gone->gone, true);
	dispatch_options o = {
	    .readers = 16,
	    .slow_lane = 2,
	    .queue = 24,
	    .stuck_after = 5 * NS_MS,
	    .chunk = 64 << 10,
	    .region_size = 256 << 10,
	    .window = DISPATCH_HASH_WINDOW,
	    .front_to_back = ftb,
	    .front_window = 4,
	};
	fk.d = dispatch_new(&fk.caller, NULL, o, mono_ns());
	fake_push_all(&fk, true);
	run_ticked(&fk, NULL, 0);
	fake_check(&fk, true);
	CHECK_INT(atomic_load(&fk.bytes), total);
	if (ftb)
		CHECK_INT(atomic_load(&fk.scattered), 0);
	else
		CHECK(atomic_load(&fk.scattered) > 0, "without front to back, every file was handed out in order");
	dispatch_free(fk.d);
	fake_destroy(&fk);
}

TEST(run_front_to_back) { run_front(true); }

TEST(run_breadth_first_without_front_to_back) { run_front(false); }

/* A stopped run returns soon, and lets go of every file it started, once,
 * abandoning those not all handed out. */
TEST(run_stops_when_cancelled)
{
	fake fk;
	fake_init(&fk);
	for (int i = 0; i < 30; i++)
		fake_add(&fk, 1 << 20, (uint64_t)i)->slow_ns = 30 * NS_MS;
	dispatch_options o = {.queue = 8, .stuck_after = 5 * NS_MS, .chunk = 64 << 10, .region_size = 256 << 10};
	fk.d = dispatch_new(&fk.caller, NULL, o, mono_ns());
	fake_push_all(&fk, false); /* the walk hasn't ended either */
	stoptok stop;
	stop_init(&stop);
	int64_t t0 = mono_ns();
	run_ticked(&fk, &stop, 100 * NS_MS);
	int64_t took = mono_ns() - t0;
	CHECK(took < 3 * NS_S, "the run took %lld ms to stop", (long long)(took / NS_MS));
	fake_check(&fk, false);
	int started = 0, abandoned = 0;
	for (int i = 0; i < fk.nfiles; i++) {
		started += atomic_load(&fk.files[i]->started);
		abandoned += atomic_load(&fk.files[i]->abandoned) > 0;
	}
	CHECK(started > 0, "nothing started");
	CHECK(abandoned > 0, "nothing was abandoned");
	stop_destroy(&stop);
	dispatch_free(fk.d);
	fake_destroy(&fk);
}

/* --- split reads, durations -------------------------------------------- */

typedef struct {
	devstat_stats st;
} fake_disk;

static int disk_stats(void *ctx, devstat_stats *out, qerr *err)
{
	*out = ((fake_disk *)ctx)->st;
	return 0;
}

/* The disk counted four ops for every read made, with the same bytes: reads
 * are being cut in four, and the chunk shrinks to the ops' size. A chunk set
 * by the caller stays. */
TEST(split_measured)
{
	fake fk;
	fake_init(&fk);
	fake_disk disk = {{0}};
	dispatch_options o = {.queue = 32, .source_stats = {.ctx = &disk, .stats = disk_stats}};
	int64_t start = mono_ns();
	dispatch *d = dispatch_new(&fk.caller, NULL, o, start);
	CHECK_INT(dispatch_chunk(d), DISPATCH_DEFAULT_CHUNK);
	dispatch_tick(d, start + NS_MS, false);
	for (int i = 0; i < 32; i++)
		dispatch_count_read(d, 256 << 10);
	disk.st.read_ops = 128;
	disk.st.read_bytes = 32 * (256 << 10);
	dispatch_tick(d, start + NS_S, false); /* within the window: nothing yet */
	CHECK_INT(dispatch_chunk(d), DISPATCH_DEFAULT_CHUNK);
	dispatch_tick(d, start + 3 * NS_S, false);
	CHECK_INT(dispatch_chunk(d), 64 << 10);
	dispatch_stats s;
	dispatch_get_stats(d, mono_ns(), &s);
	CHECK_STR(s.chunk_how, "measured");
	dispatch_free(d);

	o.chunk = 128 << 10;
	disk.st = (devstat_stats){0};
	d = dispatch_new(&fk.caller, NULL, o, start);
	dispatch_tick(d, start + NS_MS, false);
	for (int i = 0; i < 32; i++)
		dispatch_count_read(d, 128 << 10);
	disk.st.read_ops = 128;
	disk.st.read_bytes = 32 * (128 << 10);
	dispatch_tick(d, start + 3 * NS_S, false);
	CHECK_INT(dispatch_chunk(d), 128 << 10);
	dispatch_free(d);

	o.chunk = 0;
	o.max_read = 100 << 10; /* the disk's own limit: whole 4 KiB */
	d = dispatch_new(&fk.caller, NULL, o, start);
	CHECK_INT(dispatch_chunk(d), 100 << 10);
	dispatch_get_stats(d, mono_ns(), &s);
	CHECK_STR(s.chunk_how, "disk");
	dispatch_free(d);
	fake_destroy(&fk);
}

/* Trouble's wording is Go's Duration.String, to the millisecond. */
TEST(go_duration)
{
	static const struct {
		int64_t d;
		const char *want;
	} cases[] = {
	    {0, "0s"},
	    {400 * NS_US, "0s"},
	    {500 * NS_US, "1ms"},
	    {523 * NS_MS + 400 * NS_US, "523ms"},
	    {999 * NS_MS + 600 * NS_US, "1s"},
	    {1234 * NS_MS, "1.234s"},
	    {1500 * NS_MS, "1.5s"},
	    {2 * NS_S, "2s"},
	    {123500 * NS_MS, "2m3.5s"},
	    {120 * NS_S, "2m0s"},
	    {3600 * NS_S, "1h0m0s"},
	    {3723 * NS_S + 4 * NS_MS, "1h2m3.004s"},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		char got[48];
		dispatch_go_duration(got, cases[i].d);
		CHECK_STR(got, cases[i].want);
	}
}

/* A disk that publishes its largest read and sits inside the Mac can't have a
 * bridge cutting reads up, so the counters' split test is skipped there: on
 * an internal SSD, other traffic passed it and the chunk fell to 16 KiB. */
TEST(split_can_hide)
{
	CHECK(!dispatch_split_can_hide("Apple Fabric"), "Apple Fabric: no bridge possible");
	CHECK(!dispatch_split_can_hide("PCI-Express"), "PCI-Express: no bridge possible");
	CHECK(dispatch_split_can_hide("USB"), "USB: a bridge is possible");
	CHECK(dispatch_split_can_hide("Thunderbolt"), "Thunderbolt: a bridge is possible");
	CHECK(dispatch_split_can_hide("SATA"), "SATA: a bridge is possible");
	CHECK(dispatch_split_can_hide("simulated"), "simulated: as before");
	CHECK(dispatch_split_can_hide(""), "unknown: as before");
	CHECK(dispatch_split_can_hide(NULL), "NULL: as before");
}
