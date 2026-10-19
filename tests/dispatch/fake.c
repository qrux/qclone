/* fake.c: see fake.h. */
#include "fake.h"

static fake_file *ff(dispatch_file *f) { return f->data; }

static void fail_once(fake_file *f, const char *fmt, ...) QC_PRINTF(2, 3);
static void fail_once(fake_file *f, const char *fmt, ...)
{
	if (f->why[0])
		return;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(f->why, sizeof f->why, fmt, ap);
	va_end(ap);
}

static void c_start(void *ctx, dispatch_file *df, dispatch_spans *out)
{
	fake_file *f = ff(df);
	atomic_fetch_add(&f->started, 1);
	atomic_store(&f->refs, 1); /* the dispatcher's own */
	pthread_mutex_lock(&f->mu);
	f->cursor = f->from;
	f->frontier = f->from;
	pthread_mutex_unlock(&f->mu);
	if (df->size - f->from > 0)
		vec_push(out, ((dispatch_span){f->from, df->size - f->from}));
}

static void c_started(void *ctx, dispatch_file *df) { atomic_store(&ff(df)->listed, true); }

static bool c_gone(void *ctx, dispatch_file *df) { return atomic_load(&ff(df)->gone); }

/* region_bounds is r's stretch of its file as the dispatcher cut it. */
static void region_bounds(fake *fk, dispatch_region *r, int64_t *lo, int64_t *hi)
{
	fake_file *f = ff(r->f);
	int64_t size = fk->d->opt.region_size;
	*lo = QC_MAX(f->from, r->index * size);
	*hi = QC_MIN(r->f->size, (r->index + 1) * size);
}

/* c_ref runs on the dispatcher's thread right after a chunk was cut: what's
 * been handed out of the file must be a prefix, within the window. */
static void c_ref(void *ctx, dispatch_file *df)
{
	fake *fk = ctx;
	fake_file *f = ff(df);
	atomic_fetch_add(&f->refs, 1);
	if (df->size == 0 || atomic_load(&f->gone))
		return; /* a gone file's reads are dropped, in any order */
	bool partial = false, gap = false;
	int64_t frontier = f->from;
	for (size_t i = 0; i < df->nregions; i++) {
		dispatch_region *r = df->regions[i];
		int64_t lo, hi;
		region_bounds(fk, r, &lo, &hi);
		int64_t handed = (hi - lo) - atomic_load(&r->left);
		if (handed > 0 && partial)
			gap = true;
		if (handed < hi - lo)
			partial = true;
		if (handed > 0)
			frontier = lo + handed;
	}
	if (gap)
		atomic_fetch_add(&fk->scattered, 1);
	if (!fk->check_prefix)
		return;
	pthread_mutex_lock(&f->mu);
	int64_t win = fk->d->front_window * dispatch_chunk(fk->d);
	if (gap)
		fail_once(f, "file %d: a read past a gap was handed out (not in offset order)", f->idx);
	if (frontier < f->frontier)
		fail_once(f, "file %d: hand-outs went back from %lld to %lld", f->idx, (long long)f->frontier,
		          (long long)frontier);
	if (frontier > f->cursor + win)
		fail_once(f, "file %d: handed out to %lld, cursor %lld + window %lld", f->idx, (long long)frontier,
		          (long long)f->cursor, (long long)win);
	f->frontier = frontier;
	pthread_mutex_unlock(&f->mu);
}

static void c_release(void *ctx, dispatch_file *df)
{
	fake_file *f = ff(df);
	int64_t n = atomic_fetch_sub(&f->refs, 1) - 1;
	if (n == 0)
		atomic_fetch_add(&f->zeroed, 1);
	else if (n < 0)
		atomic_fetch_add(&f->bad_refs, 1);
}

static void c_abandon(void *ctx, dispatch_file *df) { atomic_fetch_add(&ff(df)->abandoned, 1); }

static int64_t read_ns(fake *fk, fake_file *f, int64_t off)
{
	if (f->slow_ns)
		return f->slow_ns;
	if (fk->jitter)
		return fk->fast_ns * (int64_t)(hash_u64((uint64_t)off ^ ((uint64_t)f->idx << 40)) % 4);
	return fk->fast_ns;
}

static int64_t c_read(void *ctx, stoptok *stop, const dispatch_job *j, dispatch_buf *buf, int id, bool *clean)
{
	fake *fk = ctx;
	fake_file *f = ff(j->f);
	if (atomic_load(&f->gone) || j->n == 0) {
		dispatch_end_read(fk->d, id);
		return 0;
	}
	dispatch_aligned_buf(buf, (size_t)j->n);
	sleep_ns(read_ns(fk, f, j->off));
	dispatch_end_read(fk->d, id);
	pthread_mutex_lock(&f->mu);
	if (j->off % FAKE_UNIT || (j->n % FAKE_UNIT && j->off + j->n != j->f->size))
		fail_once(f, "file %d: read at %lld of %lld is off the units", f->idx, (long long)j->off,
		          (long long)j->n);
	for (int64_t u = j->off / FAKE_UNIT; u * FAKE_UNIT < j->off + j->n; u++) {
		f->hits[u]++;
		f->done_units[u] = 1;
	}
	int64_t units = (j->f->size + FAKE_UNIT - 1) / FAKE_UNIT;
	while (f->cursor < j->f->size && f->cursor / FAKE_UNIT < units && f->done_units[f->cursor / FAKE_UNIT])
		f->cursor = QC_MIN((f->cursor / FAKE_UNIT + 1) * FAKE_UNIT, j->f->size);
	pthread_mutex_unlock(&f->mu);
	atomic_fetch_add(&fk->bytes, j->n);
	dispatch_file_add_done(j->f, j->n);
	return j->n;
}

