/* ssd.c: an SSD group's reader: copy mode's dispatcher (spec qclone-v7.3
 * 5.7.2-3), with the scan's hold deciding which reads may go. The scan
 * reads, holds and chunks; copy mode would write.
 *
 * Everything about the dispatcher is in this file: the caller it's given,
 * the hold's eligibility, the open-files cap, and its start, push and
 * finish. v8: it reads only a group whose drive showed trouble (healthy.c
 * moves it here), with front_to_back set, so each file is still read from
 * its cursor forward within a window of reads (Behavior 7.2). */
#include "scan/reader.h"

#include <sys/resource.h>

/* ssd_file is the scan's state for one file the dispatcher reads. */
struct ssd_file {
	scan_reading r;
	dispatch_file df;
	_Atomic int64_t refs;
	atomic_bool gone; /* stopped, failed or dropped: nothing more of it */
	ssd_file *prev, *next; /* the group's live list (under live_mu) */
};

static ssd_file *ssd_of(dispatch_file *d) { return d->data; }

static void live_del(scan_group *g, ssd_file *sf)
{
	pthread_mutex_lock(&g->live_mu);
	if (sf->prev != NULL)
		sf->prev->next = sf->next;
	else
		g->live = sf->next;
	if (sf->next != NULL)
		sf->next->prev = sf->prev;
	pthread_mutex_unlock(&g->live_mu);
}

static void free_ssd_file(ssd_file *sf)
{
	sf->r.f->dp = NULL;
	reading_destroy(&sf->r);
	dispatch_file_destroy(&sf->df);
	free(sf);
}

static void c_start(void *ctx, dispatch_file *d, dispatch_spans *out)
{
	scan_group *g = ctx;
	ssd_file *sf = ssd_of(d);
	atomic_store(&sf->refs, 1); /* the dispatcher's own reference, until its last region is handed out */
	scan_active_add(g->s, &sf->r);
	vec_push(out, ((dispatch_span){0, sf->r.f->m.size}));
}

static void c_started(void *ctx, dispatch_file *d) {}

static bool c_gone(void *ctx, dispatch_file *d) { return atomic_load(&ssd_of(d)->gone); }

static int64_t c_cursor(void *ctx, dispatch_file *d) { return scan_reading_cursor(&ssd_of(d)->r); }

static void c_ref(void *ctx, dispatch_file *d) { atomic_fetch_add(&ssd_of(d)->refs, 1); }

static void c_release(void *ctx, dispatch_file *d)
{
	scan_group *g = ctx;
	scan *s = g->s;
	ssd_file *sf = ssd_of(d);
	if (atomic_fetch_sub(&sf->refs, 1) - 1 != 0)
		return;
	if (atomic_load(&sf->r.short_read)) {
		stream_drop(sf->r.st);
		atomic_store(&sf->r.f->state, ST_CHANGED);
		atomic_fetch_add(&s->c.changed, 1);
		char *p = scan_path_of(s, sf->r.f->open);
		errlog_log(s->errs, "read", p, "changed while it was read (a read came up short); not counted");
		free(p);
		if (s->opt.mode == SCAN_RECORD)
			scan_record_kept(s, sf->r.f);
	} else if (atomic_load(&sf->gone) || atomic_load(&sf->r.failed)) {
		stream_drop(sf->r.st);
	} else {
		scan_finish_read(s, &sf->r);
	}
	scan_active_del(s, &sf->r);
	live_del(g, sf);
	free_ssd_file(sf);
	atomic_fetch_sub(&g->pending, 1);
}

/* give_up stops reading a file: what it held goes back to the hold now, and
 * its remaining reads, which no longer touch the disk, are handed out and
 * dropped at once, so its regions drain and it's released, descriptor and
 * all. Without this, a file with a hole (a read that failed or came up
 * short) kept everything it held, and its far reads never became eligible:
 * enough such files filled the open-files window and stalled the scan. */
static void give_up(ssd_file *sf)
{
	atomic_store(&sf->gone, true);
	stream_drop(sf->r.st);
}

static void c_abandon(void *ctx, dispatch_file *d)
{
	ssd_file *sf = ssd_of(d);
	bool no = false;
	if (atomic_compare_exchange_strong(&sf->gone, &no, true))
		stream_drop(sf->r.st); /* stopped part way: not reached */
}

static void c_trouble(void *ctx, const char *why) { scan_group_trouble(ctx, why); }

static int c_open(void *ctx, dispatch_file *d, qerr *err)
{
	scan_group *g = ctx;
	ssd_file *sf = ssd_of(d);
	pthread_mutex_lock(&sf->r.mu);
	if (sf->r.fd < 0 && !sf->r.open_failed) {
		sf->r.fd = scan_open_read(g->s, sf->r.f, &sf->r.open_err, &sf->r.open_changed);
		sf->r.open_failed = sf->r.fd < 0;
	}
	int rc = sf->r.open_failed ? -1 : 0;
	if (rc != 0 && err != NULL)
		*err = sf->r.open_err;
	pthread_mutex_unlock(&sf->r.mu);
	return rc;
}

