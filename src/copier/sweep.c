/* sweep.c: reading a spinning source (spec v6.2 5.3 and 5.5 to 5.7).
 *
 * A spinning disk has one head, and where it is decides what a read costs: a
 * seek and half a turn (12-15 ms) against 1.5 ms for 256 KiB in sequence. So
 * nothing v5 does to an SSD (reads in flight by the dozen, files mixed by
 * hash, tries and probes all over) applies. Instead:
 *
 *   - The walk finishes first, extents and all, so the head visits the
 *     catalog once and never goes back for metadata mid-sweep.
 *   - What's left to read is cut into pieces of 1 MiB at known device
 *     offsets, and an elevator serves them in disk order, one way: up to the
 *     highest, then back to the lowest. Pieces that join behind the head wait
 *     for the next sweep. A few reads (3) are in flight, adjacent, so the
 *     drive always has the next one queued.
 *   - A read past the stall line (500 ms) means a weak spot: the drive is
 *     retrying, and every read queued behind it waits. The range is skipped
 *     instead of waited on: skip-ahead marks the next stretch skipped and
 *     jumps past it, doubling the jump each stall in a row and halving it
 *     each clean read (ddrescue's rule).
 *   - Three phases, back to back: the sweep, with skip-ahead; a gentle
 *     return over what was skipped, once, in disk order, with ordinary
 *     patience; then the grind: v5's retries and bisection for whatever
 *     still fails. A skipped range stays in the part's map, so a stopped run
 *     picks up at the next phase.
 *
 * With a spinning destination too (hdd -> hdd), the destination's order
 * wins: the ordered writer takes files in S order, and the reader works
 * through S a unit at a time: the largest subtree, in DFS order, whose files
 * fit in the buffer, descending into a subtree's children until they do. A
 * unit's files are read in disk order into the buffer, and units join the
 * elevator while there's room for them. A file bigger than the buffer is a
 * unit of its own, read by offset, streaming. With a solid-state destination
 * (hdd -> ssd) the source's order wins outright: everything is one sweep,
 * written wherever it lands.
 *
 * C only: a reader pins a file (cp_file.pins) from before it opens it until
 * its bytes are stored, and the least-recently-used closing in
 * cp_ensure_open passes over pinned files. Go checked the reads in flight
 * alone, which left a moment (open to read, read to write) when another
 * reader could close the descriptor; with Go's files that failed the read
 * or write, but a reused descriptor number would read or write the wrong
 * file. */
#include "copier/internal.h"
#include "nocache/nocache.h"
#include "ui/ui.h"

#include <fcntl.h>
#include <unistd.h>

/* Go's strings.ToLower, from plan (src/plan/sort.c). */
char *plan_to_lower(const char *s);

static inline int64_t dir_key(int64_t key) { return CP_SWEEP_UP ? key : -key; }

/* --- the elevator ------------------------------------------------------------- */

void cp_elevator_init(cp_elevator *el)
{
	memset(el, 0, sizeof *el);
	pthread_mutex_init(&el->mu, NULL);
	pthread_cond_init(&el->cond, NULL);
}

void cp_elevator_destroy(cp_elevator *el)
{
	vec_free(&el->cur);
	vec_free(&el->next);
	pthread_mutex_destroy(&el->mu);
	pthread_cond_destroy(&el->cond);
}

static cp_pieces merge_pieces(const cp_piece *a, size_t na, const cp_piece *b, size_t nb)
{
	cp_pieces out = {0};
	vec_reserve(&out, na + nb);
	size_t i = 0, j = 0;
	while (i < na && j < nb) {
		if (dir_key(a[i].key) <= dir_key(b[j].key))
			out.v[out.n++] = a[i++];
		else
			out.v[out.n++] = b[j++];
	}
	while (i < na)
		out.v[out.n++] = a[i++];
	while (j < nb)
		out.v[out.n++] = b[j++];
	return out;
}

static int by_key(const void *x, const void *y)
{
	int64_t a = dir_key(((const cp_piece *)x)->key), b = dir_key(((const cp_piece *)y)->key);
	return a < b ? -1 : a > b;
}

/* cp_elevator_add puts pieces in line: those ahead of the head in this sweep,
 * the rest in the next. It sorts ps in place. */
void cp_elevator_add(cp_elevator *el, cp_piece *ps, size_t n)
{
	if (n > 1)
		qsort(ps, n, sizeof *ps, by_key);
	pthread_mutex_lock(&el->mu);
	cp_pieces ahead = {0}, behind = {0};
	for (size_t i = 0; i < n; i++) {
		if (el->started && dir_key(ps[i].key) < el->head)
			vec_push(&behind, ps[i]);
		else
			vec_push(&ahead, ps[i]);
		el->pending += ps[i].n;
	}
	cp_pieces cur = merge_pieces(el->cur.v + el->at, el->cur.n - el->at, ahead.v, ahead.n);
	vec_free(&el->cur);
	el->cur = cur;
	el->at = 0;
	cp_pieces next = merge_pieces(el->next.v, el->next.n, behind.v, behind.n);
	vec_free(&el->next);
	el->next = next;
	vec_free(&ahead);
	vec_free(&behind);
	pthread_mutex_unlock(&el->mu);
	pthread_cond_broadcast(&el->cond);
}

