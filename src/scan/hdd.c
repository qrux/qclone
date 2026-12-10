/* hdd.c: reading a file, its after-read check (5.18.3), and a spinning
 * source's reader (5.7): the walk is done; files go in disk order, whole,
 * start to end; a stall defers that file to a patient second pass. */
#include "scan/internal.h"

#include "nocache/nocache.h"
#include "ui/ui.h"

#include <unistd.h>

void reading_init(scan_reading *r, scan *s, scan_file *f)
{
	memset(r, 0, sizeof *r);
	r->f = f;
	r->st = stream_new(s, f);
	r->fd = -1;
	pthread_mutex_init(&r->mu, NULL);
}

void reading_destroy(scan_reading *r)
{
	if (r->fd >= 0)
		close(r->fd);
	r->fd = -1;
	stream_free(r->st);
	r->st = NULL;
	rate_meter_free(r->meter);
	r->meter = NULL;
	pthread_mutex_destroy(&r->mu);
}

#define ERR_CHANGED "it changed: it isn't the file the walk found"

/* scan_open_read opens the file to read (5.2.6) and checks it's the one the
 * walk saw: the descriptor, or -1 with err (*changed: it's another file). */
int scan_open_read(scan *s, scan_file *f, qerr *err, bool *changed)
{
	if (changed)
		*changed = false;
	char *path = scan_path_of(s, f->open);
	int fd = s->fsys.open_file(s->fsys.ctx, path, SCAN_READ_FLAGS, err);
	if (fd < 0) {
		free(path);
		return -1;
	}
	struct stat st;
	if (fstat(fd, &st) != 0) {
		qerr_sys(err, errno, "stat", path);
		close(fd);
		free(path);
		return -1;
	}
	free(path);
	if (!S_ISREG(st.st_mode) || !scan_same_file(scan_meta_of(&st), f->m)) {
		close(fd);
		if (changed)
			*changed = true;
		return qerr_set(err, 0, ERR_CHANGED);
	}
	if (!s->opt.cached)
		nocache_set(fd);
	return fd;
}

/* scan_read_at reads n bytes at off of f through its group's simulated disk,
 * if it has one: the bytes read (short only at the end of the file), or -1
 * with err. */
ssize_t scan_read_at(scan *s, scan_file *f, int fd, void *b, size_t n, int64_t off, qerr *err)
{
	if (sim_drive_ok(&f->group->drive)) {
		char *p = scan_path_of(s, f->open);
		ssize_t r = sim_drive_read_at(&f->group->drive, p, f->m.size, fd, b, n, off, err);
		free(p);
		return r;
	}
	ssize_t r = pread_full(fd, b, n, (off_t)off);
	if (r < 0) {
		char *p = scan_path_of(s, f->open);
		qerr_sys(err, errno, "read", p);
		free(p);
	}
	return r;
}

/* scan_after_read is the check after a file's last read (5.18.3): fstat
 * must show the size, modification time and change time the walk's lstat
 * saw. */
bool scan_after_read(int fd, scan_file *f)
{
	struct stat st;
	if (fd < 0 || fstat(fd, &st) != 0)
		return false;
	scan_meta m = scan_meta_of(&st);
	return scan_same_file(m, f->m) && m.size == f->m.size && m.mtime == f->m.mtime && m.ctime == f->m.ctime;
}

/* scan_finish_read ends a file that every byte was read of: the after-read
 * check, then it's counted (or listed as changed). */
void scan_finish_read(scan *s, scan_reading *r)
{
	bool ok = !atomic_load(&r->short_read) && scan_after_read(r->fd, r->f) && stream_end(r->st);
	if (!ok) {
		stream_drop(r->st);
		atomic_store(&r->f->state, ST_CHANGED);
		atomic_fetch_add(&s->c.changed, 1);
		char *p = scan_path_of(s, r->f->open);
		errlog_log(s->errs, "read", p,
		           "changed while it was read (its size, modification time or change time moved, or a read came up "
		           "short); not counted");
		free(p);
		if (s->opt.mode == SCAN_RECORD)
			scan_record_kept(s, r->f);
		return;
	}
	atomic_fetch_add(&r->f->group->files_read, 1);
	atomic_fetch_add(&s->c.files_read, 1);
	if (s->opt.mode == SCAN_RECORD)
		scan_record_write(s, r);
	scan_complete(s, r->st);
}