static ssize_t c_read_at(void *ctx, dispatch_file *d, void *b, size_t n, int64_t off, qerr *err)
{
	scan_group *g = ctx;
	ssd_file *sf = ssd_of(d);
	pthread_mutex_lock(&sf->r.mu);
	int fd = sf->r.fd;
	pthread_mutex_unlock(&sf->r.mu);
	ssize_t r = scan_read_at(g->s, sf->r.f, fd, b, n, off, err);
	dispatch_count_read(g->d, r > 0 ? r : 0);
	return r;
}

/* c_read is one read of the dispatcher's (5.7.2): 3 attempts, 250 ms x
 * attempt apart, as copy mode; a read that still fails puts the disk in the
 * problem state, and the file is unreadable, with no narrowing down, since
 * the scan isn't rescuing data. What's read goes to the file's stream; v8:
 * through the worker's own buffer, which the stream is done with when
 * deliver returns (bytes ahead of a gap are copied into the hold). */
static int64_t c_read(void *ctx, stoptok *stop, const dispatch_job *j, dispatch_buf *buf, int id, bool *clean)
{
	scan_group *g = ctx;
	scan *s = g->s;
	ssd_file *sf = ssd_of(j->f);
	if (atomic_load(&sf->gone))
		return 0;
	qerr err = {0};
	if (c_open(ctx, j->f, &err) != 0) {
		bool no = false;
		if (atomic_compare_exchange_strong(&sf->gone, &no, true))
			scan_open_failed(s, sf->r.f, &err, sf->r.open_changed);
		give_up(sf);
		return 0;
	}
	if (j->n == 0)
		return 0;
	uint8_t *b = dispatch_aligned_buf(buf, (size_t)j->n);
	ssize_t n = 0;
	bool failed = false;
	for (int attempt = 1;; attempt++) {
		qerr_clear(&err);
		n = c_read_at(ctx, j->f, b, (size_t)j->n, j->off, &err);
		if (n == j->n) {
			failed = false;
			break;
		}
		if (n >= 0) {
			atomic_store(&sf->r.short_read, true); /* shorter than the walk saw: changed */
			give_up(sf);
			failed = false;
			break;
		}
		failed = true;
		if (stop_done(stop) || attempt >= 3)
			break;
		stop_sleep(stop, attempt * 250 * NS_MS);
	}
	dispatch_end_read(g->d, id);
	if (failed) {
		if (!stop_done(stop)) {
			scan_group_trouble(g, "a read failed");
			bool no = false;
			if (atomic_compare_exchange_strong(&sf->gone, &no, true)) {
				atomic_store(&sf->r.failed, true);
				scan_unreadable(s, sf->r.f, &err);
			}
			give_up(sf);
		}
		*clean = false;
		return 0;
	}
	if (atomic_load(&sf->r.short_read))
		return n;
	scan_counted(s, g, &sf->r, n);
	dispatch_file_add_done(j->f, n);
	stream_deliver(sf->r.st, j->off, b, (size_t)n);
	return n;
}

/* scan_add_held counts bytes into (or out of) the hold; when room comes
 * back, the dispatchers look again. */
void scan_add_held(scan *s, int64_t n)
{
	int64_t h = atomic_fetch_add(&s->held, n) + n;
	int64_t p = atomic_load(&s->hold_peak);
	while (h > p && !atomic_compare_exchange_weak(&s->hold_peak, &p, h)) {
	}
	if (n < 0)
		for (size_t i = 0; i < s->groups.n; i++)
			if (s->groups.v[i]->d != NULL)
				dispatch_poke(s->groups.v[i]->d);
}

/* eligible is the hold's rule for a read of n bytes of r (5.7.3): a read
 * near its file's cursor always goes; any other only while held bytes,
 * reads in flight and this one leave room for every open file's near
 * reads. */
static bool eligible(void *ctx, dispatch_region *r, int64_t n)
{
	scan *s = ctx;
	int64_t off;
	if (!dispatch_region_next_off(r, &off))
		return true;
	ssd_file *sf = ssd_of(dispatch_region_file(r));
	if (atomic_load(&sf->gone))
		return true; /* given up: its reads are dropped without touching the disk */
	int64_t c = DISPATCH_DEFAULT_CHUNK, inflight = 0, open = 0;
	for (size_t i = 0; i < s->groups.n; i++) {
		dispatch *d = s->groups.v[i]->d;
		if (d != NULL) {
			c = dispatch_chunk(d);
			inflight += dispatch_in_flight(d) * dispatch_chunk(d);
			open += dispatch_open_files(d);
		}
	}
	if (off < stream_cursor(sf->r.st) + SCAN_HEAD_DEPTH * c)
		return true;
	return atomic_load(&s->held) + inflight + n <= s->hold - open * SCAN_HEAD_DEPTH * c;
}