static int c_open(void *ctx, dispatch_file *df, qerr *err)
{
	atomic_fetch_add(&((fake *)ctx)->opened, 1);
	return 0;
}

static ssize_t c_read_at(void *ctx, dispatch_file *df, void *b, size_t n, int64_t off, qerr *err)
{
	fake *fk = ctx;
	dispatch_count_read(fk->d, (int64_t)n);
	if (fk->at_slow_ns) {
		sleep_ns(fk->at_slow_ns);
	} else if (fk->slots > 0) {
		/* First come, first served, as a drive's queue: ticket t goes in
		 * once fewer than slots of those before it are still in. */
		pthread_mutex_lock(&fk->mu);
		int64_t t = fk->ticket++;
		while (t >= fk->served + fk->slots)
			pthread_cond_wait(&fk->slot_c, &fk->mu);
		pthread_mutex_unlock(&fk->mu);
		sleep_ns(fk->at_ns);
		pthread_mutex_lock(&fk->mu);
		fk->served++;
		pthread_cond_broadcast(&fk->slot_c);
		pthread_mutex_unlock(&fk->mu);
	}
	memset(b, 0, n);
	return (ssize_t)n;
}

static void c_trouble(void *ctx, const char *why)
{
	fake *fk = ctx;
	pthread_mutex_lock(&fk->mu);
	if (atomic_fetch_add(&fk->troubles, 1) == 0)
		snprintf(fk->trouble_why, sizeof fk->trouble_why, "%s", why);
	pthread_mutex_unlock(&fk->mu);
}

static int64_t c_cursor(void *ctx, dispatch_file *df)
{
	fake_file *f = ff(df);
	pthread_mutex_lock(&f->mu);
	int64_t c = f->cursor;
	pthread_mutex_unlock(&f->mu);
	return c;
}

void fake_init(fake *fk)
{
	memset(fk, 0, sizeof *fk);
	pthread_mutex_init(&fk->mu, NULL);
	pthread_cond_init(&fk->slot_c, NULL);
	fk->fast_ns = 200 * NS_US;
	fk->caller = (dispatch_caller){
	    .ctx = fk,
	    .start = c_start,
	    .started = c_started,
	    .gone = c_gone,
	    .ref = c_ref,
	    .release = c_release,
	    .abandon = c_abandon,
	    .read = c_read,
	    .open = c_open,
	    .read_at = c_read_at,
	    .trouble = c_trouble,
	    .cursor = c_cursor,
	};
}

fake_file *fake_add(fake *fk, int64_t size, uint64_t key)
{
	fake_file *f = xcalloc(1, sizeof *f);
	f->fk = fk;
	f->idx = fk->nfiles;
	pthread_mutex_init(&f->mu, NULL);
	int64_t units = (size + FAKE_UNIT - 1) / FAKE_UNIT;
	f->hits = xcalloc((size_t)units + 1, 1);
	f->done_units = xcalloc((size_t)units + 1, 1);
	dispatch_file_init(&f->df, size, key, (uint64_t)fk->nfiles, f);
	fk->files = xrealloc(fk->files, (size_t)(fk->nfiles + 1) * sizeof *fk->files);
	fk->files[fk->nfiles++] = f;
	return f;
}

void fake_push_all(fake *fk, bool close)
{
	for (int i = 0; i < fk->nfiles; i++)
		dispatch_queue_push(dispatch_get_queue(fk->d), &fk->files[i]->df);
	if (close)
		dispatch_queue_close(dispatch_get_queue(fk->d));
}

void fake_check(fake *fk, bool all_started)
{
	for (int i = 0; i < fk->nfiles; i++) {
		fake_file *f = fk->files[i];
		int started = atomic_load(&f->started);
		CHECK(f->why[0] == 0, "%s", f->why);
		CHECK(started <= 1, "file %d started %d times", i, started);
		if (all_started)
			CHECK(started == 1, "file %d never started", i);
		if (!started)
			continue;
		CHECK(atomic_load(&f->zeroed) == 1, "file %d: its references reached 0 %d times", i,
		      atomic_load(&f->zeroed));
		CHECK(atomic_load(&f->refs) == 0, "file %d: %lld references left", i, (long long)atomic_load(&f->refs));
		CHECK(atomic_load(&f->bad_refs) == 0, "file %d released more than referenced", i);
		if (atomic_load(&f->gone) || atomic_load(&f->abandoned))
			continue;
		for (int64_t u = f->from / FAKE_UNIT; u * FAKE_UNIT < f->df.size; u++)
			if (f->hits[u] != 1) {
				CHECK(f->hits[u] == 1, "file %d: unit %lld read %d times", i, (long long)u, f->hits[u]);
				break;
			}
		for (int64_t u = 0; u < f->from / FAKE_UNIT; u++)
			if (f->hits[u] != 0) {
				CHECK(f->hits[u] == 0, "file %d: unit %lld, before its start, was read", i, (long long)u);
				break;
			}
	}
	if (fk->d) {
		CHECK(dispatch_done(fk->d), "the dispatcher isn't done");
		CHECK_INT(dispatch_in_flight(fk->d), 0);
		dispatch_stats s;
		dispatch_get_stats(fk->d, mono_ns(), &s);
		CHECK_INT(s.reading, 0);
		CHECK_INT(s.stuck, 0);
	}
}

void fake_destroy(fake *fk)
{
	for (int i = 0; i < fk->nfiles; i++) {
		fake_file *f = fk->files[i];
		dispatch_file_destroy(&f->df);
		pthread_mutex_destroy(&f->mu);
		free(f->hits);
		free(f->done_units);
		free(f);
	}
	free(fk->files);
	pthread_mutex_destroy(&fk->mu);
	pthread_cond_destroy(&fk->slot_c);
}
