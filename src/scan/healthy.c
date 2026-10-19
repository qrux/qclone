/* healthy.c: an SSD group's reading, v8 (Behaviors 1 to 7).
 *
 * A group starts on the healthy-drive reader (src/ssdread): every file front
 * to back at the drive's own parallelism, which the flying reads' tuner finds
 * (R, measured, never assumed), with workers on the performance cores
 * chunking and naming as the bytes arrive. The tuner counts an interval only
 * if no shortfall happened in it; otherwise it holds, and the display says
 * why (tuner honesty, Behavior 5).
 *
 * At the first sign of trouble (the problem state: a read that failed or
 * passed the stall line, the disk's own error counters moving), the group
 * falls back to copy mode's cautious dispatcher for the rest of the run
 * (Behavior 7), with its front_to_back option, so files are still read front
 * to back and the bounds still hold: the files not yet opened go to it, the
 * ones being read finish where they are, more gently, and every file the walk
 * finds after goes to it. A drive that recovers isn't promoted back.
 *
 * run.c calls the four group functions here; ssd.c has the dispatcher's. */
#include "scan/reader.h"

#include "ssdread/ssdread.h"
#include "tuner/tuner.h"

#include <unistd.h>

/* The most reads in flight the tuner may try: the internal SSD's rate stops
 * growing at about 16 (measured: 7.04 GB/s at 16, 7.02 at 64), so 64 leaves
 * room for a faster drive while keeping the open-files cap, max(4 x workers,
 * this), at 64 with 8 workers. */
#define HEALTHY_MAX_READS 64

/* hfile is one file given to the healthy reader. */
typedef struct {
	scan *s;
	scan_group *g;
	scan_file *f;
	scan_reading *r; /* from its open on; NULL before */
	bool changed;    /* its open found another file there */
} hfile;

int scan_workers(scan *s)
{
	return s->opt.workers > 0 ? s->opt.workers : ssdread_pcores();
}

/* --- ssdread's callbacks --------------------------------------------------- */

static int h_open(void *ctx, void *file, qerr *err)
{
	hfile *h = file;
	h->r = scan_reading_begin(h->s, h->f);
	int fd = scan_reading_open(h->r, &h->changed, err);
	if (fd < 0)
		return -1;
	int d = dup(fd); /* ssdread closes its own; the reading keeps fd for the after-read check */
	if (d < 0)
		return qerr_sys(err, errno, "dup", "a descriptor");
	return d;
}

static ssize_t h_read(void *ctx, void *file, int fd, void *buf, size_t n, uint64_t off, qerr *err)
{
	hfile *h = file;
	scan_reading_inflight(h->r, 1);
	ssize_t got = scan_reading_read_at(h->r, buf, n, (int64_t)off, err);
	scan_reading_inflight(h->r, -1);
	if (got > 0)
		scan_reading_count(h->r, got);
	return got;
}

static bool h_consume(void *ctx, void *file, const uint8_t *b, size_t n, uint64_t off)
{
	hfile *h = file;
	return scan_reading_feed(h->r, (int64_t)off, b, n);
}

static void h_finish(void *ctx, void *file, ssr_end how, const qerr *err)
{
	hfile *h = file;
	scan_group *g = h->g;
	if (h->r != NULL) {
		switch (how) {
		case SSR_DONE:
			scan_reading_finish(h->r, SCAN_END_COMPLETE, NULL);
			break;
		case SSR_FAIL_OPEN:
			scan_reading_finish(h->r, h->changed ? SCAN_END_CHANGED : SCAN_END_UNREADABLE, err);
			break;
		case SSR_FAIL_READ:
			scan_reading_finish(h->r, SCAN_END_UNREADABLE, err);
			break;
		case SSR_SHORT_READ:
			scan_reading_finish(h->r, SCAN_END_CHANGED, NULL);
			break;
		case SSR_DROPPED:
		case SSR_STOPPED:
			scan_reading_finish(h->r, SCAN_END_GIVEN_UP, NULL);
			break;
		}
	}
	free(h);
	atomic_fetch_sub(&g->pending, 1);
}

static void h_stall(void *ctx, void *file, const char *name, const char *details)
{
	scan_group *g = ctx;
	errlog_note(g->s->errs, "stall", name ? name : "?", details); /* the log only: never stdout or stderr */
}

/* Called under the reader's lock, while the file is surely open. */
static char *h_describe(void *ctx, void *file)
{
	hfile *h = file;
	return scan_file_path(h->s, h->f);
}

