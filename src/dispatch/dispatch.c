/* dispatch.c: qclone's SSD read dispatcher (spec qclone-v7.3 5.2.10, 5.7).
 * See dispatch.h for how it decides which read goes out next. */
#include "dispatch/internal.h"

/* --- files and regions ------------------------------------------------- */

void dispatch_file_init(dispatch_file *f, int64_t size, uint64_t key, uint64_t seq, void *data)
{
	memset(f, 0, sizeof *f);
	f->size = size;
	f->key = key;
	f->seq = seq;
	f->data = data;
	atomic_init(&f->done, 0);
	atomic_init(&f->reads, 0);
	atomic_init(&f->flying, 0);
	atomic_init(&f->slow_out, 0);
	atomic_init(&f->in_lane, false);
	atomic_init(&f->probing, 0);
	atomic_init(&f->ever_slow, false);
}

void dispatch_file_destroy(dispatch_file *f)
{
	if (f == NULL)
		return;
	for (size_t i = 0; i < f->nregions; i++) {
		vec_free(&f->regions[i]->todo);
		free(f->regions[i]);
	}
	free(f->regions);
	f->regions = NULL;
	f->nregions = 0;
}

void dispatch_file_add_done(dispatch_file *f, int64_t n) { atomic_fetch_add(&f->done, n); }

int64_t dispatch_file_done(dispatch_file *f) { return atomic_load(&f->done); }

bool dispatch_file_reading(dispatch_file *f) { return atomic_load(&f->reads) > 0; }

bool dispatch_file_in_slow_lane(dispatch_file *f) { return atomic_load(&f->in_lane); }

dispatch_region *const *dispatch_file_regions(dispatch_file *f, size_t *n)
{
	if (n)
		*n = f->nregions;
	return f->regions;
}

/* slow: a read of it is stuck now, or its last one took too long. */
static bool region_slow(dispatch_region *r) { return atomic_load(&r->stuck) > 0 || atomic_load(&r->last_slow); }

static bool exhausted(const dispatch_region *r) { return !r->zero && r->head == r->todo.n; }

bool dispatch_file_quarantined(dispatch_file *f)
{
	if (atomic_load(&f->in_lane))
		return false;
	bool slow = false;
	for (size_t i = 0; i < f->nregions; i++) {
		dispatch_region *r = f->regions[i];
		bool left = atomic_load(&r->left) > 0;
		if (region_slow(r) && (left || atomic_load(&r->stuck) > 0))
			slow = true;
		else if (left)
			return false; /* fresh or untried work left */
	}
	return slow;
}

bool dispatch_file_recovered(dispatch_file *f)
{
	return !dispatch_file_quarantined(f) && atomic_load(&f->ever_slow) && atomic_load(&f->flying) > 0;
}

dispatch_file *dispatch_region_file(dispatch_region *r) { return r->f; }

bool dispatch_region_exhausted(dispatch_region *r) { return exhausted(r); }

int64_t dispatch_region_left(dispatch_region *r) { return atomic_load(&r->left); }

int64_t dispatch_region_inflight(dispatch_region *r) { return atomic_load(&r->inflight); }

bool dispatch_region_next_off(dispatch_region *r, int64_t *off)
{
	if (r->head == r->todo.n) {
		*off = 0;
		return false;
	}
	*off = r->todo.v[r->head].off;
	return true;
}

int64_t dispatch_region_next_len(dispatch_region *r, int64_t c)
{
	if (r->head == r->todo.n)
		return 0;
	return QC_MIN(c, r->todo.v[r->head].len);
}

static int64_t total(const dispatch_span *s, size_t n)
{
	int64_t t = 0;
	for (size_t i = 0; i < n; i++)
		t += s[i].len;
	return t;
}

static int64_t todo_left(const dispatch_region *r) { return total(r->todo.v + r->head, r->todo.n - r->head); }

static dispatch_job region_next(dispatch_region *r, int64_t chunk)
{
	if (r->zero) {
		r->zero = false;
		return (dispatch_job){.f = r->f, .r = r};
	}
	dispatch_span *g = &r->todo.v[r->head];
	int64_t n = QC_MIN(chunk, g->len);
	dispatch_job j = {.f = r->f, .r = r, .off = g->off, .n = n};
	g->off += n;
	g->len -= n;
	if (g->len == 0)
		r->head++;
	return j;
}

static bool slow_region(dispatch_region *r) { return !exhausted(r) && region_slow(r); }
static bool fresh_region(dispatch_region *r)
{
	return !exhausted(r) && atomic_load(&r->proven) && !region_slow(r);
}

bool dispatch_region_fresh(dispatch_region *r) { return fresh_region(r); }
bool dispatch_region_slow(dispatch_region *r) { return slow_region(r); }

/* untried: no read of it has come back, and none is out now. */
static bool untried(dispatch_region *r)
{
	return !exhausted(r) && !atomic_load(&r->proven) && atomic_load(&r->inflight) == 0 &&
	       atomic_load(&r->stuck) == 0;
}

/* front_region is f's first region with work left (front_to_back: the only
 * one whose reads may go out). The dispatcher's own. */
static dispatch_region *front_region(dispatch_file *f)
{
	while (f->front < f->nregions && exhausted(f->regions[f->front]))
		f->front++;
	return f->front < f->nregions ? f->regions[f->front] : NULL;
}

/* --- options, setup ---------------------------------------------------- */

void dispatch_options_with_slow_tuner(dispatch_options *o, tuner_config c)
{
	o->slow_tuner_set = true;
	o->slow_tuner = c;
}

tuner_config dispatch_slow_tuner_config(int max)
{
	return (tuner_config){
	    .min_readers = 1,
	    .max_readers = max,
	    .step = 4,
	    .window = 3 * NS_S,
	    .max_window = 30 * NS_S,
	    .min_ops = 20,
	    .settle = 2 * NS_S,
	    .gain = 0.05,
	    .recheck = 60 * NS_S,
	};
}

int64_t dispatch_reserve(int64_t q) { return QC_MIN((int64_t)DISPATCH_PROBE_RESERVE, q / 2); }

/* commandChunk is the chunk size when none is set: the largest read the
 * source disks take in one command, so each read is one command and Q counts
 * what the drive counts. (On a bridge that takes 64 KiB, a 256 KiB read is
 * four commands, so 32 reads would be 128 commands for a drive that holds 32;
 * the rest wait in macOS, and a fresh read waiting behind slow ones takes as
 * long as they do.) At most 256 KiB, in whole 4 KiB, and at least 16 KiB. */
static int64_t command_chunk(int64_t most, int *how)
{
	if (most <= 0) {
		*how = HOW_DEFAULT;
		return DISPATCH_DEFAULT_CHUNK;
	}
	*how = HOW_DISK;
	return QC_MIN(QC_MAX(most & ~((int64_t)(4 << 10) - 1), (int64_t)(16 << 10)), (int64_t)DISPATCH_DEFAULT_CHUNK);
}

static void notify_poke(void *ctx) { dispatch_poke(ctx); }