/* cp_elevator_take hands out the next piece, waiting for one; false once
 * closed and empty, or stopped (stop may be NULL). */
bool cp_elevator_take(cp_elevator *el, stoptok *stop, cp_piece *out)
{
	pthread_mutex_lock(&el->mu);
	bool ok = false;
	for (;;) {
		if (el->at < el->cur.n) {
			cp_piece p = el->cur.v[el->at++];
			el->head = dir_key(p.key) + p.n;
			if (!el->started) {
				el->started = true;
				el->sweeps = 1;
			}
			el->pending -= p.n;
			*out = p;
			ok = true;
			break;
		}
		if (el->next.n > 0) { /* back to the lowest: a new sweep */
			vec_free(&el->cur);
			el->cur = el->next;
			memset(&el->next, 0, sizeof el->next);
			el->at = 0;
			el->head = dir_key(el->cur.v[0].key);
			el->sweeps++;
			continue;
		}
		if (el->closed || (stop && stop_done(stop)))
			break;
		if (stop)
			cond_wait_ns(&el->cond, &el->mu, 10 * NS_MS); /* Go's AfterFunc woke it on a stop: look again soon */
		else
			pthread_cond_wait(&el->cond, &el->mu);
	}
	pthread_mutex_unlock(&el->mu);
	return ok;
}

/* cp_elevator_skip drops this sweep's pieces within n bytes past the head,
 * and moves the head past them: skip-ahead. */
cp_pieces cp_elevator_skip(cp_elevator *el, int64_t n)
{
	pthread_mutex_lock(&el->mu);
	int64_t end = el->head + n;
	cp_pieces out = {0};
	while (el->at < el->cur.n && dir_key(el->cur.v[el->at].key) < end) {
		cp_piece p = el->cur.v[el->at++];
		el->pending -= p.n;
		vec_push(&out, p);
	}
	el->head = end;
	pthread_mutex_unlock(&el->mu);
	return out;
}

void cp_elevator_close(cp_elevator *el)
{
	pthread_mutex_lock(&el->mu);
	el->closed = true;
	pthread_mutex_unlock(&el->mu);
	pthread_cond_broadcast(&el->cond);
}

/* cp_elevator_wake lets waiting readers see a stop. */
void cp_elevator_wake(cp_elevator *el) { pthread_cond_broadcast(&el->cond); }

int64_t cp_elevator_waiting(cp_elevator *el)
{
	pthread_mutex_lock(&el->mu);
	int64_t n = el->pending;
	pthread_mutex_unlock(&el->mu);
	return n;
}

int cp_elevator_sweep_count(cp_elevator *el)
{
	pthread_mutex_lock(&el->mu);
	int n = el->sweeps;
	pthread_mutex_unlock(&el->mu);
	return n;
}

/* --- the sweeper ------------------------------------------------------------- */

cp_sweeper *cp_sweeper_new(void)
{
	cp_sweeper *sw = xcalloc(1, sizeof *sw);
	cp_elevator_init(&sw->el);
	for (int i = 0; i < CP_SWEEP_READERS; i++)
		pthread_mutex_init(&sw->slots[i].mu, NULL);
	pthread_mutex_init(&sw->unit_mu, NULL);
	pthread_mutex_init(&sw->mu, NULL);
	sw->settle_slots = chan_new(CP_SETTLE_SLOTS);
	sw->settle_work = chan_new(CP_SETTLE_SLOTS);
	wg_init(&sw->settling);
	return sw;
}

void cp_sweeper_free(cp_sweeper *sw)
{
	if (sw == NULL)
		return;
	cp_elevator_destroy(&sw->el);
	for (int i = 0; i < CP_SWEEP_READERS; i++)
		pthread_mutex_destroy(&sw->slots[i].mu);
	free(sw->unit_now);
	pthread_mutex_destroy(&sw->unit_mu);
	pthread_mutex_destroy(&sw->mu);
	chan_free(sw->settle_slots);
	chan_free(sw->settle_work);
	wg_destroy(&sw->settling);
	vec_free(&sw->deferred);
	vec_free(&sw->open);
	free(sw);
}

static void set_unit_now(cp_sweeper *sw, const char *name)
{
	pthread_mutex_lock(&sw->unit_mu);
	free(sw->unit_now);
	sw->unit_now = xstrdup(name ? name : "");
	pthread_mutex_unlock(&sw->unit_mu);
}

/* cp_locate is the device offset of byte off of a file with these extents,
 * and (in *run) how many bytes follow it there; -1 when it isn't mapped. */
int64_t cp_locate(const extent *es, size_t n, int64_t off, int64_t *run)
{
	for (size_t i = 0; i < n; i++) {
		const extent *x = &es[i];
		if (off >= x->logical && off < x->logical + x->length) {
			*run = x->logical + x->length - off;
			return x->physical + off - x->logical;
		}
	}
	*run = 1LL << 62;
	return -1;
}

/* sweep_plan readies every file the walk found, in S order, and cuts what's
 * left of each into pieces at their places on the disk. */
