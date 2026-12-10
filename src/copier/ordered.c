/* ordered.c: the ordered writer (spec v6.2 5.4 and 5.8): how a spinning
 * destination is written. Its one head should only ever move forward through
 * new files, so one writer goes through S, every file to copy in the
 * destination's layout order, and writes each file in one run from its
 * start, into space reserved for the whole file at once (contiguous where the
 * file system can). The readers run ahead of it: what they read waits in the
 * reorder buffer (RAM, then a scratch SSD) until the writer reaches it.
 *
 * Nothing is written until the walk has made every destination directory
 * (the skeleton), so the head finishes with the catalog first. Flushes come
 * in batches, not per file: a batch ends at 256 MiB, 1,000 files or 2
 * seconds, whichever comes first; then one flush for the whole batch
 * (F_FULLFSYNC, which also empties the drive's cache), then all the renames,
 * then all the attributes, so the journal is visited once per batch. A file
 * in a batch is a hidden part until its batch is flushed, and a file still
 * being written at a batch's end gets its .map then (the 2-second .map of v5
 * is folded into the batch), so a crash loses at most the last batch, and
 * nothing looks complete that isn't. With --verify, a batch is read back past
 * the cache once the next one has been written (so the drive's own cache has
 * moved on), and only then installed. */
#include "copier/internal.h"
#include "nocache/nocache.h"
#include "tag/tag.h"

#include <fcntl.h>
#include <unistd.h>

void cp_fd_split(int limit, bool ordered, bool verify, int *max_open, int *batch_files)
{
	/* Without the ordered writer, each file being copied holds its source
	 * and its part, so the readers' half pays for both. */
	int budget = QC_MAX(2, limit - QC_FD_RESERVE);
	*max_open = QC_MAX(1, QC_MIN(DISPATCH_MAX_OPEN_FILES, budget / 2));
	*batch_files = ordered ? QC_MAX(1, QC_MIN(CP_BATCH_FILES, budget / 2 / (verify ? 2 : 1))) : CP_BATCH_FILES;
}

cp_ordered *cp_ordered_new(copier *e, int64_t ram, cp_scratch *sc)
{
	cp_ordered *w = xcalloc(1, sizeof *w);
	w->e = e;
	w->ram = ram;
	w->scratch = sc;
	int max_open;
	cp_fd_split(fd_limit(), true, e->opt.verify, &max_open, &w->batch_files);
	pthread_mutex_init(&w->mu, NULL);
	pthread_cond_init(&w->cond, NULL);
	return w;
}

static void obuf_free(cp_ordered *w, cp_obuf *ob, bool drop)
{
	for (size_t i = 0; i < ob->data.cap; i++) {
		if (ob->data.used[i] != 1)
			continue;
		cp_chunk_ref *ref = ob->data.vals[i];
		if (drop && ref->seg != NULL && w->scratch != NULL)
			cp_scratch_drop(w->scratch, ref->seg, ref->n);
		free(ref->b);
		free(ref);
	}
	cp_map_free(&ob->data);
	vec_free(&ob->holes);
	free(ob);
}

void cp_ordered_free(cp_ordered *w)
{
	if (w == NULL)
		return;
	for (size_t i = w->qhead; i < w->queue.n; i++) {
		cp_file *f = w->queue.v[i];
		if (f != NULL && f->ob != NULL) {
			obuf_free(w, f->ob, false);
			f->ob = NULL;
		}
	}
	vec_free(&w->queue);
	for (size_t i = 0; i < w->later.n; i++)
		free(w->later.v[i].path);
	vec_free(&w->later);
	vec_free(&w->batch);
	vec_free(&w->verify);
	vec_free(&w->open);
	pthread_mutex_destroy(&w->mu);
	pthread_cond_destroy(&w->cond);
	free(w);
}

/* cp_ordered_capacity is RAM plus scratch. */
int64_t cp_ordered_capacity(cp_ordered *w)
{
	int64_t c = w->ram;
	if (w->scratch != NULL)
		c += w->scratch->cap;
	return c;
}

/* cp_ordered_enqueue adds f to S (files arrive in S order). */
void cp_ordered_enqueue(cp_ordered *w, cp_file *f)
{
	pthread_mutex_lock(&w->mu);
	vec_push(&w->queue, f);
	f->ob = xcalloc(1, sizeof *f->ob);
	cp_map_init(&f->ob->data);
	pthread_mutex_unlock(&w->mu);
	pthread_cond_broadcast(&w->cond);
}