dispatch *dispatch_new(const dispatch_caller *c, const dispatch_ahead *ahead, dispatch_options opt, int64_t start)
{
	if (opt.tuner.max_readers < 1)
		opt.tuner = tuner_default_config();
	if (opt.region_size <= 0)
		opt.region_size = DISPATCH_DEFAULT_REGION;
	if (opt.queue > DISPATCH_MAX_QUEUE)
		opt.queue = DISPATCH_MAX_QUEUE;
	if (opt.slow_lane < 0)
		opt.slow_lane = 0;
	if (opt.max_open <= 0)
		opt.max_open = DISPATCH_MAX_OPEN_FILES;
	dispatch *d = xcalloc(1, sizeof *d);
	d->opt = opt;
	d->c = *c;
	if (ahead)
		d->ahead = *ahead;
	d->start = start;
	d->tuner = tuner_new(opt.tuner, opt.readers, opt.fixed);
	d->stuck_after = opt.stuck_after > 0 ? opt.stuck_after : DISPATCH_DEFAULT_STUCK_AFTER;
	d->stall_line = opt.stall_line > 0 ? opt.stall_line : DISPATCH_DEFAULT_STALL_LINE;
	d->front_window = opt.front_window > 0 ? opt.front_window : DISPATCH_FRONT_WINDOW;
	pthread_mutex_init(&d->ev_mu, NULL);
	pthread_cond_init(&d->ev_c, NULL);
	stop_init(&d->own_stop);
	d->stop = &d->own_stop;
	d->workers = xcalloc(DISPATCH_MAX_QUEUE, sizeof *d->workers);
	for (int i = 0; i < DISPATCH_MAX_QUEUE; i++) {
		pthread_mutex_init(&d->workers[i].mu, NULL);
		pthread_cond_init(&d->workers[i].reply_c, NULL);
		d->workers[i].start = -1;
	}
	dispatch_gate_init(&d->gate, 0);
	if (!opt.no_lanes && !opt.fixed && !opt.slow_fixed) {
		int s = opt.slow_lane;
		if (s < 1)
			s = 4;
		tuner_config cfg = opt.slow_tuner_set ? opt.slow_tuner : dispatch_slow_tuner_config(DISPATCH_MAX_QUEUE);
		d->slow_tuner = tuner_new(cfg, s, false);
	}
	dispatch_queue_init(&d->q, opt.window);
	d->q.notify = notify_poke;
	d->q.notify_ctx = d;
	if (opt.no_lanes)
		dispatch_set_queue(d, tuner_readers(d->tuner), "set");
	else if (opt.queue > 0)
		dispatch_set_queue(d, opt.queue, "set");
	else
		dispatch_set_queue(d, DISPATCH_DEFAULT_QUEUE, "default"); /* until measured */
	if (opt.chunk > 0) {
		atomic_store(&d->chunk, opt.chunk);
		atomic_store(&d->chunk_how, HOW_SET);
	} else {
		int how;
		atomic_store(&d->chunk, command_chunk(opt.max_read, &how));
		atomic_store(&d->chunk_how, how);
	}
	d->split_can_hide = true;
	if (devstat_source_ok(&opt.source_stats)) {
		devstat_info info = devstat_source_info(&opt.source_stats);
		d->split_can_hide = dispatch_split_can_hide(info.interconnect);
	}
	return d;
}

void dispatch_free(dispatch *d)
{
	if (d == NULL)
		return;
	tuner_free(d->tuner);
	tuner_free(d->slow_tuner);
	dispatch_gate_destroy(&d->gate);
	dispatch_queue_destroy(&d->q);
	pthread_mutex_destroy(&d->ev_mu);
	pthread_cond_destroy(&d->ev_c);
	for (int i = 0; i < DISPATCH_MAX_QUEUE; i++) {
		pthread_mutex_destroy(&d->workers[i].mu);
		pthread_cond_destroy(&d->workers[i].reply_c);
	}
	free(d->workers);
	vec_free(&d->lane);
	stop_destroy(&d->own_stop);
	free(d);
}

dispatch_queue *dispatch_get_queue(dispatch *d) { return &d->q; }

int64_t dispatch_chunk(dispatch *d) { return atomic_load(&d->chunk); }

int64_t dispatch_since(dispatch *d, int64_t t) { return t - d->start; }

static const char *how_text(int how)
{
	switch (how) {
	case HOW_SET:
		return "set";
	case HOW_DEFAULT:
		return "default";
	case HOW_MEASURED:
		return "measured";
	case HOW_DISK:
		return "disk";
	}
	return "";
}

static int how_of(const char *s)
{
	if (strcmp(s, "set") == 0)
		return HOW_SET;
	if (strcmp(s, "default") == 0)
		return HOW_DEFAULT;
	if (strcmp(s, "measured") == 0)
		return HOW_MEASURED;
	qc_fatal("dispatch_set_queue: how %s", s);
}

/* --- split reads ------------------------------------------------------- */

#define SPLIT_WINDOW (2 * NS_S) /* what measure_split measures over */
#define SPLIT_READS 16          /* the fewest reads that make a measurement */

void dispatch_count_read(dispatch *d, int64_t n)
{
	atomic_fetch_add(&d->read_calls, 1);
	atomic_fetch_add(&d->read_call_b, n);
}

/* measure_split checks, from the source disk's own counters, that each read
 * is one command, for when the disk doesn't publish its limit (command_chunk
 * found none, or one larger than what something below actually sends). Over
 * each window: if the disk counted half again as many read ops as were made,
 * and as many bytes give or take a fifth (so the traffic is ours), the reads
 * are being cut up, and the chunk shrinks to the size of the ops: the largest
 * power of two at most 1.25 times their average, at least 16 KiB. It only
 * shrinks, and leaves a chunk set by --chunk alone.
 *
 * A limit the disk published is left alone too when nothing can sit between
 * it and the Mac (dispatch_split_can_hide): there the counters can't show a
 * bridge cutting reads up, only other traffic. On a Mac's internal SSD (Apple
 * Fabric) the system's own reads, and the metadata reads of opening many
 * small files, passed the test, and the chunk fell from 256 KiB to 16 KiB for
 * the rest of the run (a Photos library copy, December 16th, 2026). */
bool dispatch_split_can_hide(const char *interconnect)
{
	if (interconnect == NULL)
		return true;
	return strcmp(interconnect, "Apple Fabric") != 0 && strcmp(interconnect, "PCI-Express") != 0 &&
	       strcmp(interconnect, "PCI") != 0;
}

static void measure_split(dispatch *d, int64_t now)
{
	if (!devstat_source_ok(&d->opt.source_stats) || atomic_load(&d->chunk_how) == HOW_SET)
		return;
	if (atomic_load(&d->chunk_how) == HOW_DISK && !d->split_can_hide)
		return;
	int64_t at = now - d->start + 1;
	if (d->split.at != 0 && at - d->split.at < SPLIT_WINDOW)
		return;
	devstat_stats st;
	if (devstat_source_stats(&d->opt.source_stats, &st, NULL) != 0)
		return;
	split_sample prev = d->split;
	d->split = (split_sample){
	    .at = at, .disk = st, .calls = atomic_load(&d->read_calls), .bytes = atomic_load(&d->read_call_b)};
	if (prev.at == 0 || st.read_ops < prev.disk.read_ops || st.read_bytes < prev.disk.read_bytes)
		return;
	int64_t n = d->split.calls - prev.calls, b = d->split.bytes - prev.bytes;
	int64_t ops = (int64_t)(st.read_ops - prev.disk.read_ops), db = (int64_t)(st.read_bytes - prev.disk.read_bytes);
	if (n < SPLIT_READS || ops < n * 3 / 2 || b <= 0 || db < b * 4 / 5 || db > b * 5 / 4)
		return;
	int64_t size = 16 << 10;
	while (size * 2 <= db * 5 / 4 / ops)
		size *= 2;
	if (size < atomic_load(&d->chunk)) {
		atomic_store(&d->chunk, size);
		atomic_store(&d->chunk_how, HOW_MEASURED);
	}
}