static cp_filevec sweep_plan(copier *e, stoptok *stop)
{
	cp_filevec files = {0};
	dispatch_queue *q = dispatch_get_queue(e->d);
	for (;;) {
		bool done;
		dispatch_file *df = dispatch_queue_try_pop(q, mono_ns(), &done);
		if (df == NULL) {
			if (done || cp_stopped(e))
				break;
			sleep_ns(DISPATCH_TICK);
			continue;
		}
		vec_push(&files, cp_file_of(df));
	}
	sim_mapper mapper;
	bool mapped = sim_drive_mapper(&e->opt.sim, &mapper);
	int64_t unmapped = 1LL << 62; /* files the disk won't map go after the rest, in S order */
	for (size_t i = 0; i < files.n; i++) {
		cp_file *f = files.v[i];
		f->started = mono_ns();
		f->meter = rate_new(f->started);
		cp_prepare(e, f);
		cp_start_hash(e, f);
		pthread_mutex_lock(&e->mu);
		cp_map_put(&e->active, (uint64_t)(uintptr_t)f, f);
		pthread_mutex_unlock(&e->mu);
		if (e->ordered != NULL) {
			cp_ordered_enqueue(e->ordered, f);
			/* C: the skipped ranges are copied out before the writer's lock is
			 * taken (Go held range_mu around it, the reverse of the writer's
			 * own order). */
			pthread_mutex_lock(&f->range_mu);
			cp_ranges skip = cp_ranges_clone(&f->skip_set);
			pthread_mutex_unlock(&f->range_mu);
			for (size_t k = 0; k < skip.n; k++)
				cp_ordered_hole(e->ordered, f, skip.v[k].off, skip.v[k].len);
			cp_ranges_free(&skip);
		}
		if (mapped) {
			mapper.extents(mapper.ctx, f->show, f->size, &f->extents);
		} else {
			extent_vec es = {0};
			if (extent_path(f->src, f->size, &es, NULL) == 0) {
				vec_free(&f->extents);
				f->extents = es;
			} else {
				vec_free(&es);
			}
		}
		pthread_mutex_lock(&f->range_mu);
		cp_ranges todo = cp_ranges_gaps(&f->done_set, f->size);
		for (size_t k = 0; k < f->skip_set.n; k++) { /* skipped in an earlier run: for the gentle return */
			cp_ranges m = cp_ranges_minus(&todo, f->skip_set.v[k].off, f->skip_set.v[k].len);
			cp_ranges_free(&todo);
			todo = m;
		}
		pthread_mutex_unlock(&f->range_mu);
		for (size_t k = 0; k < todo.n; k++) {
			cp_span g = todo.v[k];
			for (int64_t off = g.off; off < cp_span_end(g);) {
				int64_t run;
				int64_t lba = cp_locate(f->extents.v, f->extents.n, off, &run);
				int64_t n = QC_MIN(QC_MIN(cp_span_end(g) - off, run), CP_SWEEP_CHUNK - off % CP_SWEEP_CHUNK);
				if (lba < 0) {
					lba = unmapped;
					unmapped += n;
				}
				vec_push(&f->pieces, ((cp_piece){f, off, n, lba}));
				off += n;
			}
		}
		f->todo = cp_ranges_total(&todo);
		cp_ranges_free(&todo);
		atomic_store(&f->refs, (int64_t)f->pieces.n + 1);
	}
	return files;
}

/* --- units ----------------------------------------------------------------------- */

/* comps is how many "/"-separated parts s has (Go's len(strings.Split)). */
static size_t comps(const char *s)
{
	size_t n = 1;
	for (; *s; s++)
		if (*s == '/')
			n++;
	return n;
}

/* comp is part k of s: its start and length. */
static const char *comp(const char *s, size_t k, size_t *len)
{
	for (size_t i = 0; i < k; i++) {
		const char *sl = strchr(s, '/');
		if (sl == NULL) {
			*len = 0;
			return s + strlen(s);
		}
		s = sl + 1;
	}
	const char *sl = strchr(s, '/');
	*len = sl ? (size_t)(sl - s) : strlen(s);
	return s;
}

static bool same_comp(const char *a, const char *b, size_t k)
{
	size_t la, lb;
	const char *pa = comp(a, k, &la), *pb = comp(b, k, &lb);
	return la == lb && memcmp(pa, pb, la) == 0;
}

static void push_unit(cp_units *out, cp_file **fs, size_t n, int64_t bytes, const char *name, bool stream)
{
	cp_unit u = {xmalloc(n * sizeof *fs), n, bytes, xstrdup(name), stream};
	memcpy(u.files, fs, n * sizeof *fs);
	vec_push(out, u);
}

static void split_units(cp_units *out, cp_file **fs, size_t n, size_t depth, int64_t capacity)
{
	int64_t total = 0;
	for (size_t i = 0; i < n; i++)
		total += fs[i]->todo;
	sbuf name = {0};
	if (depth > 0 && depth < comps(fs[0]->show)) {
		size_t len;
		const char *last = comp(fs[0]->show, depth - 1, &len);
		sb_addn(&name, fs[0]->show, (size_t)(last + len - fs[0]->show));
		sb_addc(&name, '/');
	}
	if (total <= capacity) {
		push_unit(out, fs, n, total, sb_str(&name), false);
		sb_free(&name);
		return;
	}
	/* Its children, in order: each file directly in it, and each folder. */
	for (size_t i = 0; i < n;) {
		if (comps(fs[i]->show) <= depth + 1) { /* a file of this folder */
			cp_file *f = fs[i];
			push_unit(out, &fs[i], 1, f->todo, sb_str(&name), f->todo > capacity);
			i++;
			continue;
		}
		size_t j = i + 1;
		while (j < n) {
			if (comps(fs[j]->show) <= depth + 1 || !same_comp(fs[j]->show, fs[i]->show, depth))
				break;
			j++;
		}
		split_units(out, fs + i, j - i, depth + 1, capacity);
		i = j;
	}
	sb_free(&name);
}