/* cp_ordered_put buffers a chunk the readers read: in RAM while the budget
 * lasts, then in scratch. */
int cp_ordered_put(cp_ordered *w, cp_file *f, int64_t off, const void *b, int64_t n, qerr *err)
{
	if (n == 0)
		return 0;
	pthread_mutex_lock(&w->mu);
	bool in_ram = w->held_ram + n <= w->ram || w->scratch == NULL;
	if (in_ram)
		w->held_ram += n;
	pthread_mutex_unlock(&w->mu);
	cp_chunk_ref *ref = xcalloc(1, sizeof *ref);
	ref->n = n;
	if (in_ram) {
		ref->b = xmalloc((size_t)n);
		memcpy(ref->b, b, (size_t)n);
	} else {
		if (cp_scratch_put(w->scratch, b, n, &ref->seg, &ref->at, err) != 0) {
			free(ref);
			return -1;
		}
		atomic_store(&w->scratch_now, cp_scratch_used(w->scratch));
		atomic_fetch_add(&w->scratch_total, n);
	}
	pthread_mutex_lock(&w->mu);
	cp_obuf *ob = f->ob;
	if (ob == NULL) { /* already settled (failed): drop it */
		if (in_ram)
			w->held_ram -= n;
		else
			cp_scratch_drop(w->scratch, ref->seg, n);
		pthread_mutex_unlock(&w->mu);
		free(ref->b);
		free(ref);
		return 0;
	}
	bool had;
	cp_chunk_ref *old = cp_map_get(&ob->data, (uint64_t)off, &had);
	if (had) { /* Go's map assignment replaces it, its bytes still counted */
		free(old->b);
		free(old);
	}
	cp_map_put(&ob->data, (uint64_t)off, ref);
	w->held += n;
	atomic_store(&w->held_now, w->held);
	if (w->held > atomic_load(&w->held_peak))
		atomic_store(&w->held_peak, w->held);
	pthread_mutex_unlock(&w->mu);
	pthread_cond_broadcast(&w->cond);
	return 0;
}

/* cp_ordered_hole says nothing will come for [off, off+n) of f in this
 * pass. */
void cp_ordered_hole(cp_ordered *w, cp_file *f, int64_t off, int64_t n)
{
	pthread_mutex_lock(&w->mu);
	if (f->ob != NULL)
		cp_ranges_add(&f->ob->holes, off, n);
	pthread_mutex_unlock(&w->mu);
	pthread_cond_broadcast(&w->cond);
}

/* cp_ordered_reader_done: the readers have finished with f. */
void cp_ordered_reader_done(cp_ordered *w, cp_file *f)
{
	pthread_mutex_lock(&f->io_mu);
	if (f->sf >= 0) {
		close(f->sf);
		f->sf = -1;
	}
	pthread_mutex_unlock(&f->io_mu);
	pthread_mutex_lock(&w->mu);
	if (f->ob != NULL)
		f->ob->read_done = true;
	pthread_mutex_unlock(&w->mu);
	pthread_cond_broadcast(&w->cond);
}

/* cp_ordered_close: no more files will come. */
void cp_ordered_close(cp_ordered *w)
{
	pthread_mutex_lock(&w->mu);
	w->no_more = true;
	pthread_mutex_unlock(&w->mu);
	pthread_cond_broadcast(&w->cond);
}

/* room_locked says whether n more bytes may be read ahead: what's held, plus
 * what reads in flight will bring, must fit the buffer. The caller holds
 * w->mu. */
static bool room_locked(cp_ordered *w, int64_t inflight, int64_t n)
{
	return w->held + inflight + n <= cp_ordered_capacity(w);
}

/* head_region is the region the writer needs next: the lowest one with work
 * left in the file it's on, while that has fewer than CP_HEAD_DEPTH reads
 * out. Destination order wins: it goes ahead of every lane, and within
 * CP_HEAD_DEPTH chunks of where the writer is, past the buffer's budget too,
 * so the writer can't wait on a buffer full of later files. Further ahead,
 * the budget holds (room says whether the buffer has room for one more
 * read). */