/* --- starting files ---------------------------------------------------- */

/* breadth_first lists 0..n-1 in a breadth-first descent: the start, then the
 * middle, then the quarters, and so on, so the first few tries sample a whole
 * file before any part of it is looked at closely. */
void dispatch_breadth_first(int n, int *order)
{
	if (n <= 0)
		return;
	int k = 0;
	order[k++] = 0;
	bool *seen = xcalloc((size_t)n, sizeof *seen);
	seen[0] = true;
	typedef struct {
		int lo, hi;
	} span;
	VEC(span) queue = {0};
	size_t qh = 0;
	vec_push(&queue, ((span){0, n}));
	while (qh < queue.n) {
		int lo = queue.v[qh].lo, hi = queue.v[qh].hi;
		qh++;
		if (hi - lo < 2)
			continue;
		int mid = (lo + hi) / 2;
		if (!seen[mid]) {
			seen[mid] = true;
			order[k++] = mid;
		}
		vec_push(&queue, ((span){lo, mid}));
		vec_push(&queue, ((span){mid, hi}));
	}
	vec_free(&queue);
	free(seen);
}

static dispatch_region *new_region(dispatch_file *f, int64_t index)
{
	dispatch_region *r = xcalloc(1, sizeof *r);
	r->f = f;
	r->index = index;
	return r;
}

region_vec dispatch_start_file(dispatch *d, dispatch_file *f)
{
	dispatch_spans todo = {0};
	d->c.start(d->c.ctx, f, &todo);
	region_vec rs = {0};
	if (total(todo.v, todo.n) == 0) {
		dispatch_region *r = new_region(f, 0);
		r->zero = true;
		vec_push(&rs, r);
	} else {
		int64_t size = d->opt.region_size;
		for (size_t k = 0; k < todo.n; k++) {
			dispatch_span g = todo.v[k];
			for (int64_t off = g.off, end = g.off + g.len; off < end;) {
				int64_t i = off / size;
				int64_t stop = QC_MIN((i + 1) * size, end);
				dispatch_region *r = NULL;
				/* todo is sorted, so i's region is the last one made; the
				 * search is for a caller that sent its spans out of order. */
				for (size_t m = rs.n; m-- > 0;)
					if (rs.v[m]->index == i) {
						r = rs.v[m];
						break;
					}
				if (r == NULL) {
					r = new_region(f, i);
					vec_push(&rs, r); /* in offset order: todo is sorted */
				}
				vec_push(&r->todo, ((dispatch_span){off, stop - off}));
				off = stop;
			}
		}
		if (d->opt.front_to_back) {
			/* Front to back: tries go in offset order too. */
			for (size_t k = 0; k < rs.n; k++)
				rs.v[k]->rank = (int)k;
		} else {
			int *order = xmalloc(rs.n * sizeof *order);
			dispatch_breadth_first((int)rs.n, order);
			for (size_t k = 0; k < rs.n; k++)
				rs.v[order[k]]->rank = (int)k;
			free(order);
		}
		for (size_t k = 0; k < rs.n; k++)
			atomic_store(&rs.v[k]->left, todo_left(rs.v[k]));
	}
	vec_free(&todo);
	f->regions_left = rs.n;
	d->files_open++;
	atomic_store(&d->open_now, d->files_open);
	f->regions = xmalloc(rs.n * sizeof *f->regions);
	memcpy(f->regions, rs.v, rs.n * sizeof *f->regions);
	f->nregions = rs.n;
	f->front = 0;
	d->c.started(d->c.ctx, f);
	return rs;
}

static void open_append(region_vec *open, region_vec rs)
{
	vec_reserve(open, open->n + rs.n);
	memcpy(open->v + open->n, rs.v, rs.n * sizeof *rs.v);
	open->n += rs.n;
}

/* --- events ------------------------------------------------------------ */

void dispatch_poke(dispatch *d)
{
	/* The flag is set before the lock, and cleared by the dispatcher under
	 * it, so a poke is never lost: one that finds it set needs no signal. */
	if (!atomic_exchange(&d->ev_pending, true)) {
		pthread_mutex_lock(&d->ev_mu);
		pthread_cond_signal(&d->ev_c);
		pthread_mutex_unlock(&d->ev_mu);
	}
}

void dispatch_wait_event(dispatch *d, int64_t ns)
{
	pthread_mutex_lock(&d->ev_mu);
	if (!atomic_load(&d->ev_pending) && !stop_done(d->stop))
		cond_wait_ns(&d->ev_c, &d->ev_mu, ns);
	atomic_store(&d->ev_pending, false);
	pthread_mutex_unlock(&d->ev_mu);
}

/* --- choosing ---------------------------------------------------------- */

/* eligible applies front_to_back's rules and opt.eligible to r's next read. */
static bool eligible(dispatch *d, dispatch_region *r)
{
	if (r->zero)
		return true;
	if (d->opt.front_to_back) {
		dispatch_file *f = r->f;
		if (front_region(f) != r)
			return d->c.gone(d->c.ctx, f); /* a gone file's reads are dropped: any order */
		int64_t off;
		if (dispatch_region_next_off(r, &off)) {
			int64_t c = atomic_load(&d->chunk);
			int64_t cur = d->c.cursor ? d->c.cursor(d->c.ctx, f) : 0;
			if (off + dispatch_region_next_len(r, c) > cur + d->front_window * c && !d->c.gone(d->c.ctx, f)) {
				atomic_fetch_add(&d->ineligible, 1);
				return false;
			}
		}
	}
	if (d->opt.eligible == NULL)
		return true;
	if (d->opt.eligible(d->opt.eligible_ctx, r, dispatch_region_next_len(r, atomic_load(&d->chunk))))
		return true;
	atomic_fetch_add(&d->ineligible, 1);
	return false;
}

typedef bool (*region_pred)(dispatch *d, dispatch_region *r);

/* The lanes' tests, narrowed to regions whose next read is eligible where Go
 * did (Dispatcher.and). */
static bool pred_fresh(dispatch *d, dispatch_region *r) { return fresh_region(r) && eligible(d, r); }
static bool pred_slow(dispatch *d, dispatch_region *r) { return slow_region(r); }
/* pred_untried_left: something is left to explore. Front to back, only a
 * file's front region can be explored now; the rest waits behind it. */
static bool pred_untried_left(dispatch *d, dispatch_region *r)
{
	return untried(r) && (!d->opt.front_to_back || front_region(r->f) == r);
}