/* open_cap is N, the most files the dispatcher opens at once in scan mode:
 * min(1,024, H / (4 x the read size)), so the near reads of every open file
 * fit in the hold, and fewer if the descriptor limit is lower (5.7.3). */
static int open_cap(scan *s, scan_group *g)
{
	int64_t c = dispatch_chunk(g->d);
	int n = (int)QC_MIN((int64_t)DISPATCH_MAX_OPEN_FILES, s->hold / (SCAN_HEAD_DEPTH * c));
	struct rlimit lim;
	if (getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur < (rlim_t)(n + 64)) {
		n = QC_MAX(1, (int)lim.rlim_cur - 64);
		snprintf(g->cap_why, sizeof g->cap_why, "lowered to %d by the open-files limit (%llu)", n,
		         (unsigned long long)lim.rlim_cur);
		return n;
	}
	g->cap_why[0] = 0;
	return QC_MAX(1, n);
}

/* scan_new_dispatcher makes an SSD group's dispatcher, with copy mode's
 * constants and defaults, the hold's eligibility, and the open-files cap. */
void scan_new_dispatcher(scan *s, scan_group *g)
{
	int64_t most = 0;
	if (devstat_source_ok(&g->src))
		most = devstat_source_info(&g->src).max_read;
	dispatch_options o = {
	    .readers = s->opt.readers,
	    .tuner = s->opt.tuner,
	    .slow_lane = s->opt.slow_lane,
	    .slow_fixed = s->opt.slow_fixed,
	    .queue = s->opt.queue,
	    .no_lanes = s->opt.no_lanes,
	    .chunk = s->opt.chunk,
	    .max_read = most,
	    .fixed = s->opt.fixed,
	    .window = DISPATCH_HASH_WINDOW,
	    .eligible = eligible,
	    .eligible_ctx = s,
	    .front_to_back = true,
	};
	if (devstat_source_ok(&g->src))
		o.source_stats = g->src;
	const scan_hooks *h = scan_hooks_of(s);
	if (h != NULL && h->region_size > 0)
		o.region_size = h->region_size;
	dispatch_caller c = {
	    .ctx = g,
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
	g->d = dispatch_new(&c, NULL, o, mono_ns());
	g->open_cap = open_cap(s, g);
	dispatch_set_max_open(g->d, g->open_cap);
}

/* dsp_push queues a file for its group's dispatcher. */
void dsp_push(scan *s, scan_file *f)
{
	scan_group *g = f->group;
	ssd_file *sf = xcalloc(1, sizeof *sf);
	reading_init(&sf->r, s, f);
	dispatch_file_init(&sf->df, f->m.size, f->hash_key, f->key, sf);
	f->dp = &sf->df;
	pthread_mutex_lock(&g->live_mu);
	sf->next = g->live;
	if (g->live != NULL)
		g->live->prev = sf;
	g->live = sf;
	pthread_mutex_unlock(&g->live_mu);
	atomic_fetch_add(&g->pending, 1);
	dispatch_queue_push(dispatch_get_queue(g->d), &sf->df);
}

typedef struct {
	scan *s;
	scan_group *g;
} run_arg;

static void *run_dispatcher(void *arg)
{
	run_arg *a = arg;
	scan_group *g = a->g;
	dispatch_run(g->d, &a->s->stop);
	pthread_mutex_lock(&g->live_mu);
	g->d_running = false;
	pthread_cond_broadcast(&g->d_done);
	pthread_mutex_unlock(&g->live_mu);
	free(a);
	return NULL;
}

/* dsp_start starts g's dispatcher (at the fallback, Behavior 7). */
void dsp_start(scan *s, scan_group *g)
{
	run_arg *a = xmalloc(sizeof *a);
	*a = (run_arg){s, g};
	pthread_mutex_lock(&g->live_mu);
	g->d_running = true;
	pthread_mutex_unlock(&g->live_mu);
	g->d_started = true;
	g->d_thread = thread_start(run_dispatcher, a);
}

/* dsp_finish tells g's dispatcher the walk is over and waits for it, unless
 * a second Ctrl-C said not to (scan_free joins it then). */
void dsp_finish(scan *s, scan_group *g)
{
	dispatch_queue_close(dispatch_get_queue(g->d));
	pthread_mutex_lock(&g->live_mu);
	while (g->d_running && !atomic_load(&s->abandoned))
		cond_wait_ns(&g->d_done, &g->live_mu, 50 * NS_MS);
	bool running = g->d_running;
	pthread_mutex_unlock(&g->live_mu);
	if (!running && !g->d_joined) {
		pthread_join(g->d_thread, NULL);
		g->d_joined = true;
	}
}

/* ssd_free_group frees the files g's dispatcher never started (the run was
 * stopped first), once it has stopped. */
void ssd_free_group(scan_group *g)
{
	for (ssd_file *sf = g->live, *next; sf != NULL; sf = next) {
		next = sf->next;
		free_ssd_file(sf);
	}
	g->live = NULL;
}