static char *h_show(void *ctx, void *file)
{
	hfile *h = file;
	return scan_show(h->s, h->f);
}

static void h_trouble(void *ctx, const char *why) { scan_group_trouble(ctx, why); }

static void h_read_done(void *ctx, int64_t start, int64_t end, size_t n)
{
	scan_group *g = ctx;
	tuner_record(g->h_tuner, (tuner_op){start - g->s->started, end - g->s->started, (int64_t)n});
}

/* --- the four group calls ------------------------------------------------ */

/* to_fallback moves g to the dispatcher, once; the caller holds g->h_mu. */
static void to_fallback(scan *s, scan_group *g)
{
	if (g->fallback)
		return;
	g->fallback = true;
	if (!g->d_started)
		dsp_start(s, g);
	if (g->rd == NULL)
		return;
	/* the files being read finish where they are, more gently, and aren't
	 * stalls any more when slow: the drive isn't healthy */
	ssdread_watch_stalls(g->rd, false);
	ssdread_set_target(g->rd, 4);
	void **back = NULL;
	size_t n = ssdread_take_queued(g->rd, &back);
	for (size_t i = 0; i < n; i++) {
		hfile *h = back[i];
		dsp_push(s, h->f);
		atomic_fetch_sub(&g->pending, 1); /* dsp_push counted it again */
		free(h);
	}
	free(back);
}

void ssd_start(scan *s, scan_group *g)
{
	pthread_mutex_lock(&g->h_mu);
	char *p = scan_group_problem(g);
	bool trouble = p[0] != 0;
	free(p);
	if (trouble || g->rd != NULL) {
		to_fallback(s, g);
		pthread_mutex_unlock(&g->h_mu);
		return;
	}
	ssdread_opts o = {
	    .workers = scan_workers(s),
	    .max_target = HEALTHY_MAX_READS,
	    .target = tuner_readers(g->h_tuner),
	    .read_size = s->opt.chunk > 0 ? (size_t)s->opt.chunk : 0,
	    .ctx = g,
	    .open = h_open,
	    .read = h_read,
	    .consume = h_consume,
	    .finish = h_finish,
	    .stall = h_stall,
	    .describe = h_describe,
	    .show = h_show,
	    .trouble = h_trouble,
	    .read_done = h_read_done,
	};
	const scan_hooks *h = scan_hooks_of(s);
	if (h != NULL && h->stall_ns > 0)
		o.stall_ns = h->stall_ns;
	g->rd = ssdread_new(&o);
	pthread_mutex_unlock(&g->h_mu);
}

void ssd_push(scan *s, scan_file *f)
{
	scan_group *g = f->group;
	pthread_mutex_lock(&g->h_mu);
	if (g->fallback || g->rd == NULL) {
		pthread_mutex_unlock(&g->h_mu);
		dsp_push(s, f);
		return;
	}
	hfile *h = xcalloc(1, sizeof *h);
	*h = (hfile){s, g, f, NULL, false};
	atomic_fetch_add(&g->pending, 1);
	ssdread_push(g->rd, h, (uint64_t)f->m.size);
	pthread_mutex_unlock(&g->h_mu);
}

/* ssd_idle waits until every file pushed to g is done with, by either
 * reader. */
void ssd_idle(scan *s, scan_group *g)
{
	while (atomic_load(&g->pending) > 0 && !scan_ctx_done(s) && !atomic_load(&s->abandoned))
		sleep_ns(10 * NS_MS);
}

/* ssd_finish: no more files for g; wait for both readers, unless a second
 * Ctrl-C said not to. */
void ssd_finish(scan *s, scan_group *g)
{
	pthread_mutex_lock(&g->h_mu);
	if (g->rd != NULL)
		ssdread_close_queue(g->rd);
	pthread_mutex_unlock(&g->h_mu);
	while (atomic_load(&g->pending) > 0 && !atomic_load(&s->abandoned)) {
		if (scan_ctx_done(s)) {
			pthread_mutex_lock(&g->h_mu);
			if (g->rd != NULL && !g->rd_stopped) {
				ssdread_stop(g->rd);
				g->rd_stopped = true;
			}
			pthread_mutex_unlock(&g->h_mu);
		}
		sleep_ns(10 * NS_MS);
	}
	if (g->d_started)
		dsp_finish(s, g);
}

/* healthy_tick is the control loop's, every 20 ms: the tuner's step (with
 * the shortfall of the interval just past), the stop, and the move to the
 * dispatcher when the drive shows trouble. */