/* choose returns the next open region, in turn, that ok accepts. */
static dispatch_region *choose(dispatch *d, region_vec *open, region_pred ok)
{
	for (size_t i = 0; i < open->n; i++) {
		size_t k = (d->rr + i) % open->n;
		if (ok(d, open->v[k])) {
			d->rr = k + 1;
			return open->v[k];
		}
	}
	return NULL;
}

/* stick counts one more read of r as stuck. */
static void stick(dispatch *d, dispatch_region *r)
{
	atomic_store(&r->f->ever_slow, true);
	atomic_fetch_add(&r->stuck, 1);
	int64_t n = atomic_fetch_add(&d->stuck, 1) + 1;
	for (;;) {
		int64_t p = atomic_load(&d->peak_stuck);
		if (n <= p || atomic_compare_exchange_weak(&d->peak_stuck, &p, n))
			break;
	}
	dispatch_poke(d);
}

/* unstick counts one read of r as no longer stuck: it ended. */
static void unstick(dispatch *d, dispatch_region *r)
{
	atomic_fetch_sub(&r->stuck, 1);
	atomic_fetch_sub(&d->stuck, 1);
	dispatch_poke(d);
}

/* drop_from_lane takes f out of the slow lane: the dispatcher is done with it
 * (Go's laneRegion dropped it at its next turn; here the file may be freed
 * once released, so the lane mustn't keep it). */
static void drop_from_lane(dispatch *d, dispatch_file *f)
{
	for (size_t i = 0; i < d->lane.n; i++)
		if (d->lane.v[i] == f) {
			memmove(d->lane.v + i, d->lane.v + i + 1, (d->lane.n - i - 1) * sizeof *d->lane.v);
			d->lane.n--;
			atomic_store(&f->in_lane, false);
			return;
		}
}

/* take cuts r's next chunk and hands it out in lane. */
static dispatch_job take(dispatch *d, region_vec *open, dispatch_region *r, int lane)
{
	dispatch_job j = region_next(r, atomic_load(&d->chunk));
	j.lane = lane;
	atomic_store(&r->left, todo_left(r));
	dispatch_file *f = r->f;
	d->c.ref(d->c.ctx, f);
	atomic_fetch_add(&f->reads, 1);
	if (lane == DISPATCH_LANE_FLY)
		atomic_fetch_add(&f->flying, 1);
	atomic_fetch_add(&r->inflight, 1);
	atomic_fetch_add(&d->in_lane[lane], 1);
	switch (lane) {
	case DISPATCH_LANE_SLOW:
		stick(d, r);
		atomic_fetch_add(&f->slow_out, 1);
		break;
	case DISPATCH_LANE_PROBE: {
		atomic_fetch_add(&f->probing, 1);
		int64_t zero = 0; /* the first probe starts the first pass */
		atomic_compare_exchange_strong(&d->sweep_from, &zero, mono_ns() - d->start + 1);
		break;
	}
	}
	if (exhausted(r) || d->c.gone(d->c.ctx, f)) {
		for (size_t k = 0; k < open->n; k++)
			if (open->v[k] == r) {
				memmove(open->v + k, open->v + k + 1, (open->n - k - 1) * sizeof *open->v);
				open->n--;
				break;
			}
		if (--f->regions_left == 0) {
			d->files_open--;
			atomic_store(&d->open_now, d->files_open);
			drop_from_lane(d, f);
			d->c.release(d->c.ctx, f);
		}
	}
	return j;
}

/* lane_of is the lane a read of r counts in when it goes out ahead of the
 * lanes (the ordered writer's next region). */
static int lane_of(dispatch_region *r)
{
	if (fresh_region(r))
		return DISPATCH_LANE_FLY;
	if (slow_region(r))
		return DISPATCH_LANE_SLOW;
	return DISPATCH_LANE_TRY;
}

/* nextProbe picks a slow region to read again: the one whose verdict is
 * oldest, with no read of it out now, in a file with no other probe out. A
 * probe is judged like any read, so a region found slow while the drive was
 * busy, or that reads fast now, turns fresh. Its bytes are used like every
 * read's, so probing costs no bytes. */
static dispatch_region *next_probe(dispatch *d, region_vec *open)
{
	dispatch_region *best = NULL;
	for (size_t i = 0; i < open->n; i++) {
		dispatch_region *r = open->v[i];
		if (atomic_load(&r->inflight) == 0 && atomic_load(&r->f->probing) == 0 && slow_region(r) &&
		    (best == NULL || atomic_load(&r->judged) < atomic_load(&best->judged)) && eligible(d, r))
			best = r;
	}
	return best;
}

static bool slow_work(dispatch_file *f)
{
	for (size_t i = 0; i < f->nregions; i++)
		if (slow_region(f->regions[i]))
			return true;
	return false;
}

/* bytes_left is how much of f is still to be done. */
int64_t dispatch_bytes_left(dispatch_file *f) { return f->size - atomic_load(&f->done); }

/* slow_chunk returns a region of f with slow work to hand out, or NULL. */
static dispatch_region *slow_chunk(dispatch *d, dispatch_file *f)
{
	for (size_t i = 0; i < f->nregions; i++) {
		dispatch_region *g = f->regions[i];
		if (slow_region(g) && eligible(d, g))
			return g;
	}
	return NULL;
}

/* lane_region picks the slow lane's next read. The lane holds up to R slow
 * files, chosen by fewest bytes left, and each keeps its place until it has
 * no slow work left, so files get finished rather than all read a little.
 * Every other slow file is paused. Each file in the lane gets one read at a
 * time; only when fewer than R files have slow work does one get more, so the
 * lane stays full to the end. */
dispatch_region *dispatch_lane_region(dispatch *d, region_vec *open, int64_t r)
{
	size_t keep = 0;
	for (size_t i = 0; i < d->lane.n; i++) {
		dispatch_file *f = d->lane.v[i];
		if (slow_work(f))
			d->lane.v[keep++] = f;
		else
			atomic_store(&f->in_lane, false);
	}
	d->lane.n = keep;
	if ((int64_t)d->lane.n > r) {
		/* The lane shrank (R measured lower, or filling ended): keep the
		 * files nearest done. A stable insertion sort, as sort.SliceStable. */
		for (size_t i = 1; i < d->lane.n; i++) {
			dispatch_file *f = d->lane.v[i];
			int64_t b = dispatch_bytes_left(f);
			size_t j = i;
			while (j > 0 && b < dispatch_bytes_left(d->lane.v[j - 1])) {
				d->lane.v[j] = d->lane.v[j - 1];
				j--;
			}
			d->lane.v[j] = f;
		}
		for (size_t i = (size_t)(r < 0 ? 0 : r); i < d->lane.n; i++)
			atomic_store(&d->lane.v[i]->in_lane, false);
		d->lane.n = (size_t)(r < 0 ? 0 : r);
	}
	while ((int64_t)d->lane.n < r) {
		dispatch_file *best = NULL;
		for (size_t i = 0; i < open->n; i++) {
			dispatch_region *g = open->v[i];
			dispatch_file *f = g->f;
			if (!atomic_load(&f->in_lane) && slow_region(g) &&
			    (best == NULL || dispatch_bytes_left(f) < dispatch_bytes_left(best)))
				best = f;
		}
		if (best == NULL)
			break;
		atomic_store(&best->in_lane, true);
		vec_push(&d->lane, best);
	}
	for (size_t i = 0; i < d->lane.n; i++) {
		dispatch_file *f = d->lane.v[i];
		if (atomic_load(&f->slow_out) == 0) {
			dispatch_region *g = slow_chunk(d, f);
			if (g)
				return g;
		}
	}
	if ((int64_t)d->lane.n < r) {
		for (size_t i = 0; i < d->lane.n; i++) {
			dispatch_region *g = slow_chunk(d, d->lane.v[i]);
			if (g)
				return g;
		}
	}
	return NULL;
}