void scan_unreadable(scan *s, scan_file *f, const qerr *err)
{
	atomic_store(&f->state, ST_UNREADABLE);
	atomic_fetch_add(&s->c.unreadable, 1);
	char buf[128];
	char *msg = xasprintf("can't be read: %s; not counted", scan_why(err, buf));
	char *p = scan_path_of(s, f->open);
	errlog_log(s->errs, "read", p, msg);
	free(p);
	free(msg);
	if (s->opt.mode == SCAN_RECORD)
		scan_record_kept(s, f);
}

/* scan_open_failed records a file that couldn't be opened: changed (it
 * isn't the file the walk found), or unreadable. */
void scan_open_failed(scan *s, scan_file *f, const qerr *err, bool changed)
{
	if (!changed) {
		scan_unreadable(s, f, err);
		return;
	}
	atomic_store(&f->state, ST_CHANGED);
	atomic_fetch_add(&s->c.changed, 1);
	char *p = scan_path_of(s, f->open);
	errlog_log(s->errs, "open", p, err->msg);
	free(p);
	if (s->opt.mode == SCAN_RECORD)
		scan_record_kept(s, f);
}

typedef struct {
	scan_file *f;
	size_t i;
} ordered;

static int by_disk(const void *a, const void *b)
{
	const ordered *x = a, *y = b;
	const scan_file *fa = x->f, *fb = y->f;
	if (fa->extents.n > 0 && fb->extents.n > 0) {
		if (fa->extents.v[0].physical != fb->extents.v[0].physical)
			return fa->extents.v[0].physical < fb->extents.v[0].physical ? -1 : 1;
	} else if (fa->extents.n > 0) {
		return -1;
	} else if (fb->extents.n > 0) {
		return 1;
	} else if (fa->key != fb->key) {
		return fa->key < fb->key ? -1 : 1;
	}
	return x->i < y->i ? -1 : x->i > y->i; /* stable */
}

/* scan_disk_order sorts a spinning disk's files by the device offset of
 * their first byte, one way, upward; files the file system won't map go
 * after, in walk order (5.7.2). */
void scan_disk_order(scan_file **files, size_t n)
{
	if (n < 2)
		return;
	ordered *o = xmalloc(n * sizeof *o);
	for (size_t i = 0; i < n; i++)
		o[i] = (ordered){files[i], i};
	qsort(o, n, sizeof *o, by_disk);
	for (size_t i = 0; i < n; i++)
		files[i] = o[i].f;
	free(o);
}

/* --- the spinning disk's reader ------------------------------------------------ */

typedef struct {
	scan_reading *r;
	int64_t off;
	int64_t n;
} hdd_job;

typedef struct hdd_reading {
	scan_reading r;
	bool settled; /* its last read is back and it's closed (under hdd.mu) */
} hdd_reading;

typedef struct {
	scan *s;
	scan_group *g;
	pthread_mutex_t mu;
	scan_file **todo;
	size_t ntodo, next; /* index into todo */
	hdd_reading *cur;
	VEC(scan_file *) deferred;
	pthread_mutex_t inflight_mu;
	struct {
		scan_reading *r;
		int64_t at;
	} inflight[SCAN_HDD_READERS]; /* each reader's read in flight (r NULL: none) */
	stoptok stop_watch;
} hdd;

static void free_hdd_reading(hdd_reading *h)
{
	reading_destroy(&h->r);
	free(h);
}

/* take hands out the next read: the rest of the file in hand, or the start
 * of the next one. */
static bool take(hdd *h, hdd_job *j)
{
	scan *s = h->s;
	pthread_mutex_lock(&h->mu);
	while (!scan_ctx_done(s)) {
		scan_reading *cur = h->cur ? &h->cur->r : NULL;
		if (cur != NULL && !atomic_load(&cur->deferred) && !atomic_load(&cur->failed)) {
			pthread_mutex_lock(&cur->mu);
			if (!cur->closed && cur->issued < cur->f->m.size) {
				int64_t n = QC_MIN((int64_t)SCAN_HDD_READ, cur->f->m.size - cur->issued);
				*j = (hdd_job){cur, cur->issued, n};
				cur->issued += n;
				cur->inflight++;
				pthread_mutex_unlock(&cur->mu);
				pthread_mutex_unlock(&h->mu);
				return true;
			}
			pthread_mutex_unlock(&cur->mu);
		}
		if (h->next >= h->ntodo)
			break;
		scan_file *f = h->todo[h->next++];
		if (h->cur != NULL && h->cur->settled)
			free_hdd_reading(h->cur);
		h->cur = xcalloc(1, sizeof *h->cur);
		reading_init(&h->cur->r, s, f);
		scan_active_add(s, &h->cur->r);
	}
	pthread_mutex_unlock(&h->mu);
	return false;
}