void healthy_tick(scan *s, scan_group *g, int64_t now, bool near_end)
{
	pthread_mutex_lock(&g->h_mu);
	if (g->rd == NULL || g->fallback) {
		pthread_mutex_unlock(&g->h_mu);
		return;
	}
	char *p = scan_group_problem(g);
	bool trouble = p[0] != 0;
	free(p);
	if (trouble) {
		to_fallback(s, g);
		pthread_mutex_unlock(&g->h_mu);
		return;
	}
	if (scan_ctx_done(s) && !g->rd_stopped) {
		ssdread_stop(g->rd);
		g->rd_stopped = true;
	}
	ssr_short why = SSR_SHORT_NONE;
	bool short_ = ssdread_take_shortfall(g->rd, &why);
	g->last_short = short_ ? why : SSR_SHORT_NONE;
	tuner_probe pr = {.now = now - s->started, .starved = short_ || near_end, .wait = false};
	int n = tuner_step(g->h_tuner, pr);
	ssdread_set_target(g->rd, n);
	pthread_mutex_unlock(&g->h_mu);
}

/* healthy_init makes g's tuner and lock, at scan_ready. */
void healthy_init(scan *s, scan_group *g)
{
	pthread_mutex_init(&g->h_mu, NULL);
	tuner_config c = tuner_default_config();
	c.min_readers = 4;
	c.max_readers = HEALTHY_MAX_READS;
	int start = s->opt.readers > 0 ? s->opt.readers : 8;
	g->h_tuner = tuner_new(c, start, s->opt.fixed);
}

/* healthy_free stops and frees g's healthy reader, at scan_free. */
void healthy_free(scan_group *g)
{
	if (g->rd != NULL) {
		ssdread_stop(g->rd);
		ssdread_wait(g->rd);
		ssdread_free(g->rd);
		g->rd = NULL;
	}
	if (g->h_tuner != NULL) {
		tuner_free(g->h_tuner);
		g->h_tuner = NULL;
		pthread_mutex_destroy(&g->h_mu);
	}
}

/* healthy_view fills the display's v8 lines for g (Figure 3): false when
 * g isn't on the healthy reader. */
bool healthy_view(scan *s, scan_group *g, int64_t now, status_v8 *v, status_active_vec *files)
{
	pthread_mutex_lock(&g->h_mu);
	if (g->rd == NULL || g->fallback) {
		pthread_mutex_unlock(&g->h_mu);
		return false;
	}
	ssdread_stats st;
	ssdread_stats_get(g->rd, &st, 256);
	ssr_short last = g->last_short;
	tuner_get_status(g->h_tuner, now - s->started, &v->tuner);
	pthread_mutex_unlock(&g->h_mu);
	v->on = true;
	v->target = st.target;
	v->actual = st.actual;
	ssr_short sh = st.shortfall != SSR_SHORT_NONE ? st.shortfall : last;
	snprintf(v->shortfall, sizeof v->shortfall, "%s", sh != SSR_SHORT_NONE ? ssdread_short_name(sh) : "");
	v->read_size = (int64_t)st.read_size;
	v->open = st.open;
	v->open_cap = st.open_cap;
	v->workers = st.workers;
	v->pcores = s->opt.workers <= 0;
	if (g->busy_at > 0 && now > g->busy_at)
		v->busy = (double)(st.busy_ns - g->busy_ns) / (double)(now - g->busy_at) / (double)st.workers;
	g->busy_ns = st.busy_ns;
	g->busy_at = now;
	v->hold = (int64_t)st.hold_bytes;
	v->hold_cap = (int64_t)st.pool_bytes;
	v->stalls = st.stalls;
	v->stalled_now = st.stalled_now;
	v->own_rate_ok = rate_meter_rate(g->meter, now, &v->own_rate);
	/* the files, oldest-opened first, so a stall sits at the top */
	for (size_t i = 0; i < st.nfiles && files != NULL; i++) {
		status_active a = {0};
		status_set(&a.show, st.files[i].name);
		a.size = (int64_t)st.files[i].size;
		a.done = (int64_t)st.files[i].cursor;
		a.window = (int64_t)st.files[i].window_bytes;
		a.age = now - st.files[i].opened_mono;
		a.reading = st.files[i].window_bytes > st.files[i].held_bytes;
		vec_push(files, a);
	}
	ssdread_stats_free(&st);
	return true;
}