/* next_try picks a region nobody has read yet, breadth first across files
 * and within them: every open file's first region, then a new file's, then
 * the next level down in the open files (their middles, then their quarters,
 * ...). A region gets one try at a time. New files open while fewer than
 * max_open are open. (Front to back, a file's ranks are its regions' order,
 * and only its front region is eligible.) */
static dispatch_region *next_try(dispatch *d, region_vec *open, bool *walk_done)
{
	dispatch_region *best = NULL;
	for (size_t i = 0; i < open->n; i++) {
		dispatch_region *r = open->v[i];
		if (untried(r) && (best == NULL || r->rank < best->rank) && eligible(d, r)) {
			best = r;
			if (r->rank == 0)
				break;
		}
	}
	if ((best == NULL || best->rank > 0) && !*walk_done && d->files_open < d->opt.max_open) {
		bool done;
		dispatch_file *f = dispatch_queue_try_pop(&d->q, mono_ns(), &done);
		if (f) {
			region_vec rs = dispatch_start_file(d, f);
			open_append(open, rs);
			dispatch_region *first = rs.v[0];
			vec_free(&rs);
			if (eligible(d, first))
				return first;
			return best;
		}
		*walk_done = done;
	}
	return best;
}

/* pick_in_order reads the way rclone does, to compare: up to W files at
 * once, each read one chunk at a time from start to end, in the walk's order. */
static bool pick_in_order(dispatch *d, region_vec *open, bool *walk_done, dispatch_job *out)
{
	u64map busy;
	u64map_init(&busy);
	bool got = false;
	for (size_t i = 0; i < open->n; i++) {
		dispatch_region *r = open->v[i];
		uint64_t key = (uint64_t)(uintptr_t)r->f;
		bool seen;
		u64map_get(&busy, key, &seen);
		if (seen)
			continue;
		u64map_put(&busy, key, r->f);
		if (atomic_load(&r->inflight) == 0 && !exhausted(r) && eligible(d, r)) {
			*out = take(d, open, r, DISPATCH_LANE_FLY);
			got = true;
			break;
		}
	}
	u64map_free(&busy);
	if (got)
		return true;
	if (!*walk_done && d->files_open < (int)atomic_load(&d->flying) && d->files_open < d->opt.max_open) {
		bool done;
		dispatch_file *f = dispatch_queue_try_pop(&d->q, mono_ns(), &done);
		if (f) {
			region_vec rs = dispatch_start_file(d, f);
			open_append(open, rs);
			dispatch_region *first = rs.v[0];
			vec_free(&rs);
			if (eligible(d, first)) {
				*out = take(d, open, first, DISPATCH_LANE_FLY);
				return true;
			}
			return false;
		}
		*walk_done = done;
	}
	return false;
}

/* pick chooses the next chunk for a worker that's ready, within Q reads in
 * flight, in this order:
 *
 *  1. The slow lane: while fewer than R slow reads are out, the next slow
 *     chunk of a file in the lane (lane_region). These R slots are kept for
 *     slow work whenever there is any.
 *  2. Flying reads: while fewer than W are out, a fresh region's next chunk.
 *     While fresh work waits, nothing else goes out ahead of it.
 *  3. With no fresh work: a try, the first read of a region nobody has read
 *     yet, breadth first (next_try).
 *  4. With nothing to try: a probe, a slow region read again to see whether
 *     it's still slow, stalest verdict first (next_probe); at most the
 *     reserve's 8 at once. Once slow work fills the queue, probes come
 *     before it.
 *
 * Flying reads, tries and probes share the Q - R slots the slow lane doesn't
 * keep (all Q when there's no slow work), and those slots stay theirs while
 * anything is left to explore, even when there's nothing to try this moment. A
 * try that turns out slow keeps its slot until its read is done; its file then
 * waits in quarantine. Once the whole source has been explored and nothing is
 * fresh, slow work fills the queue, but probes come first on the reserve's 8
 * slots, so probing never stops: a verdict is one read at one moment, and a
 * region judged slow may read fast now. With no slow lane (R = 0), slow work
 * fills the queue that way whenever there's nothing else to do. */
bool dispatch_pick(dispatch *d, region_vec *open, bool *walk_done, dispatch_job *out)
{
	int64_t in_fly = atomic_load(&d->in_lane[DISPATCH_LANE_FLY]);
	int64_t in_slow = atomic_load(&d->in_lane[DISPATCH_LANE_SLOW]);
	int64_t in_try = atomic_load(&d->in_lane[DISPATCH_LANE_TRY]);
	int64_t in_probe = atomic_load(&d->in_lane[DISPATCH_LANE_PROBE]);
	int64_t q = atomic_load(&d->queue);
	if (in_fly + in_slow + in_try + in_probe >= q)
		return false;
	if (d->opt.no_lanes)
		return pick_in_order(d, open, walk_done, out);
	if (d->ahead.ahead) {
		/* Destination order wins: the writer's next bytes go ahead of every
		 * lane, and the rest is read ahead only while the buffer has room. */
		int64_t c = atomic_load(&d->chunk);
		bool room = false;
		dispatch_region *h = d->ahead.ahead(d->ahead.ctx, c, (in_fly + in_slow + in_try + in_probe) * c, &room);
		if (h) {
			*out = take(d, open, h, lane_of(h));
			return true;
		}
		if (!room)
			return false;
	}
	int64_t r = atomic_load(&d->slow_lane), keep = dispatch_reserve(q);
	dispatch_region *fresh = choose(d, open, pred_fresh);
	bool fill = false;
	if (fresh == NULL && in_fly == 0 && in_try == 0) {
		bool untried_left = choose(d, open, pred_untried_left) != NULL;
		bool explorable = untried_left || !*walk_done;                                  /* more to look at, now or later */
		bool now = untried_left || (!*walk_done && d->files_open < d->opt.max_open); /* more to look at now */
		fill = !explorable || (r == 0 && !now);
	}
	atomic_store(&d->filling, fill);
	int64_t slots = r; /* the slow lane's */
	if (fill) {
		/* The reserve's slots go to probes first. What they can't use
		 * (nothing left to probe that hasn't a read out) slow work may
		 * have, so no slot sits idle at the end of a run; a probe that
		 * turns up waits only for the next read to finish. */
		if (in_probe < keep) {
			dispatch_region *p = next_probe(d, open);
			if (p) {
				*out = take(d, open, p, DISPATCH_LANE_PROBE);
				return true;
			}
		}
		slots = q - in_probe;
	}
	if (in_slow < slots) {
		dispatch_region *s = dispatch_lane_region(d, open, slots);
		if (s) {
			*out = take(d, open, s, DISPATCH_LANE_SLOW);
			return true;
		}
	}
	int64_t room = q;
	if (fill || choose(d, open, pred_slow) != NULL)
		room = q - slots;
	if (in_fly + in_try + in_probe >= room)
		return false;
	if (fresh) {
		if (in_fly < atomic_load(&d->flying)) {
			*out = take(d, open, fresh, DISPATCH_LANE_FLY);
			return true;
		}
		return false;
	}
	dispatch_region *t = next_try(d, open, walk_done);
	if (t) {
		*out = take(d, open, t, DISPATCH_LANE_TRY);
		return true;
	}
	if (in_probe < keep) {
		dispatch_region *p = next_probe(d, open);
		if (p) {
			*out = take(d, open, p, DISPATCH_LANE_PROBE);
			return true;
		}
	}
	return false;
}