static dispatch_region *head_region(cp_ordered *w, int64_t chunk, bool room)
{
	pthread_mutex_lock(&w->mu);
	dispatch_region *out = NULL;
	if (!w->started)
		goto done; /* still the skeleton: the writer isn't waiting on anything yet */
	for (size_t i = w->qhead; i < w->queue.n; i++) {
		cp_file *f = w->queue.v[i];
		if (atomic_load(&f->failed) || atomic_load(&f->canceled))
			continue; /* the writer will settle it and move on */
		size_t nr;
		dispatch_region *const *rs = dispatch_file_regions(&f->dp, &nr);
		for (size_t k = 0; k < nr; k++) {
			dispatch_region *r = rs[k];
			if (dispatch_region_exhausted(r) || dispatch_region_left(r) == 0)
				continue;
			int64_t off;
			bool ok = dispatch_region_next_off(r, &off);
			bool near = ok && off < f->ob->cursor + CP_HEAD_DEPTH * chunk;
			if (dispatch_region_inflight(r) < CP_HEAD_DEPTH && (room || near))
				out = r;
			goto done; /* else its next bytes are on their way, or it's too far ahead for the budget */
		}
		goto done; /* all read: what's next for the writer is in flight or buffered */
	}
done:
	pthread_mutex_unlock(&w->mu);
	return out;
}

/* cp_ordered_ahead is the dispatcher's hook (dispatch_ahead): the writer's
 * next bytes go ahead of every lane, and the rest is read ahead only while
 * the buffer has room. */
dispatch_region *cp_ordered_ahead(void *ctx, int64_t chunk, int64_t inflight, bool *room)
{
	cp_ordered *w = ctx;
	pthread_mutex_lock(&w->mu);
	*room = room_locked(w, inflight, chunk);
	pthread_mutex_unlock(&w->mu);
	return head_region(w, chunk, *room);
}

static void do_meta(int op, const char *path, bool keep)
{
	if (op == CP_META_TAG_ADD)
		tag_add(path, NULL);
	else
		tag_remove(path, keep, NULL);
}

/* cp_ordered_meta_later does a metadata write (the yellow tag) at the end of
 * the batch, so none lands in the middle of one; before writing has begun
 * (the skeleton), it's done now. */
void cp_ordered_meta_later(cp_ordered *w, int op, const char *path, bool keep)
{
	pthread_mutex_lock(&w->mu);
	if (!w->started || w->finished) {
		pthread_mutex_unlock(&w->mu);
		do_meta(op, path, keep);
		return;
	}
	vec_push(&w->later, ((cp_meta_op){op, xstrdup(path), keep}));
	pthread_mutex_unlock(&w->mu);
}

static void run_later(cp_ordered *w)
{
	pthread_mutex_lock(&w->mu);
	cp_meta_ops later = w->later;
	memset(&w->later, 0, sizeof w->later);
	pthread_mutex_unlock(&w->mu);
	for (size_t i = 0; i < later.n; i++) {
		do_meta(later.v[i].op, later.v[i].path, later.v[i].keep);
		free(later.v[i].path);
	}
	vec_free(&later);
}

/* step is what the writer does next. */
enum {
	STEP_WRITE,    /* write ref at off of f */
	STEP_COMPLETE, /* every byte of f is written */
	STEP_SETTLE,   /* f is finished some other way: failed, canceled, or with holes */
	STEP_FLUSH,    /* the batch is due */
	STEP_DONE,     /* nothing left */
};

typedef struct {
	int kind;
	cp_file *f;
	int64_t off;
	cp_chunk_ref *ref;
} step;

/* advance moves f's cursor past what's already on the disk (written, or from
 * an earlier run) and past holes. */
static void advance(cp_file *f, cp_obuf *ob)
{
	pthread_mutex_lock(&f->range_mu);
	for (bool moved = true; moved;) {
		moved = false;
		const cp_ranges *sets[2] = {&f->done_set, &ob->holes};
		for (int k = 0; k < 2; k++) {
			for (size_t i = 0; i < sets[k]->n; i++) {
				cp_span s = sets[k]->v[i];
				if (s.off <= ob->cursor && ob->cursor < cp_span_end(s)) {
					ob->cursor = cp_span_end(s);
					moved = true;
				}
			}
		}
	}
	pthread_mutex_unlock(&f->range_mu);
}

/* release takes a buffered chunk off the books; the caller holds w->mu. */
static void release_ref(cp_ordered *w, const cp_chunk_ref *ref)
{
	w->held -= ref->n;
	if (ref->seg == NULL)
		w->held_ram -= ref->n;
	atomic_store(&w->held_now, w->held);
}