/* cp_plan_units cuts S into units that fit capacity: the largest subtree
 * whose files fit, descending into a subtree's children, in order, until
 * each does. */
cp_units cp_plan_units(cp_file **files, size_t n, int64_t capacity)
{
	cp_units out = {0};
	if (n > 0)
		split_units(&out, files, n, 0, capacity);
	return out;
}

void cp_units_free(cp_units *u)
{
	for (size_t i = 0; i < u->n; i++) {
		free(u->v[i].files);
		free(u->v[i].name);
	}
	vec_free(u);
}

/* --- admitting pieces to the elevator ------------------------------------------- */

static int64_t reserved(copier *e)
{
	return atomic_load(&e->ordered->held_now) + cp_elevator_waiting(&e->sw->el) + atomic_load(&e->sw->inflight);
}

static int by_off(const void *x, const void *y)
{
	int64_t a = ((const cp_piece *)x)->off, b = ((const cp_piece *)y)->off;
	return a < b ? -1 : a > b;
}

/* admit feeds the elevator: everything at once for a solid-state
 * destination; for a spinning one, unit by unit while the buffer has room. */
static void admit(copier *e, stoptok *stop, cp_filevec *files)
{
	cp_sweeper *sw = e->sw;
	cp_ordered *w = e->ordered;
	cp_units units = {0};
	/* C: each file is held while admit looks at it: one with nothing to read
	 * finishes (and may be let go) as soon as its plan reference is
	 * released. */
	for (size_t i = 0; i < files->n; i++)
		cp_file_hold(files->v[i]);
	if (w != NULL)
		units = cp_plan_units(files->v, files->n, cp_ordered_capacity(w));
	for (size_t i = 0; i < files->n; i++)
		cp_release(e, files->v[i]); /* the plan's own reference: a file with nothing to read finishes now */
	if (w == NULL) {
		cp_pieces all = {0};
		for (size_t i = 0; i < files->n; i++) {
			cp_file *f = files->v[i];
			for (size_t k = 0; k < f->pieces.n; k++)
				vec_push(&all, f->pieces.v[k]);
			vec_free(&f->pieces);
		}
		atomic_store(&sw->units, 1);
		atomic_store(&sw->units_in, 1);
		cp_elevator_add(&sw->el, all.v, all.n);
		vec_free(&all);
		goto out;
	}
	atomic_store(&sw->units, (int64_t)units.n);
	int64_t cap = cp_ordered_capacity(w);
	for (size_t ui = 0; ui < units.n; ui++) {
		cp_unit *u = &units.v[ui];
		if (u->stream) {
			cp_file *f = u->files[0];
			while (reserved(e) != 0) {
				if (cp_stopped(e))
					goto out;
				sleep_ns(5 * NS_MS);
			}
			set_unit_now(sw, u->name);
			atomic_fetch_add(&sw->units_in, 1);
			cp_pieces ps = f->pieces;
			memset(&f->pieces, 0, sizeof f->pieces);
			if (ps.n > 1)
				qsort(ps.v, ps.n, sizeof ps.v[0], by_off);
			for (size_t k = 0; k < ps.n; k++) {
				cp_piece p = ps.v[k];
				p.key = p.off;
				while (reserved(e) + p.n > cap) {
					if (cp_stopped(e)) {
						vec_free(&ps);
						goto out;
					}
					sleep_ns(5 * NS_MS);
				}
				cp_elevator_add(&sw->el, &p, 1);
			}
			vec_free(&ps);
			continue;
		}
		for (;;) {
			int64_t r = reserved(e);
			if (r == 0 || r + u->bytes <= cap)
				break;
			if (cp_stopped(e))
				goto out;
			sleep_ns(5 * NS_MS);
		}
		set_unit_now(sw, u->name);
		atomic_fetch_add(&sw->units_in, 1);
		cp_pieces ps = {0};
		for (size_t k = 0; k < u->n; k++) {
			cp_file *f = u->files[k];
			for (size_t m = 0; m < f->pieces.n; m++)
				vec_push(&ps, f->pieces.v[m]);
			vec_free(&f->pieces);
		}
		cp_elevator_add(&sw->el, ps.v, ps.n);
		vec_free(&ps);
	}
out:
	cp_elevator_close(&sw->el);
	cp_units_free(&units);
	for (size_t i = 0; i < files->n; i++)
		cp_file_unhold(files->v[i]);
}

/* --- reading ---------------------------------------------------------------------- */

static void stalled(copier *e, int64_t epoch);