/* note records, for the tuners and the display, whether each lane could be
 * kept full and how many slow regions wait. */
static void set_short(_Atomic int64_t *a, bool short_, int64_t now)
{
	if (!short_)
		atomic_store(a, 0);
	else if (atomic_load(a) == 0)
		atomic_store(a, now);
}

static void note(dispatch *d, region_vec *open)
{
	int64_t now = mono_ns() - d->start + 1;
	int64_t from = atomic_load(&d->sweep_from);
	bool fresh = false;
	int64_t slow = 0, again = 0;
	for (size_t i = 0; i < open->n; i++) {
		dispatch_region *r = open->v[i];
		if (fresh_region(r)) {
			fresh = true;
		} else if (slow_region(r)) {
			slow++;
			if (from != 0 && atomic_load(&r->judged) >= from)
				again++;
		}
	}
	atomic_store(&d->quarantine, slow);
	/* A pass of the probes ends when every slow region has been judged again
	 * since it began, by a probe or by the slow lane. */
	if (from != 0 && slow > 0 && again == slow) {
		atomic_fetch_add(&d->sweeps, 1);
		atomic_store(&d->sweep_from, now);
		again = 0;
	}
	atomic_store(&d->sweep_done, again);
	atomic_store(&d->sweep_of, slow);
	set_short(&d->fly_short, !fresh && atomic_load(&d->in_lane[DISPATCH_LANE_FLY]) < atomic_load(&d->flying), now);
	set_short(&d->slow_short, slow == 0 || atomic_load(&d->filling), now);
}

/* --- the queue length -------------------------------------------------- */

void dispatch_set_queue(dispatch *d, int q, const char *how)
{
	q = QC_MAX(1, QC_MIN(q, DISPATCH_MAX_QUEUE));
	atomic_store(&d->queue, q);
	atomic_store(&d->queue_how, how_of(how));
	dispatch_gate_set_limit(&d->gate, q);
	tuner_set_max(d->tuner, QC_MIN(d->opt.tuner.max_readers, q));
	atomic_store(&d->flying, tuner_readers(d->tuner));
	int rmax = q - (int)dispatch_reserve(q);
	if (d->opt.no_lanes || q < 2) {
		atomic_store(&d->slow_on, false);
		atomic_store(&d->slow_lane, 0);
	} else if (d->slow_tuner == NULL) {
		atomic_store(&d->slow_on, false);
		atomic_store(&d->slow_lane, QC_MIN(d->opt.slow_lane, rmax));
	} else {
		tuner_set_max(d->slow_tuner, rmax);
		atomic_store(&d->slow_on, true);
		atomic_store(&d->slow_lane, tuner_readers(d->slow_tuner));
	}
	dispatch_poke(d);
}

tuner *dispatch_slow_tuner(dispatch *d) { return d->slow_tuner; }

/* --- reads in flight --------------------------------------------------- */

/* round_ms is Go's Duration.Round(time.Millisecond): halves away from zero. */
static int64_t round_ms(int64_t d)
{
	int64_t m = NS_MS;
	if (d < 0) {
		int64_t r = -d % m;
		return r + r < m ? d + r : d - (m - r);
	}
	int64_t r = d % m;
	return r + r < m ? d - r : d + (m - r);
}

/* go_duration writes Go's Duration.String of d rounded to the millisecond:
 * "523ms", "1.234s", "2m3.5s", "1h0m0s". */
void dispatch_go_duration(char out[48], int64_t d)
{
	d = round_ms(d);
	if (d == 0) {
		snprintf(out, 48, "0s");
		return;
	}
	const char *sign = "";
	uint64_t u = (uint64_t)d;
	if (d < 0) {
		sign = "-";
		u = -(uint64_t)d;
	}
	if (u < (uint64_t)NS_S) {
		snprintf(out, 48, "%s%llums", sign, (unsigned long long)(u / NS_MS));
		return;
	}
	uint64_t ms = (u / NS_MS) % 1000, s = u / NS_S;
	uint64_t h = s / 3600, m = (s / 60) % 60;
	s %= 60;
	char frac[8] = "";
	if (ms) {
		snprintf(frac, sizeof frac, ".%03llu", (unsigned long long)ms);
		size_t n = strlen(frac);
		while (frac[n - 1] == '0')
			frac[--n] = 0;
	}
	if (h)
		snprintf(out, 48, "%s%lluh%llum%llu%ss", sign, (unsigned long long)h, (unsigned long long)m,
		         (unsigned long long)s, frac);
	else if (m)
		snprintf(out, 48, "%s%llum%llu%ss", sign, (unsigned long long)m, (unsigned long long)s, frac);
	else
		snprintf(out, 48, "%s%llu%ss", sign, (unsigned long long)s, frac);
}

/* begin_read notes that worker id started reading a chunk of r at now;
 * counted means the dispatcher already counts it as stuck. */
void dispatch_begin_read(dispatch *d, int id, dispatch_region *r, int lane, int64_t now)
{
	bool counted = lane == DISPATCH_LANE_SLOW;
	dispatch_slot *s = &d->workers[id];
	pthread_mutex_lock(&s->mu);
	s->r = r;
	s->start = now;
	s->stuck = counted;
	s->was = counted;
	s->lane = lane;
	pthread_mutex_unlock(&s->mu);
	atomic_fetch_add(&d->reading, 1);
}

void dispatch_end_read(dispatch *d, int id) { dispatch_end_read_at(d, id, mono_ns() - d->start); }

/* dispatch_read_starts restarts worker id's read clock now: what the caller
 * did since begin_read (opening the file, and creating its part on the
 * destination) wasn't the source answering a read. If that time had already
 * counted the read as stuck, it no longer does, unless the slow lane counted
 * it stuck from the start. */
void dispatch_read_starts(dispatch *d, int id)
{
	int64_t now = mono_ns() - d->start;
	dispatch_slot *s = &d->workers[id];
	pthread_mutex_lock(&s->mu);
	if (s->start >= 0) {
		if (s->stuck && s->lane != DISPATCH_LANE_SLOW) {
			unstick(d, s->r);
			s->stuck = false;
			s->was = false;
		}
		s->start = now;
	}
	pthread_mutex_unlock(&s->mu);
}

/* end_read_at notes that worker id's read is over, and reports whether it
 * ever counted as stuck. Calling it again before the next begin_read changes
 * nothing. */