/* drop_buffered takes what the buffer holds of f off the books and frees it
 * (left over: a failed or canceled file's); the caller holds w->mu. */
static void drop_buffered(cp_ordered *w, cp_file *f)
{
	cp_obuf *ob = f->ob;
	if (ob == NULL)
		return;
	for (size_t i = 0; i < ob->data.cap; i++)
		if (ob->data.used[i] == 1)
			release_ref(w, ob->data.vals[i]);
	obuf_free(w, ob, true);
	f->ob = NULL;
}

/* pop takes the head file out of the queue; the caller holds w->mu. */
static step pop(cp_ordered *w, int kind)
{
	cp_file *f = w->queue.v[w->qhead];
	w->queue.v[w->qhead++] = NULL;
	if (w->qhead > 1024 && w->qhead * 2 > w->queue.n) {
		memmove(w->queue.v, w->queue.v + w->qhead, (w->queue.n - w->qhead) * sizeof w->queue.v[0]);
		w->queue.n -= w->qhead;
		w->qhead = 0;
	}
	drop_buffered(w, f);
	return (step){.kind = kind, .f = f};
}

static bool batch_due(cp_ordered *w)
{
	if (w->b_files == 0 && w->b_bytes == 0 && w->later.n == 0 && w->verify.n == 0)
		return false;
	if (w->b_bytes >= CP_BATCH_BYTES || w->b_files >= w->batch_files)
		return true;
	return w->b_start != 0 && mono_ns() - w->b_start >= CP_BATCH_TIME;
}

/* wait waits for the readers, or a quarter of the batch time (Go's ticker
 * woke the writer that often, so a batch that's due is noticed). The caller
 * holds w->mu. */
static void wait_readers(cp_ordered *w)
{
	atomic_store(&w->waiting, true);
	cond_wait_ns(&w->cond, &w->mu, CP_BATCH_TIME / 4);
	atomic_store(&w->waiting, false);
}

/* next waits for the writer's next step. */
static step next_step(cp_ordered *w, stoptok *stop)
{
	pthread_mutex_lock(&w->mu);
	step s;
	for (;;) {
		if (cp_stopped(w->e)) {
			s = (step){.kind = STEP_DONE};
			break;
		}
		if (batch_due(w)) {
			s = (step){.kind = STEP_FLUSH};
			break;
		}
		if (w->qhead == w->queue.n) {
			if (w->no_more) {
				s = (step){.kind = STEP_DONE};
				break;
			}
			wait_readers(w);
			continue;
		}
		cp_file *f = w->queue.v[w->qhead];
		cp_obuf *ob = f->ob;
		if (atomic_load(&f->failed) || atomic_load(&f->canceled)) {
			if (ob->read_done) {
				s = pop(w, STEP_SETTLE);
				break;
			}
			wait_readers(w);
			continue;
		}
		advance(f, ob);
		if (ob->cursor >= f->size) {
			if (!ob->read_done) {
				wait_readers(w);
				continue;
			}
			s = pop(w, ob->holes.n > 0 ? STEP_SETTLE : STEP_COMPLETE);
			break;
		}
		bool ok;
		cp_chunk_ref *ref = cp_map_get(&ob->data, (uint64_t)ob->cursor, &ok);
		if (ok) {
			cp_map_del(&ob->data, (uint64_t)ob->cursor);
			release_ref(w, ref);
			s = (step){.kind = STEP_WRITE, .f = f, .off = ob->cursor, .ref = ref};
			break;
		}
		if (ob->read_done) {
			/* The readers are done and the next bytes never came: the run is
			 * stopping, or a read failed in a way the file's failure records. */
			atomic_store(&f->canceled, true);
			s = pop(w, STEP_SETTLE);
			break;
		}
		wait_readers(w);
	}
	pthread_mutex_unlock(&w->mu);
	return s;
}

static void drop_open(cp_ordered *w, cp_file *f)
{
	for (size_t i = 0; i < w->open.n; i++) {
		if (w->open.v[i] == f) {
			memmove(&w->open.v[i], &w->open.v[i + 1], (w->open.n - i - 1) * sizeof w->open.v[0]);
			w->open.n--;
			return;
		}
	}
}