/* The stall line: a read in flight past it defers its file. */
static void *watch_stalls(void *arg)
{
	hdd *h = arg;
	char line[UI_TEXT];
	snprintf(line, sizeof line, "a read took over %s", ui_duration(DISPATCH_DEFAULT_STALL_LINE).s);
	while (!stop_sleep(&h->stop_watch, 20 * NS_MS)) {
		int64_t now = mono_ns();
		pthread_mutex_lock(&h->inflight_mu);
		for (int i = 0; i < SCAN_HDD_READERS; i++) {
			scan_reading *r = h->inflight[i].r;
			bool no = false;
			if (r != NULL && now - h->inflight[i].at > DISPATCH_DEFAULT_STALL_LINE &&
			    atomic_compare_exchange_strong(&r->deferred, &no, true)) {
				atomic_fetch_add(&h->g->stalls, 1);
				scan_group_trouble(h->g, line);
			}
		}
		pthread_mutex_unlock(&h->inflight_mu);
	}
	return NULL;
}

/* settle closes a file once its last read is back: finished, or dropped for
 * the second pass. */
static void settle(hdd *h, scan_reading *r)
{
	scan *s = h->s;
	pthread_mutex_lock(&r->mu);
	r->inflight--;
	bool last = !r->closed && r->inflight == 0 &&
	            (r->issued == r->f->m.size || atomic_load(&r->deferred) || atomic_load(&r->failed) ||
	             scan_ctx_done(s));
	if (last)
		r->closed = true;
	pthread_mutex_unlock(&r->mu);
	if (!last)
		return;
	if (atomic_load(&r->deferred)) {
		stream_drop(r->st);
		pthread_mutex_lock(&h->mu);
		vec_push(&h->deferred, r->f);
		pthread_mutex_unlock(&h->mu);
		atomic_fetch_add(&h->g->deferred, 1);
	} else if (atomic_load(&r->failed)) {
		stream_drop(r->st);
	} else if (scan_ctx_done(s) && stream_cursor(r->st) < r->f->m.size) {
		stream_drop(r->st); /* stopped part way: not reached */
	} else {
		scan_finish_read(s, r);
	}
	if (r->fd >= 0) {
		close(r->fd);
		r->fd = -1;
	}
	scan_active_del(s, r);
	/* Free it now unless it's still the file in hand; then take frees it
	 * when it moves on. */
	hdd_reading *hr = (hdd_reading *)r;
	pthread_mutex_lock(&h->mu);
	hr->settled = true;
	bool keep = h->cur == hr;
	pthread_mutex_unlock(&h->mu);
	if (!keep)
		free_hdd_reading(hr);
}

typedef struct {
	hdd *h;
	int id;
} reader_arg;

static void *hdd_reader(void *arg)
{
	hdd *h = ((reader_arg *)arg)->h;
	int id = ((reader_arg *)arg)->id;
	scan *s = h->s;
	scan_group *g = h->g;
	uint8_t *b = xmalloc(SCAN_HDD_READ);
	hdd_job j;
	while (take(h, &j)) {
		scan_reading *r = j.r;
		pthread_mutex_lock(&r->mu);
		if (r->fd < 0 && !r->open_failed) {
			r->fd = scan_open_read(s, r->f, &r->open_err, &r->open_changed);
			r->open_failed = r->fd < 0;
		}
		int fd = r->fd;
		bool oerr = r->open_failed, changed = r->open_changed;
		qerr open_err = r->open_err;
		pthread_mutex_unlock(&r->mu);
		if (oerr) {
			bool no = false;
			if (atomic_compare_exchange_strong(&r->failed, &no, true))
				scan_open_failed(s, r->f, &open_err, changed);
			settle(h, r);
			continue;
		}
		if (atomic_load(&r->deferred)) {
			settle(h, r);
			continue;
		}
		pthread_mutex_lock(&h->inflight_mu);
		h->inflight[id].r = r;
		h->inflight[id].at = mono_ns();
		pthread_mutex_unlock(&h->inflight_mu);
		qerr err = {0};
		ssize_t n = scan_read_at(s, r->f, fd, b, (size_t)j.n, j.off, &err);
		pthread_mutex_lock(&h->inflight_mu);
		h->inflight[id].r = NULL;
		pthread_mutex_unlock(&h->inflight_mu);
		bool no = false;
		if (n < 0) {
			if (atomic_compare_exchange_strong(&r->deferred, &no, true)) {
				atomic_fetch_add(&g->stalls, 1);
				scan_group_trouble(g, "a read failed");
			}
		} else if (n < j.n) {
			atomic_store(&r->short_read, true);
		} else if (!atomic_load(&r->deferred)) {
			scan_counted(s, g, r, n);
			stream_deliver(r->st, j.off, b, (size_t)n);
		}
		settle(h, r);
	}
	free(b);
	return NULL;
}