bool dispatch_end_read_at(dispatch *d, int id, int64_t now)
{
	dispatch_slot *s = &d->workers[id];
	pthread_mutex_lock(&s->mu);
	if (s->start < 0) {
		bool was = s->was;
		pthread_mutex_unlock(&s->mu);
		return was;
	}
	bool slow = now - s->start > d->stuck_after;
	if (now - s->start > d->stall_line) {
		char dur[48], why[64];
		dispatch_go_duration(dur, now - s->start);
		snprintf(why, sizeof why, "a read took %s", dur);
		d->c.trouble(d->c.ctx, why);
	}
	dispatch_region *r = s->r;
	atomic_store(&r->last_slow, slow);
	atomic_store(&r->judged, now + 1);
	if (slow)
		atomic_store(&r->f->ever_slow, true);
	atomic_store(&r->proven, true);
	if (s->lane == DISPATCH_LANE_PROBE) {
		atomic_fetch_add(&d->probed, 1);
		if (!slow)
			atomic_fetch_add(&d->probe_fresh, 1);
	}
	if (s->stuck)
		unstick(d, r);
	s->start = -1;
	s->stuck = false;
	s->r = NULL;
	atomic_fetch_sub(&d->reading, 1);
	bool was = s->was;
	pthread_mutex_unlock(&s->mu);
	return was;
}

/* mark_stuck counts every read that has now been in flight longer than
 * stuck_after as stuck. */
void dispatch_mark_stuck(dispatch *d, int64_t now)
{
	for (int i = 0; i < DISPATCH_MAX_QUEUE; i++) {
		dispatch_slot *s = &d->workers[i];
		pthread_mutex_lock(&s->mu);
		if (s->start >= 0 && !s->stuck && now - s->start > d->stuck_after) {
			s->stuck = true;
			s->was = true;
			stick(d, s->r);
		}
		pthread_mutex_unlock(&s->mu);
	}
}

/* finished tells the dispatcher a chunk is done. */
void dispatch_finished(dispatch *d, const dispatch_job *j)
{
	atomic_fetch_sub(&j->f->reads, 1);
	switch (j->lane) {
	case DISPATCH_LANE_FLY:
		atomic_fetch_sub(&j->f->flying, 1);
		break;
	case DISPATCH_LANE_SLOW:
		atomic_fetch_sub(&j->f->slow_out, 1);
		break;
	case DISPATCH_LANE_PROBE:
		atomic_fetch_sub(&j->f->probing, 1);
		break;
	}
	atomic_fetch_sub(&j->r->inflight, 1);
	atomic_fetch_sub(&d->in_lane[j->lane], 1);
	dispatch_poke(d);
}

/* --- the threads ------------------------------------------------------- */

typedef struct {
	dispatch *d;
	int id;
} worker_arg;

static void *worker(void *arg)
{
	dispatch *d = ((worker_arg *)arg)->d;
	int id = ((worker_arg *)arg)->id;
	dispatch_slot *s = &d->workers[id];
	dispatch_buf buf = {0};
	for (;;) {
		dispatch_gate_acquire(&d->gate);
		pthread_mutex_lock(&d->ev_mu);
		if (d->quit) {
			pthread_mutex_unlock(&d->ev_mu);
			dispatch_gate_release(&d->gate);
			break;
		}
		s->has_job = s->closed = false;
		d->want[(d->want_head + d->want_n) % DISPATCH_MAX_QUEUE] = id;
		d->want_n++;
		atomic_store(&d->ev_pending, true);
		pthread_cond_signal(&d->ev_c);
		while (!s->has_job && !s->closed)
			pthread_cond_wait(&s->reply_c, &d->ev_mu);
		bool ok = s->has_job;
		dispatch_job j = s->job;
		s->has_job = false;
		pthread_mutex_unlock(&d->ev_mu);
		if (!ok) {
			dispatch_gate_release(&d->gate);
			break;
		}
		/* Monotonic, from the run's start: the wall clock can jump, and
		 * stands still neither while the Mac sleeps. */
		int64_t t0 = mono_ns() - d->start;
		dispatch_begin_read(d, id, j.r, j.lane, t0);
		if (stop_done(d->stop)) {
			dispatch_end_read_at(d, id, t0);
			dispatch_gate_release(&d->gate);
			d->c.abandon(d->c.ctx, j.f);
			dispatch_finished(d, &j);
			d->c.release(d->c.ctx, j.f);
			continue;
		}
		bool clean = true;
		int64_t n = d->c.read(d->c.ctx, d->stop, &j, &buf, id, &clean);
		int64_t t1 = mono_ns() - d->start;
		bool stuck = dispatch_end_read_at(d, id, t1);
		/* W's tuner sees only the flying reads that stayed fast. R's sees
		 * every read: the slow lane's slots come out of the other lanes', so
		 * judged on its own reads it would always find more slots pay (it
		 * takes the drive's time from the tries); only the drive's total
		 * says whether they do. A chunk that hit unreadable sectors tells
		 * neither anything. */
		tuner_op op = {.start = t0, .end = t1, .bytes = n};
		if (clean) {
			if (j.lane == DISPATCH_LANE_FLY && !stuck)
				tuner_record(d->tuner, op);
			if (d->slow_tuner)
				tuner_record(d->slow_tuner, op);
		}
		dispatch_gate_release(&d->gate);
		dispatch_finished(d, &j);
		d->c.release(d->c.ctx, j.f);
	}
	dispatch_buf_free(&buf);
	return NULL;
}

/* dispatch_loop hands each worker that asks the chunk pick chooses at that
 * moment (Go's Dispatcher.dispatch). */
static void *dispatch_loop(void *arg)
{
	dispatch *d = arg;
	region_vec open = {0};
	bool walk_done = false;
	if (atomic_load(&d->queue_how) == HOW_DEFAULT)
		dispatch_measure_queue(d, &open, &walk_done);
	int64_t noted = mono_ns() - DISPATCH_TICK;
	while (!stop_done(d->stop)) {
		for (;;) {
			pthread_mutex_lock(&d->ev_mu);
			int id = d->want_n > 0 ? d->want[d->want_head] : -1;
			pthread_mutex_unlock(&d->ev_mu);
			if (id < 0)
				break;
			dispatch_job j;
			if (!dispatch_pick(d, &open, &walk_done, &j))
				break;
			pthread_mutex_lock(&d->ev_mu);
			d->want_head = (d->want_head + 1) % DISPATCH_MAX_QUEUE;
			d->want_n--;
			d->workers[id].job = j;
			d->workers[id].has_job = true;
			pthread_cond_signal(&d->workers[id].reply_c);
			pthread_mutex_unlock(&d->ev_mu);
		}
		int64_t now = mono_ns();
		if (now - noted >= DISPATCH_TICK / 2) {
			noted = now;
			note(d, &open);
		}
		if (walk_done && open.n == 0)
			break;
		dispatch_wait_event(d, DISPATCH_TICK);
	}
	/* Stopped, or nothing more: let go of what's left (Go's deferred part).
	 * The distinct files first, then abandon and release each: a file's
	 * last release lets its caller free it, its regions with it, so no
	 * region may be looked at after the first release. */
	u64map released;
	u64map_init(&released);
	VEC(dispatch_file *) files = {0};
	for (size_t i = 0; i < open.n; i++) {
		dispatch_file *f = open.v[i]->f;
		bool seen;
		u64map_get(&released, (uint64_t)(uintptr_t)f, &seen);
		if (!seen) {
			u64map_put(&released, (uint64_t)(uintptr_t)f, f);
			vec_push(&files, f);
		}
	}
	for (size_t i = 0; i < files.n; i++) {
		d->c.abandon(d->c.ctx, files.v[i]);
		d->c.release(d->c.ctx, files.v[i]);
	}
	vec_free(&files);
	u64map_free(&released);
	vec_free(&open);
	atomic_store(&d->closed, true);
	pthread_mutex_lock(&d->ev_mu);
	d->quit = true;
	for (; d->want_n > 0; d->want_n--) {
		dispatch_slot *s = &d->workers[d->want[d->want_head]];
		s->closed = true;
		pthread_cond_signal(&s->reply_c);
		d->want_head = (d->want_head + 1) % DISPATCH_MAX_QUEUE;
	}
	pthread_mutex_unlock(&d->ev_mu);
	return NULL;
}