/* open_part opens f's part for writing and reserves room for all of it. */
static int open_part(cp_ordered *w, cp_file *f, qerr *err)
{
	int df = cp_open_part_file(w->e, f, err);
	if (df < 0)
		return -1;
	if (!w->e->opt.cached)
		nocache_set(df);
	struct stat st;
	if (fstat(df, &st) == 0)
		cp_preallocate(df, f->size - st.st_size);
	pthread_mutex_lock(&f->io_mu);
	f->df = df;
	pthread_mutex_unlock(&f->io_mu);
	vec_push(&w->open, f);
	return 0;
}

static void write_step(cp_ordered *w, cp_file *f, int64_t off, cp_chunk_ref *ref)
{
	copier *e = w->e;
	uint8_t *b = ref->b;
	qerr err = {0};
	if (ref->seg != NULL) {
		if ((b = cp_scratch_take(w->scratch, ref->seg, ref->at, ref->n, &err)) == NULL) {
			cp_file_fail(f, "scratch", err.msg);
			goto out;
		}
		atomic_store(&w->scratch_now, cp_scratch_used(w->scratch));
	}
	if (atomic_load(&f->failed))
		goto out;
	if (f->df < 0 && open_part(w, f, &err) != 0) {
		cp_file_fail(f, "open", err.msg);
		goto out;
	}
	size_t done = 0;
	while (done < (size_t)ref->n) {
		ssize_t k = pwrite(f->df, b + done, (size_t)ref->n - done, off + (int64_t)done);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			qerr_sys(&err, errno, "write", f->tmp);
			cp_write_failed(e, f, &err);
			goto out;
		}
		done += (size_t)k;
	}
	if (w->on_write != NULL)
		w->on_write(w->on_write_ctx, f->show, off, ref->n, atomic_load(&e->scanning));
	cp_feed(e, f, off, b, ref->n);
	cp_add_done(e, f, off, ref->n);
	cp_counted(e, f, ref->n);
	w->b_bytes += ref->n;
out:
	if (b != ref->b)
		free(b);
	free(ref->b);
	free(ref);
}

static void writer_settle(cp_ordered *w, cp_file *f);

/* complete: every byte of f is written, and it joins the batch. */
static void complete(cp_ordered *w, cp_file *f)
{
	copier *e = w->e;
	qerr err = {0};
	if (f->df < 0) { /* nothing to write: an empty file, or all from an earlier run */
		if (open_part(w, f, &err) != 0) {
			cp_file_fail(f, "open", err.msg);
			writer_settle(w, f);
			return;
		}
	}
	struct stat st;
	if (fstat(f->df, &st) == 0 && st.st_size != f->size && ftruncate(f->df, f->size) != 0) {
		qerr_sys(&err, errno, "truncate", f->tmp);
		cp_write_failed(e, f, &err);
		writer_settle(w, f);
		return;
	}
	drop_open(w, f); /* finished writing: from here it's the batch's */
	vec_push(&w->batch, f);
	w->b_files++;
}

/* writer_settle finishes a file that won't be installed whole now: v5's way
 * (its part kept with a map, discarded, or with --rescue installed with
 * zeros). A file the writer never had to write to (all of it from an earlier
 * run, or unreadable) still has its part opened, so it can be kept or
 * installed. */
static void writer_settle(cp_ordered *w, cp_file *f)
{
	if (f->df < 0 && !atomic_load(&f->failed) && !atomic_load(&f->canceled)) {
		qerr err = {0};
		if (open_part(w, f, &err) != 0)
			cp_file_fail(f, "open", err.msg);
	}
	drop_open(w, f);
	cp_settle(w->e, f);
}

/* counts finishes a file's books, as cp_settle does for v5's files, and lets
 * it go. */
static void counts(cp_ordered *w, cp_file *f, bool ok)
{
	copier *e = w->e;
	pthread_mutex_lock(&e->mu);
	cp_map_del(&e->active, (uint64_t)(uintptr_t)f);
	pthread_mutex_unlock(&e->mu);
	if (f->hash != NULL) {
		pthread_mutex_lock(&f->hash->mu);
		cp_drop_held(e, f->hash);
		pthread_mutex_unlock(&f->hash->mu);
	}
	if (!ok) {
		pthread_mutex_lock(&f->err_mu);
		cp_log_err(e, f->fail_op, f->src, f->fail_err);
		pthread_mutex_unlock(&f->err_mu);
		atomic_fetch_add(&e->files_failed, 1);
		atomic_fetch_sub(&e->bytes_done, atomic_load(&f->done));
		atomic_fetch_add(&e->bytes_failed, f->size);
	} else {
		atomic_fetch_add(&e->files_done, 1);
		cp_after_install(e, f, true);
	}
	cp_retire(e, f);
}