/* mark_skipped records a piece as skipped: it waits for the gentle return. */
static void mark_skipped(copier *e, cp_piece p)
{
	cp_sweeper *sw = e->sw;
	pthread_mutex_lock(&p.f->range_mu);
	cp_ranges_add(&p.f->skip_set, p.off, p.n);
	p.f->dirty = true;
	pthread_mutex_unlock(&p.f->range_mu);
	atomic_fetch_add(&sw->skipped_ranges, 1);
	atomic_fetch_add(&sw->skipped_bytes, p.n);
	if (e->ordered != NULL && !atomic_load(&e->direct))
		cp_ordered_hole(e->ordered, p.f, p.off, p.n);
}

static void fail_shrank(cp_file *f, int64_t off)
{
	char op[64], why[128];
	snprintf(op, sizeof op, "read at byte %lld", (long long)off);
	snprintf(why, sizeof why, "file shrank while being copied (was %lld bytes)", (long long)f->size);
	cp_file_fail(f, op, why);
}

typedef struct {
	copier *e;
	stoptok *stop;
	int id;
} reader_arg;

/* sweep_reader is one of the reads in flight during the sweep. */
static void *sweep_reader(void *arg)
{
	reader_arg *a = arg;
	copier *e = a->e;
	cp_sweeper *sw = e->sw;
	dispatch_buf buf = {0};
	cp_sweep_slot *slot = &sw->slots[a->id];
	cp_piece p;
	while (cp_elevator_take(&sw->el, a->stop, &p)) {
		cp_file *f = p.f;
		if (cp_stopped(e))
			atomic_store(&f->canceled, true);
		if (atomic_load(&f->failed) || atomic_load(&f->canceled)) {
			cp_release(e, f);
			continue;
		}
		atomic_fetch_add(&f->pins, 1);
		qerr err = {0};
		if (cp_ensure_open(e, f, false, &err) != 0) {
			cp_file_fail(f, "open", err.msg);
			atomic_fetch_sub(&f->pins, 1);
			cp_release(e, f);
			continue;
		}
		uint8_t *b = dispatch_aligned_buf(&buf, (size_t)p.n);
		atomic_fetch_add(&sw->inflight, p.n);
		atomic_fetch_add(&f->reads, 1);
		pthread_mutex_lock(&slot->mu);
		slot->start = mono_ns();
		slot->epoch = atomic_load(&sw->epoch);
		slot->fired = false;
		pthread_mutex_unlock(&slot->mu);
		int ek;
		int64_t n = cp_read_at(e, f, b, p.n, p.off, &ek, NULL);
		pthread_mutex_lock(&slot->mu);
		bool was_stalled = slot->fired;
		int64_t epoch = slot->epoch;
		slot->start = 0;
		pthread_mutex_unlock(&slot->mu);
		atomic_fetch_sub(&f->reads, 1);
		atomic_fetch_add(&e->read_bytes, n);
		if (n == p.n) {
			if (!was_stalled) {
				for (;;) { /* a clean read halves the skip */
					int64_t s = atomic_load(&sw->skip_size);
					if (atomic_compare_exchange_strong(&sw->skip_size, &s, QC_MAX(s / 2, (int64_t)CP_SKIP_START)))
						break;
				}
			}
			cp_store(e, f, p.off, b, p.n);
		} else if (ek != 2) {
			fail_shrank(f, p.off);
		} else {
			/* An error is a weak spot too: skip ahead, and come back to it. */
			cp_src_trouble(e, "a read failed");
			mark_skipped(e, p);
			stalled(e, epoch);
		}
		atomic_fetch_sub(&sw->inflight, p.n);
		atomic_fetch_sub(&f->pins, 1);
		cp_release(e, f);
	}
	dispatch_buf_free(&buf);
	return NULL;
}

/* cp_watch_stalls is the control loop's look at the reads in flight: one
 * past the stall line sets off skip-ahead, once. */
void cp_watch_stalls(copier *e, int64_t now)
{
	cp_sweeper *sw = e->sw;
	if (sw == NULL)
		return;
	const char *ph = atomic_load(&sw->phase);
	if (ph == NULL || strcmp(ph, CP_PHASE_SWEEP) != 0)
		return;
	for (int i = 0; i < CP_SWEEP_READERS; i++) {
		cp_sweep_slot *s = &sw->slots[i];
		pthread_mutex_lock(&s->mu);
		bool fire = s->start != 0 && !s->fired && now - s->start > e->stall_line;
		if (fire)
			s->fired = true;
		int64_t epoch = s->epoch;
		pthread_mutex_unlock(&s->mu);
		if (fire) {
			char why[96];
			snprintf(why, sizeof why, "a read took over %s: skipping ahead", ui_duration(e->stall_line).s);
			cp_src_trouble(e, why);
			stalled(e, epoch);
		}
	}
}

/* stalled jumps the elevator ahead, unless a jump has been made since the
 * read that stalled went out (every read in flight stalls together behind a
 * weak spot: that's one stall, not three). Each stall in a row doubles the
 * jump. */