/* watch_stop waits for the run to be stopped (closing the queue and opening
 * the gate, so the workers drain), or for dispatch_run to finish. */
static void *watch_stop(void *arg)
{
	dispatch *d = arg;
	stoptok *s = d->stop;
	pthread_mutex_lock(&s->m);
	while (!stop_done(s) && !d->run_over)
		pthread_cond_wait(&s->c, &s->m);
	bool stopped = stop_done(s);
	pthread_mutex_unlock(&s->m);
	if (stopped) {
		dispatch_queue_close(&d->q);
		dispatch_gate_open_all(&d->gate);
		dispatch_poke(d);
	}
	return NULL;
}

void dispatch_run(dispatch *d, stoptok *stop)
{
	if (stop)
		d->stop = stop;
	pthread_t watcher = thread_start(watch_stop, d);
	pthread_t loop = thread_start(dispatch_loop, d);
	worker_arg *args = xcalloc(DISPATCH_MAX_QUEUE, sizeof *args);
	pthread_t *ts = xcalloc(DISPATCH_MAX_QUEUE, sizeof *ts);
	for (int i = 0; i < DISPATCH_MAX_QUEUE; i++) {
		args[i] = (worker_arg){d, i};
		ts[i] = thread_start(worker, &args[i]);
	}
	for (int i = 0; i < DISPATCH_MAX_QUEUE; i++)
		pthread_join(ts[i], NULL);
	pthread_join(loop, NULL);
	pthread_mutex_lock(&d->stop->m);
	d->run_over = true;
	pthread_cond_broadcast(&d->stop->c);
	pthread_mutex_unlock(&d->stop->m);
	pthread_join(watcher, NULL);
	free(ts);
	free(args);
}

bool dispatch_done(dispatch *d) { return atomic_load(&d->closed); }

/* --- the control step and the display ---------------------------------- */

/* short_of: a lane has been short of work (since, from note) for
 * DISPATCH_STARVED_AFTER. */
static bool short_of(_Atomic int64_t *since, int64_t at)
{
	int64_t s = atomic_load(since);
	return s != 0 && at - (s - 1) >= DISPATCH_STARVED_AFTER;
}

void dispatch_tick(dispatch *d, int64_t now, bool near_end)
{
	int64_t at = now - d->start;
	dispatch_mark_stuck(d, at);
	measure_split(d, now);
	/* The tuners take turns: R is judged on every read, flying ones among
	 * them, so a change of W in the middle of R's test would be taken for
	 * R's doing, and the other way round. */
	bool wait = atomic_load(&d->slow_on) && tuner_busy(d->slow_tuner);
	int w = tuner_step(d->tuner,
	                   (tuner_probe){.now = at, .starved = near_end || short_of(&d->fly_short, at), .wait = wait});
	if (w != atomic_load(&d->flying)) {
		atomic_store(&d->flying, w);
		dispatch_poke(d);
	}
	if (atomic_load(&d->slow_on)) {
		int r = tuner_step(d->slow_tuner, (tuner_probe){.now = at,
		                                                .starved = near_end || short_of(&d->slow_short, at),
		                                                .wait = tuner_busy(d->tuner)});
		if (r != atomic_load(&d->slow_lane)) {
			atomic_store(&d->slow_lane, r);
			dispatch_poke(d);
		}
	}
}

void dispatch_get_stats(dispatch *d, int64_t now, dispatch_stats *s)
{
	memset(s, 0, sizeof *s);
	tuner_get_status(d->tuner, now - d->start, &s->tuner);
	s->queue = (int)atomic_load(&d->queue);
	s->queue_how = how_text(atomic_load(&d->queue_how));
	s->slow_lane = (int)atomic_load(&d->slow_lane);
	s->in_fly = (int)atomic_load(&d->in_lane[DISPATCH_LANE_FLY]);
	s->in_slow = (int)atomic_load(&d->in_lane[DISPATCH_LANE_SLOW]);
	s->in_try = (int)atomic_load(&d->in_lane[DISPATCH_LANE_TRY]);
	s->in_probe = (int)atomic_load(&d->in_lane[DISPATCH_LANE_PROBE]);
	s->reserve = (int)dispatch_reserve(atomic_load(&d->queue));
	s->filling = atomic_load(&d->filling);
	s->probed = atomic_load(&d->probed);
	s->probed_fresh = atomic_load(&d->probe_fresh);
	s->sweep_done = (int)atomic_load(&d->sweep_done);
	s->sweep_of = (int)atomic_load(&d->sweep_of);
	s->chunk_how = how_text(atomic_load(&d->chunk_how));
	s->reading = (int)atomic_load(&d->reading);
	s->stuck = (int)atomic_load(&d->stuck);
	s->peak_stuck = (int)atomic_load(&d->peak_stuck);
	s->quarantined = (int)atomic_load(&d->quarantine);
	s->chunk = (int)atomic_load(&d->chunk);
	s->files_open = (int)atomic_load(&d->open_now);
	s->ineligible = atomic_load(&d->ineligible);
	if (atomic_load(&d->sweep_from) != 0)
		s->sweep = (int)atomic_load(&d->sweeps) + 1;
	if (atomic_load(&d->slow_on)) {
		tuner_get_status(d->slow_tuner, now - d->start, &s->slow_tuner);
	} else if (s->slow_lane > 0) {
		snprintf(s->slow_tuner.mode, sizeof s->slow_tuner.mode, "fixed");
		s->slow_tuner.readers = s->slow_lane;
	} else {
		snprintf(s->slow_tuner.mode, sizeof s->slow_tuner.mode, "off");
	}
}

int dispatch_open_files(dispatch *d) { return (int)atomic_load(&d->open_now); }

void dispatch_set_max_open(dispatch *d, int n) { d->opt.max_open = QC_MAX(1, n); }

int64_t dispatch_in_flight(dispatch *d)
{
	int64_t n = 0;
	for (int i = 0; i < DISPATCH_NLANES; i++)
		n += atomic_load(&d->in_lane[i]);
	return n;
}