/* landed checks where a flushed batch's files sit on the destination: each in
 * one piece, right after the one before (the layout depends on the file
 * system placing new files that way; HFS+ mostly does, but doesn't
 * promise). */
static void landed(cp_ordered *w, const cp_filevec *fs)
{
	extent_vec es = {0};
	for (size_t i = 0; i < fs->n; i++) {
		cp_file *f = fs->v[i];
		if (extent_of(f->df, f->size, &es, NULL) != 0 || es.n == 0)
			continue;
		if (es.n > 1)
			atomic_fetch_add(&w->split, 1);
		if (w->last_end > 0) {
			if (es.v[0].physical == w->last_end)
				atomic_fetch_add(&w->adjacent, 1);
			else
				atomic_fetch_add(&w->apart, 1);
		}
		w->last_end = extent_end(es.v[es.n - 1]);
	}
	vec_free(&es);
}

/* install puts a flushed batch in place: all the renames, then all the
 * attributes, modes and times. */
static void install_batch(cp_ordered *w, const cp_filevec *fs)
{
	copier *e = w->e;
	for (size_t i = 0; i < fs->n; i++) {
		cp_file *f = fs->v[i];
		if (atomic_load(&f->failed))
			continue;
		if (rename(f->tmp, f->dst) != 0) {
			char t[128];
			char *msg = xasprintf("rename %s %s: %s", f->tmp, f->dst, cp_errno_text(errno, t));
			cp_file_fail(f, "finish", msg);
			free(msg);
		}
	}
	for (size_t i = 0; i < fs->n; i++) {
		cp_file *f = fs->v[i];
		pthread_mutex_lock(&f->io_mu);
		bool had_part = f->df >= 0;
		if (had_part) {
			close(f->df);
			f->df = -1;
		}
		f->closed = true;
		pthread_mutex_unlock(&f->io_mu);
		if (f->tmp != NULL)
			cp_release_tmp(e, f->tmp);
		if (atomic_load(&f->failed)) {
			if (had_part)
				unlink(f->tmp);
			if (f->base != NULL) {
				char *mp = cp_map_path(f->base);
				unlink(mp);
				free(mp);
			}
			counts(w, f, false);
			continue;
		}
		qerr err = {0};
		if (cp_copy_xattrs(e, f, f->dst, &err) != 0)
			cp_log_errf(e, "xattr", f->src, "extended attributes not all copied: %s", err.msg);
		if (f->part_tagged)
			tag_remove(f->dst, cp_src_yellow(e, f), NULL);
		if (chmod(f->dst, f->mode & 07777) != 0) {
			qerr_sys(&err, errno, "chmod", f->dst);
			cp_log_err(e, "chmod", f->dst, err.msg);
		}
		if (cp_chtimes(f->dst, f->mtime, &err) != 0)
			cp_log_err(e, "times", f->dst, err.msg);
		if (f->base != NULL && (f->resuming || f->mapped)) {
			char *mp = cp_map_path(f->base);
			unlink(mp);
			free(mp);
		}
		if (f->patch.n > 0) {
			char *tb = cp_tmp_base(e, f->dst), *mk = cp_marker_path(tb);
			unlink(mk); /* whole now */
			free(tb);
			free(mk);
		}
		counts(w, f, true);
	}
}

/* end_batch flushes the batch, saves the maps of files still being written,
 * and installs: this batch, or with --verify the one before, once read
 * back. */