static void stalled(copier *e, int64_t epoch)
{
	cp_sweeper *sw = e->sw;
	int64_t want = epoch;
	if (!atomic_compare_exchange_strong(&sw->epoch, &want, epoch + 1))
		return;
	int64_t size = atomic_load(&sw->skip_size);
	atomic_store(&sw->skip_size, QC_MIN(size * 2, (int64_t)CP_SKIP_MOST));
	cp_pieces ps = cp_elevator_skip(&sw->el, size);
	for (size_t i = 0; i < ps.n; i++) {
		mark_skipped(e, ps.v[i]);
		cp_release(e, ps.v[i].f);
	}
	vec_free(&ps);
}

/* cp_defer_file: f has skipped ranges; cp_settle kept its part, and the later
 * phases come back for them. */
void cp_defer_file(copier *e, cp_file *f)
{
	cp_sweeper *sw = e->sw;
	pthread_mutex_lock(&sw->mu);
	vec_push(&sw->deferred, f);
	pthread_mutex_unlock(&sw->mu);
}

/* revive makes a deferred file live again for the later phases. */
static void revive(copier *e, cp_file *f)
{
	pthread_mutex_lock(&f->io_mu);
	f->closed = false;
	if (f->sf >= 0) /* settle closed them; cp_ensure_open opens them again */
		close(f->sf);
	if (f->df >= 0)
		close(f->df);
	f->sf = f->df = -1;
	pthread_mutex_unlock(&f->io_mu);
	f->resuming = true; /* its part and map are on the disk now */
	char *low = plan_to_lower(f->tmp);
	pthread_mutex_lock(&e->mu);
	cp_map_put(&e->active, (uint64_t)(uintptr_t)f, f);
	cp_strmap_put(&e->tmps, low, (void *)1);
	pthread_mutex_unlock(&e->mu);
	free(low);
}

/* cp_ensure_open opens f's source (and, writing straight into parts, its
 * part: part says to open the part even when the ordered writer has it in
 * hand), closing the least recently used files with nothing in flight past
 * CP_SWEEP_OPEN_MAX. */
int cp_ensure_open(copier *e, cp_file *f, bool part, qerr *err)
{
	cp_sweeper *sw = e->sw;
	int rc = 0;
	pthread_mutex_lock(&f->io_mu);
	if (f->sf < 0) {
		int fd = open(f->src, O_RDONLY | O_CLOEXEC);
		if (fd < 0) {
			rc = qerr_sys(err, errno, "open", f->src);
		} else {
			if (!e->opt.cached)
				nocache_set(fd);
			f->sf = fd;
		}
	}
	if (rc == 0 && f->df < 0 && (part || e->ordered == NULL || atomic_load(&e->direct))) {
		int df = cp_open_part_file(e, f, err);
		if (df < 0) {
			rc = -1;
		} else {
			if (!f->resuming && !f->part_tagged) {
				f->part_tagged = true;
				cp_tag_add(e, f->tmp);
			}
			f->resuming = true; /* made now: later opens reopen it */
			if (!e->opt.cached)
				nocache_set(df);
			f->df = df;
		}
	}
	pthread_mutex_unlock(&f->io_mu);
	if (rc != 0 || sw == NULL)
		return rc;
	pthread_mutex_lock(&sw->mu);
	for (size_t i = 0; i < sw->open.n; i++) {
		if (sw->open.v[i] == f) {
			memmove(&sw->open.v[i], &sw->open.v[i + 1], (sw->open.n - i - 1) * sizeof sw->open.v[0]);
			sw->open.n--;
			break;
		}
	}
	vec_push(&sw->open, f);
	for (size_t i = 0; sw->open.n > CP_SWEEP_OPEN_MAX && i < sw->open.n - 1;) {
		cp_file *g = sw->open.v[i];
		if (atomic_load(&g->pins) > 0) { /* Go: its reads in flight */
			i++;
			continue;
		}
		pthread_mutex_lock(&g->io_mu);
		if (g->sf >= 0) {
			close(g->sf);
			g->sf = -1;
		}
		if (g->df >= 0 && (e->ordered == NULL || atomic_load(&e->direct))) {
			close(g->df);
			g->df = -1;
		}
		pthread_mutex_unlock(&g->io_mu);
		memmove(&sw->open.v[i], &sw->open.v[i + 1], (sw->open.n - i - 1) * sizeof sw->open.v[0]);
		sw->open.n--;
	}
	pthread_mutex_unlock(&sw->mu);
	return 0;
}

/* cp_forget drops f from the open list (it was settled, which closes it). */
void cp_forget(copier *e, cp_file *f)
{
	cp_sweeper *sw = e->sw;
	if (sw == NULL)
		return;
	pthread_mutex_lock(&sw->mu);
	for (size_t i = 0; i < sw->open.n; i++) {
		if (sw->open.v[i] == f) {
			memmove(&sw->open.v[i], &sw->open.v[i + 1], (sw->open.n - i - 1) * sizeof sw->open.v[0]);
			sw->open.n--;
			break;
		}
	}
	pthread_mutex_unlock(&sw->mu);
}

typedef struct {
	cp_piece p;
	size_t i;
} ordered_piece;

static int by_key_stable(const void *x, const void *y)
{
	const ordered_piece *a = x, *b = y;
	int64_t ka = dir_key(a->p.key), kb = dir_key(b->p.key);
	if (ka != kb)
		return ka < kb ? -1 : 1;
	return a->i < b->i ? -1 : a->i > b->i;
}