static void read_patiently(scan *s, scan_group *g, scan_file *f);

/* scan_read_hdd reads a spinning disk's files (5.7): the walk is done; files
 * go in disk order, whole, start to end; a stall (a read past 500 ms, or an
 * error) defers that file, and the deferred ones are read once more at the
 * end, one read at a time with ordinary patience. No skip-ahead, no
 * bisection, no drive settings. */
void scan_read_hdd(scan *s, scan_group *g, scan_file **files, size_t n)
{
	hdd h = {.s = s, .g = g};
	h.todo = xcalloc(n + 1, sizeof *h.todo);
	for (size_t i = 0; i < n; i++)
		if (atomic_load(&files[i]->state) == ST_FOUND && files[i]->m.size > 0)
			h.todo[h.ntodo++] = files[i];
	scan_disk_order(h.todo, h.ntodo);
	atomic_store(&g->sweeping, true); /* this ROOT's walk is done: its totals are known */
	const scan_hooks *hk = scan_hooks_of(s);
	if (hk != NULL && hk->delay != NULL)
		hk->delay(g->n, hk->ctx);
	pthread_mutex_init(&h.mu, NULL);
	pthread_mutex_init(&h.inflight_mu, NULL);
	stop_init(&h.stop_watch);
	pthread_t watch = thread_start(watch_stalls, &h);
	pthread_t t[SCAN_HDD_READERS];
	reader_arg a[SCAN_HDD_READERS];
	for (int i = 0; i < SCAN_HDD_READERS; i++) {
		a[i] = (reader_arg){&h, i};
		t[i] = thread_start(hdd_reader, &a[i]);
	}
	for (int i = 0; i < SCAN_HDD_READERS; i++)
		pthread_join(t[i], NULL);
	stop_cancel(&h.stop_watch);
	pthread_join(watch, NULL);
	/* The file in hand when the reading stopped: settled, or never begun. */
	if (h.cur != NULL) {
		if (!h.cur->settled) {
			stream_drop(h.cur->r.st);
			scan_active_del(s, &h.cur->r);
		}
		free_hdd_reading(h.cur);
	}
	/* The second pass: what stalled, once more, in disk order, one read at a
	 * time with ordinary patience. A file that fails again is unreadable. */
	scan_disk_order(h.deferred.v, h.deferred.n);
	for (size_t i = 0; i < h.deferred.n && !scan_ctx_done(s); i++)
		read_patiently(s, g, h.deferred.v[i]);
	vec_free(&h.deferred);
	free(h.todo);
	pthread_mutex_destroy(&h.mu);
	pthread_mutex_destroy(&h.inflight_mu);
	stop_destroy(&h.stop_watch);
}

/* read_patiently reads one file start to end, one read at a time. */
static void read_patiently(scan *s, scan_group *g, scan_file *f)
{
	scan_reading r;
	reading_init(&r, s, f);
	scan_active_add(s, &r);
	qerr err = {0};
	bool changed;
	r.fd = scan_open_read(s, f, &err, &changed);
	if (r.fd < 0) {
		scan_open_failed(s, f, &err, changed);
		scan_active_del(s, &r);
		reading_destroy(&r);
		return;
	}
	uint8_t *b = xmalloc(SCAN_HDD_READ);
	bool finish = true;
	for (int64_t off = 0; off < f->m.size;) {
		if (scan_ctx_done(s)) {
			stream_drop(r.st);
			finish = false;
			break;
		}
		int64_t n = QC_MIN((int64_t)SCAN_HDD_READ, f->m.size - off);
		ssize_t k = scan_read_at(s, f, r.fd, b, (size_t)n, off, &err);
		if (k < 0) {
			stream_drop(r.st);
			scan_unreadable(s, f, &err);
			finish = false;
			break;
		}
		if (k < n) {
			atomic_store(&r.short_read, true);
			break;
		}
		scan_counted(s, g, &r, k);
		stream_deliver(r.st, off, b, (size_t)k);
		off += k;
	}
	free(b);
	if (finish)
		scan_finish_read(s, &r);
	scan_active_del(s, &r);
	reading_destroy(&r);
}