static void end_batch(cp_ordered *w)
{
	copier *e = w->e;
	int64_t t0 = mono_ns();
	/* One flush for the batch: each file's own metadata, then one full flush,
	 * which also empties the drive's cache. */
	int any = -1;
	for (size_t i = 0; i < w->batch.n; i++) {
		cp_file *f = w->batch.v[i];
		if (fsync(f->df) != 0) {
			qerr err = {0};
			char t[128];
			qerr_set(&err, errno, "%s", cp_errno_text(errno, t));
			cp_write_failed(e, f, &err);
		}
		any = f->df;
	}
	for (size_t i = 0; i < w->open.n; i++)
		if (w->open.v[i]->df >= 0)
			any = w->open.v[i]->df;
	if (any >= 0) {
		int code = cp_full_sync(any);
		if (code != 0 && cp_disk_error(code)) {
			char t[128];
			char *why = xasprintf("a flush failed: %s", cp_errno_text(code, t));
			cp_dst_trouble(e, why);
			free(why);
		}
	}
	landed(w, &w->batch);
	/* Files still being written: their maps, now that the disk has what they
	 * claim. A part that will outlive the batch wears the yellow tag. */
	for (size_t i = 0; i < w->open.n; i++) {
		cp_file *f = w->open.v[i];
		pthread_mutex_lock(&f->range_mu);
		bool dirty = f->dirty;
		pthread_mutex_unlock(&f->range_mu);
		if (f->df < 0 || f->base == NULL || !dirty)
			continue;
		pthread_mutex_lock(&f->io_mu);
		cp_save_progress(e, f, NULL);
		pthread_mutex_unlock(&f->io_mu);
		if (!f->part_tagged && tag_enabled) {
			f->part_tagged = true;
			tag_add(f->tmp, NULL);
		}
	}
	cp_filevec install = w->batch;
	memset(&w->batch, 0, sizeof w->batch);
	if (e->opt.verify) {
		cp_filevec readback = install;
		install = w->verify;
		w->verify = readback;
		for (size_t i = 0; i < install.n; i++) {
			cp_file *f = install.v[i];
			qerr err = {0};
			if (cp_verify_part(e, f, f->df, &err) != 0)
				cp_file_fail(f, "verify", err.msg);
		}
	}
	size_t installed = install.n;
	install_batch(w, &install);
	vec_free(&install);
	run_later(w);
	w->b_bytes = 0;
	w->b_files = 0;
	w->b_start = 0;
	if (installed > 0 || any >= 0) {
		atomic_fetch_add(&w->batches, 1);
		atomic_fetch_add(&w->flush_time, mono_ns() - t0);
	}
}

/* stop_all settles whatever is left when the writer stops: the run was
 * stopped, so each part keeps what it has for the next run. */
static void stop_all(cp_ordered *w)
{
	pthread_mutex_lock(&w->mu);
	while (!w->no_more)
		pthread_cond_wait(&w->cond, &w->mu); /* the readers are still finishing */
	cp_filevec rest = {0};
	for (size_t i = w->qhead; i < w->queue.n; i++)
		vec_push(&rest, w->queue.v[i]);
	w->queue.n = 0;
	w->qhead = 0;
	pthread_mutex_unlock(&w->mu);
	for (size_t i = 0; i < rest.n; i++) {
		cp_file *f = rest.v[i];
		atomic_store(&f->canceled, true);
		pthread_mutex_lock(&w->mu);
		drop_buffered(w, f);
		pthread_mutex_unlock(&w->mu);
		writer_settle(w, f);
	}
	vec_free(&rest);
	/* not reached on a clean end */
	for (size_t i = 0; i < w->batch.n; i++) {
		atomic_store(&w->batch.v[i]->canceled, true);
		writer_settle(w, w->batch.v[i]);
	}
	for (size_t i = 0; i < w->verify.n; i++) {
		atomic_store(&w->verify.v[i]->canceled, true);
		writer_settle(w, w->verify.v[i]);
	}
	vec_free(&w->batch);
	vec_free(&w->verify);
}

/* cp_ordered_run is the writer thread. It returns once every file is written
 * and installed, or kept for a rerun when the run stops. */
void cp_ordered_run(cp_ordered *w, stoptok *stop, cp_event *skeleton)
{
	cp_event_wait(skeleton, stop);
	pthread_mutex_lock(&w->mu);
	w->started = true;
	pthread_mutex_unlock(&w->mu);
	run_later(w);
	for (;;) {
		step s = next_step(w, stop);
		if (w->b_start == 0 && s.kind != STEP_FLUSH && s.kind != STEP_DONE)
			w->b_start = mono_ns();
		switch (s.kind) {
		case STEP_WRITE:
			write_step(w, s.f, s.off, s.ref);
			break;
		case STEP_COMPLETE:
			complete(w, s.f);
			break;
		case STEP_SETTLE:
			writer_settle(w, s.f);
			break;
		case STEP_FLUSH:
			end_batch(w);
			break;
		case STEP_DONE:
			end_batch(w);
			end_batch(w); /* --verify: the last batch is read back now */
			pthread_mutex_lock(&w->mu);
			w->finished = true;
			pthread_mutex_unlock(&w->mu);
			stop_all(w);
			return;
		}
	}
}