/* skipped_pieces lists what the files still have skipped, in disk order. */
static cp_pieces skipped_pieces(cp_filevec *files)
{
	VEC(ordered_piece) ps = {0};
	for (size_t i = 0; i < files->n; i++) {
		cp_file *f = files->v[i];
		if (atomic_load(&f->failed))
			continue;
		pthread_mutex_lock(&f->range_mu);
		for (size_t k = 0; k < f->skip_set.n; k++) {
			cp_span s = f->skip_set.v[k];
			for (int64_t off = s.off; off < cp_span_end(s);) {
				int64_t run;
				int64_t lba = cp_locate(f->extents.v, f->extents.n, off, &run);
				int64_t n = QC_MIN(QC_MIN(cp_span_end(s) - off, run), (int64_t)CP_SWEEP_CHUNK);
				if (lba < 0)
					lba = 1LL << 62;
				ordered_piece op = {{f, off, n, lba}, ps.n};
				vec_push(&ps, op);
				off += n;
			}
		}
		pthread_mutex_unlock(&f->range_mu);
	}
	if (ps.n > 1)
		qsort(ps.v, ps.n, sizeof ps.v[0], by_key_stable);
	cp_pieces out = {0};
	vec_reserve(&out, ps.n);
	for (size_t i = 0; i < ps.n; i++)
		out.v[out.n++] = ps.v[i].p;
	vec_free(&ps);
	return out;
}

static void unskip(cp_file *f, int64_t off, int64_t n)
{
	pthread_mutex_lock(&f->range_mu);
	cp_ranges m = cp_ranges_minus(&f->skip_set, off, n);
	cp_ranges_free(&f->skip_set);
	f->skip_set = m;
	f->dirty = true;
	pthread_mutex_unlock(&f->range_mu);
}

/* gentle_return reads each skipped range once, in disk order, with ordinary
 * patience and no bisection (5.7): it picks up the ranges that were only
 * skipped on suspicion. What still fails waits for the grind. */
static void gentle_return(copier *e, stoptok *stop, cp_filevec *files)
{
	dispatch_buf buf = {0};
	cp_pieces ps = skipped_pieces(files);
	for (size_t i = 0; i < ps.n; i++) {
		if (cp_stopped(e))
			break;
		cp_piece p = ps.v[i];
		cp_file *f = p.f;
		if (atomic_load(&f->failed))
			continue;
		atomic_fetch_add(&f->pins, 1);
		if (cp_ensure_open(e, f, true, NULL) != 0) {
			atomic_fetch_sub(&f->pins, 1);
			continue;
		}
		uint8_t *b = dispatch_aligned_buf(&buf, (size_t)p.n);
		atomic_fetch_add(&f->reads, 1);
		int ek;
		int64_t n = cp_read_at(e, f, b, p.n, p.off, &ek, NULL);
		atomic_fetch_sub(&f->reads, 1);
		atomic_fetch_add(&e->read_bytes, n);
		if (ek == 0 && n == p.n && cp_store(e, f, p.off, b, p.n) == 0) {
			unskip(f, p.off, p.n);
			atomic_fetch_add(&e->sw->returned, p.n);
		}
		atomic_fetch_sub(&f->pins, 1);
	}
	vec_free(&ps);
	dispatch_buf_free(&buf);
}

/* grind gives what still fails v5's treatment (5.7): retries, then bisection
 * down to 4 KiB; what's left is unreadable, for --rescue as in v5. */
static void grind(copier *e, stoptok *stop, cp_filevec *files)
{
	dispatch_buf buf = {0};
	cp_pieces ps = skipped_pieces(files);
	for (size_t i = 0; i < ps.n; i++) {
		if (cp_stopped(e))
			break;
		cp_piece p = ps.v[i];
		cp_file *f = p.f;
		if (atomic_load(&f->failed))
			continue;
		atomic_fetch_add(&f->pins, 1);
		if (cp_ensure_open(e, f, true, NULL) != 0) {
			atomic_fetch_sub(&f->pins, 1);
			continue;
		}
		uint8_t *b = dispatch_aligned_buf(&buf, (size_t)p.n);
		atomic_fetch_add(&f->reads, 1);
		int64_t n = 0;
		int ek = 0;
		for (int attempt = 1;; attempt++) {
			n = cp_read_at(e, f, b, p.n, p.off, &ek, NULL);
			if (n == p.n || attempt >= e->opt.retries || cp_stopped(e))
				break;
			atomic_fetch_add(&e->retries, 1);
			stop_sleep(stop, attempt * 250 * NS_MS);
		}
		atomic_fetch_add(&e->read_bytes, n);
		if (n == p.n) {
			if (cp_store(e, f, p.off, b, p.n) == 0)
				atomic_fetch_add(&e->sw->ground, p.n);
		} else if (cp_stopped(e)) {
			atomic_fetch_sub(&f->reads, 1);
			atomic_fetch_sub(&f->pins, 1);
			break;
		} else if (ek != 2) {
			fail_shrank(f, p.off);
		} else {
			atomic_fetch_add(&e->sw->ground, cp_salvage(e, f, stop, b, p.n, p.off));
		}
		atomic_fetch_sub(&f->reads, 1);
		if (!atomic_load(&f->canceled))
			unskip(f, p.off, p.n); /* read, or narrowed down to what can't be */
		atomic_fetch_sub(&f->pins, 1);
	}
	vec_free(&ps);
	dispatch_buf_free(&buf);
}

/* --- settling beside the sweep --------------------------------------------------- */

static void *settler_main(void *arg)
{
	copier *e = arg;
	cp_sweeper *sw = e->sw;
	void *v;
	while (chan_recv(sw->settle_work, &v)) {
		cp_settle(e, v);
		chan_recv(sw->settle_slots, &v);
		wg_done(&sw->settling);
	}
	return NULL;
}

/* cp_sweep_finish is a spinning source's end of a file the readers are done
 * with: installed beside the sweep, a few at a time, so a read-back
 * (--verify) never holds up one of its three readers. */
void cp_sweep_finish(copier *e, cp_file *f)
{
	cp_sweeper *sw = e->sw;
	atomic_fetch_add(&f->pins, 1);
	if (!atomic_load(&f->failed) && (!atomic_load(&f->canceled) || f->resuming))
		cp_ensure_open(e, f, true, NULL); /* the sweep may have closed it, or never needed to open it */
	cp_forget(e, f);                      /* nothing closes it now */
	atomic_fetch_sub(&f->pins, 1);
	chan_send(sw->settle_slots, (void *)1);
	wg_add(&sw->settling, 1);
	if (!chan_send(sw->settle_work, f)) { /* the settle threads have stopped: settle it here */
		void *v;
		cp_settle(e, f);
		chan_recv(sw->settle_slots, &v);
		wg_done(&sw->settling);
	}
}

/* cp_sweep_all copies from a spinning source: plan, sweep, gentle return,
 * grind. With the ordered writer it closes the writer itself and joins its
 * thread (*writer). */
void cp_sweep_all(copier *e, stoptok *stop, pthread_t *writer, bool have_writer)
{
	cp_sweeper *sw = e->sw;
	atomic_store(&sw->phase, CP_PHASE_SWEEP);
	cp_event_wait(&e->scan_end, stop);
	if (!cp_stopped(e))
		cp_prepare_spinner(e);
	cp_filevec files = sweep_plan(e, stop);
	for (int i = 0; i < CP_SETTLE_SLOTS; i++)
		sw->settlers[i] = thread_start(settler_main, e);
	reader_arg ra[CP_SWEEP_READERS];
	pthread_t readers[CP_SWEEP_READERS];
	for (int i = 0; i < CP_SWEEP_READERS; i++) {
		ra[i] = (reader_arg){e, stop, i};
		readers[i] = thread_start(sweep_reader, &ra[i]);
	}
	admit(e, stop, &files);
	vec_free(&files);
	for (int i = 0; i < CP_SWEEP_READERS; i++)
		pthread_join(readers[i], NULL);
	wg_wait(&sw->settling);
	atomic_store(&e->dispatch_done, true);
	if (e->ordered != NULL) {
		cp_ordered_close(e->ordered);
		if (have_writer)
			pthread_join(*writer, NULL);
	}
	atomic_store(&e->direct, true); /* from here on, writes go straight into the parts */
	pthread_mutex_lock(&sw->mu);
	cp_filevec deferred = sw->deferred;
	memset(&sw->deferred, 0, sizeof sw->deferred);
	pthread_mutex_unlock(&sw->mu);
	if (deferred.n > 0) {
		for (size_t i = 0; i < deferred.n; i++)
			revive(e, deferred.v[i]);
		if (!cp_stopped(e)) {
			atomic_store(&sw->phase, CP_PHASE_RETURN);
			gentle_return(e, stop, &deferred);
		}
		if (!cp_stopped(e)) {
			atomic_store(&sw->phase, CP_PHASE_GRIND);
			grind(e, stop, &deferred);
		}
		for (size_t i = 0; i < deferred.n; i++) {
			cp_file *f = deferred.v[i];
			if (cp_stopped(e))
				atomic_store(&f->canceled, true);
			cp_ensure_open(e, f, true, NULL);
			cp_settle(e, f);
		}
	}
	vec_free(&deferred);
	chan_close(sw->settle_work);
	for (int i = 0; i < CP_SETTLE_SLOTS; i++)
		pthread_join(sw->settlers[i], NULL);
}

/* cp_sweep_snapshot fills in the fields of a spinning source. */
void cp_sweep_snapshot(copier *e, status_snapshot *s)
{
	cp_sweeper *sw = e->sw;
	if (sw == NULL)
		return;
	status_set(&s->phase, atomic_load(&sw->phase));
	s->skipped_ranges = atomic_load(&sw->skipped_ranges);
	s->skipped_bytes = atomic_load(&sw->skipped_bytes);
	s->skip_size = atomic_load(&sw->skip_size);
	s->returned = atomic_load(&sw->returned);
	s->ground = atomic_load(&sw->ground);
	s->sweeps = cp_elevator_sweep_count(&sw->el);
	s->units = atomic_load(&sw->units);
	s->units_in = atomic_load(&sw->units_in);
	pthread_mutex_lock(&sw->unit_mu);
	status_set(&s->unit_now, sw->unit_now);
	pthread_mutex_unlock(&sw->unit_mu);
	status_set(&s->erc, atomic_load(&sw->erc));
}
