/* engine.c: qclone's copy engine. See copier.h for the outline: one thread
 * walks the sources and queues files; from an SSD the dispatcher hands each
 * of a pool of workers a chunk to read, written at its offset in a hidden
 * part beside the destination, renamed into place once whole; a spinning
 * source is read in disk order instead (sweep.c), and a spinning destination
 * is written in layout order by one writer (ordered.c). */
#include "copier/internal.h"
#include "nocache/nocache.h"
#include "ui/ui.h"

#include <fcntl.h>
#include <math.h>
#include <sys/stat.h>
#include <unistd.h>

/* Go's strings.ToLower, from plan (src/plan/sort.c). */
char *plan_to_lower(const char *s);

static int64_t stat_mtime(const struct stat *st)
{
#if defined(__APPLE__)
	return (int64_t)st->st_mtimespec.tv_sec * NS_S + st->st_mtimespec.tv_nsec;
#else
	return (int64_t)st->st_mtim.tv_sec * NS_S + st->st_mtim.tv_nsec;
#endif
}

const char *cp_errno_text(int code, char out[128]) { return errno_text(code, out); }

/* --- files ------------------------------------------------------------------ */

static cp_file *file_new(const char *show, const char *src, const char *dst, int64_t size, mode_t mode, int64_t mtime)
{
	cp_file *f = xcalloc(1, sizeof *f);
	f->show = xstrdup(show);
	f->src = xstrdup(src);
	f->dst = xstrdup(dst);
	f->size = size;
	f->mode = mode;
	f->mtime = mtime;
	f->sf = f->df = -1;
	atomic_init(&f->done, 0);
	atomic_init(&f->refs, 0);
	atomic_init(&f->reads, 0);
	atomic_init(&f->pins, 0);
	atomic_init(&f->failed, false);
	atomic_init(&f->canceled, false);
	atomic_init(&f->abandoned, false);
	atomic_init(&f->hold, 1);
	pthread_mutex_init(&f->once_mu, NULL);
	pthread_mutex_init(&f->err_mu, NULL);
	pthread_mutex_init(&f->range_mu, NULL);
	pthread_mutex_init(&f->io_mu, NULL);
	return f;
}

static void file_free(cp_file *f)
{
	if (f->sf >= 0)
		close(f->sf);
	if (f->df >= 0)
		close(f->df);
	free(f->show);
	free(f->src);
	free(f->dst);
	free(f->tmp);
	free(f->base);
	free(f->fail_op);
	free(f->fail_err);
	rate_meter_free(f->meter);
	dispatch_file_destroy(&f->dp);
	cp_file_hash_free(f->hash);
	cp_src_attrs_free(f->attrs);
	vec_free(&f->extents);
	vec_free(&f->pieces);
	vec_free(&f->skip_set);
	vec_free(&f->patch);
	vec_free(&f->done_set);
	vec_free(&f->bad_set);
	pthread_mutex_destroy(&f->once_mu);
	pthread_mutex_destroy(&f->err_mu);
	pthread_mutex_destroy(&f->range_mu);
	pthread_mutex_destroy(&f->io_mu);
	free(f);
}

void cp_file_hold(cp_file *f) { atomic_fetch_add(&f->hold, 1); }

void cp_file_unhold(cp_file *f)
{
	if (atomic_fetch_sub(&f->hold, 1) == 1)
		file_free(f);
}

/* cp_retire lets go of a file the engine is done with: settled, and out of
 * every list (Go's garbage collector did this).
 *
 * A file the dispatcher abandoned (the run was stopped) keeps its regions
 * until dispatch_run has returned: the dispatcher's stopping loop releases
 * each abandoned file as it walks its open regions, and reads the regions
 * after a file's last release, so freeing them here would pull them out from
 * under it (a bug in src/dispatch/dispatch.c, worked around here). */
void cp_retire(copier *e, cp_file *f)
{
	pthread_mutex_lock(&e->files_mu);
	cp_map_del(&e->files, (uint64_t)(uintptr_t)f);
	if (atomic_load(&f->abandoned)) {
		vec_push(&e->graveyard, f->dp);
		f->dp.regions = NULL;
		f->dp.nregions = 0;
	}
	pthread_mutex_unlock(&e->files_mu);
	cp_file_unhold(f);
}

static void bury(copier *e)
{
	pthread_mutex_lock(&e->files_mu);
	for (size_t i = 0; i < e->graveyard.n; i++)
		dispatch_file_destroy(&e->graveyard.v[i]);
	vec_free(&e->graveyard);
	pthread_mutex_unlock(&e->files_mu);
}

void cp_file_fail(cp_file *f, const char *op, const char *err)
{
	pthread_mutex_lock(&f->err_mu);
	if (f->fail_err == NULL) {
		f->fail_op = xstrdup(op);
		f->fail_err = xstrdup(err);
	}
	pthread_mutex_unlock(&f->err_mu);
	atomic_store(&f->failed, true);
}

/* --- small file system helpers, with Go's error wording ---------------------- */

/* cp_mkdir_all is Go's os.MkdirAll. */
int cp_mkdir_all(const char *path, mode_t perm, qerr *err)
{
	struct stat st;
	if (stat(path, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return 0;
		return qerr_sys(err, ENOTDIR, "mkdir", path);
	}
	size_t i = strlen(path);
	while (i > 0 && path[i - 1] == '/')
		i--;
	size_t j = i;
	while (j > 0 && path[j - 1] != '/')
		j--;
	if (j > 1) {
		char *parent = xstrndup(path, j - 1);
		int rc = cp_mkdir_all(parent, perm, err);
		free(parent);
		if (rc != 0)
			return rc;
	}
	if (mkdir(path, perm) != 0) {
		int code = errno;
		if (lstat(path, &st) == 0 && S_ISDIR(st.st_mode))
			return 0;
		return qerr_sys(err, code, "mkdir", path);
	}
	return 0;
}

/* cp_chtimes is Go's os.Chtimes(path, t, t). */
int cp_chtimes(const char *path, int64_t mtime, qerr *err)
{
	struct timespec ts[2] = {{(time_t)(mtime / NS_S), (long)(mtime % NS_S)}, {0, 0}};
	if (ts[0].tv_nsec < 0) {
		ts[0].tv_sec--;
		ts[0].tv_nsec += NS_S;
	}
	ts[1] = ts[0];
	if (utimensat(AT_FDCWD, path, ts, 0) != 0)
		return qerr_sys(err, errno, "chtimes", path);
	return 0;
}

static int link_err(qerr *err, int code, const char *op, const char *a, const char *b)
{
	char t[128];
	return qerr_set(err, code, "%s %s %s: %s", op, a, b, errno_text(code, t));
}

static char *read_link(const char *path, qerr *err)
{
	size_t cap = 256;
	for (;;) {
		char *buf = xmalloc(cap);
		ssize_t n = readlink(path, buf, cap);
		if (n < 0) {
			qerr_sys(err, errno, "readlink", path);
			free(buf);
			return NULL;
		}
		if ((size_t)n < cap) {
			buf[n] = 0;
			return buf;
		}
		free(buf);
		cap *= 2;
	}
}

static ssize_t pwrite_all(int fd, const void *b, size_t n, int64_t off)
{
	size_t done = 0;
	while (done < n) {
		ssize_t w = pwrite(fd, (const char *)b + done, n - done, off + (int64_t)done);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		done += (size_t)w;
	}
	return (ssize_t)done;
}

/* cp_existing_ancestor is p, or the nearest directory above it that exists. */
char *cp_existing_ancestor(const char *p)
{
	char *cur = xstrdup(p);
	for (;;) {
		struct stat st;
		if (stat(cur, &st) == 0)
			return cur;
		char *parent = path_dir(cur);
		if (strcmp(parent, cur) == 0) {
			free(parent);
			return cur;
		}
		free(cur);
		cur = parent;
	}
}

/* --- devices -------------------------------------------------------------------- */

/* moved reports whether the counters qclone cares about for this role
 * changed. */
static bool dev_moved(const cp_dev_watch *w, const devstat_stats *a, const devstat_stats *b)
{
	if (strcmp(w->role, "source") == 0)
		return b->read_bytes != a->read_bytes;
	if (strcmp(w->role, "dest") == 0)
		return b->write_bytes != a->write_bytes;
	return b->read_bytes != a->read_bytes || b->write_bytes != a->write_bytes;
}

static void add_dev(copier *e, const char *role, devstat_source src)
{
	devstat_info info = devstat_source_info(&src);
	for (size_t i = 0; i < e->devs.n; i++) {
		cp_dev_watch *w = e->devs.v[i];
		if (strcmp(w->view.info.name, info.name) == 0) {
			if (strcmp(w->role, role) != 0)
				snprintf(w->role, sizeof w->role, "source+dest");
			devstat_source_close(&src);
			return;
		}
	}
	cp_dev_watch *w = xcalloc(1, sizeof *w);
	snprintf(w->role, sizeof w->role, "%s", role);
	w->src = src;
	w->view.info = info; /* for matching by name until the view is made below */
	vec_push(&e->devs, w);
}

static void open_devices(copier *e)
{
	if (sim_drive_ok(&e->opt.sim)) {
		add_dev(e, "source", sim_drive_source(&e->opt.sim));
	} else {
		for (size_t i = 0; i < e->plan->roots.n; i++) {
			devstat_source d;
			if (devstat_for_path(e->plan->roots.v[i].src, &d, NULL) == 0)
				add_dev(e, "source", d);
		}
	}
	char *anc = cp_existing_ancestor(e->plan->dst);
	devstat_source d;
	if (devstat_for_path(anc, &d, NULL) == 0)
		add_dev(e, "dest", d);
	free(anc);
	cp_dev_watch *only = NULL;
	int srcs = 0;
	for (size_t i = 0; i < e->devs.n; i++) {
		if (strcmp(e->devs.v[i]->role, "dest") != 0) {
			srcs++;
			only = e->devs.v[i];
		}
	}
	if (srcs == 1)
		e->src_dev = only;
	for (size_t i = 0; i < e->devs.n; i++) {
		cp_dev_watch *w = e->devs.v[i];
		devstat_info info = devstat_source_info(&w->src);
		memset(&w->view, 0, sizeof w->view);
		snprintf(w->view.role, sizeof w->view.role, "%s", w->role);
		w->view.info = info;
	}
	cp_poll_devices(e, mono_ns(), true);
}

static void close_devices(copier *e)
{
	if (e->devs_closed)
		return;
	e->devs_closed = true;
	for (size_t i = 0; i < e->devs.n; i++)
		devstat_source_close(&e->devs.v[i]->src);
}

/* cp_poll_devices refreshes each disk's rates about once a second. Like the
 * main rate, a disk's rate is measured back from now over the shortest span
 * (at least a second) in which its counters moved, so a disk that is slowly
 * grinding through error correction shows a small rate, not zero. Only a
 * disk that did nothing for two minutes shows as idle. */
void cp_poll_devices(copier *e, int64_t now, bool force)
{
	pthread_mutex_lock(&e->mu);
	for (size_t i = 0; i < e->devs.n; i++) {
		cp_dev_watch *w = e->devs.v[i];
		if (!force && w->have_prev && now - w->prev_at < NS_S)
			continue;
		devstat_stats s;
		if (devstat_source_stats(&w->src, &s, NULL) != 0) {
			w->view.ok = false;
			continue;
		}
		w->prev_at = now;
		w->have_prev = true;
		if (!w->have_first) {
			w->first = s;
			w->have_first = true;
		}
		vec_push(&w->hist, ((cp_dev_sample){now, s}));
		while (w->hist.n > 2 && now - w->hist.v[1].at > CP_DEV_HISTORY) {
			memmove(&w->hist.v[0], &w->hist.v[1], (w->hist.n - 1) * sizeof w->hist.v[0]);
			w->hist.n--;
		}
		w->view.errors = (s.read_errors - w->first.read_errors) + (s.write_errors - w->first.write_errors);
		w->view.retries = (s.read_retries - w->first.read_retries) + (s.write_retries - w->first.write_retries);
		if (w->view.errors > 0 || w->view.retries > 0) {
			char why[DEVSTAT_STR + 96];
			snprintf(why, sizeof why, "%s counted %llu errors and %llu retries", w->view.info.name,
			         (unsigned long long)w->view.errors, (unsigned long long)w->view.retries);
			if (strcmp(w->role, "dest") != 0)
				cp_src_trouble(e, why);
			if (strcmp(w->role, "source") != 0)
				cp_dst_trouble(e, why); /* takes none of the engine's locks: safe under e->mu */
		}
		if (w->hist.n < 2)
			continue;
		w->view.ok = true;
		w->view.idle = true;
		w->view.window = now - w->hist.v[0].at; /* idle this long, unless movement is found below */
		for (size_t k = w->hist.n - 1; k-- > 0;) {
			cp_dev_sample a = w->hist.v[k];
			if (now - a.at >= NS_S && dev_moved(w, &a.s, &s)) {
				w->view.rates = devstat_diff(a.s, s, now - a.at);
				w->view.window = now - a.at;
				w->view.idle = false;
				break;
			}
		}
	}
	pthread_mutex_unlock(&e->mu);
}

/* --- the dispatcher's callbacks (dispatch_caller): copy mode's own work around
 * each read ------------------------------------------------------------------- */

static void eng_finish(copier *e, cp_file *f);

/* start readies f when the dispatcher takes it: its part, its --verify hash,
 * and what's left of it to copy (all of it, or what an earlier run didn't). */
static void cb_start(void *ctx, dispatch_file *d, dispatch_spans *out)
{
	copier *e = ctx;
	cp_file *f = cp_file_of(d);
	f->started = mono_ns();
	f->meter = rate_new(f->started);
	atomic_store(&f->refs, 1); /* the dispatcher's own reference, until its last region is handed out */
	cp_prepare(e, f);
	cp_start_hash(e, f);
	cp_ranges todo = {0};
	if (f->resuming) {
		pthread_mutex_lock(&f->range_mu);
		todo = cp_ranges_gaps(&f->done_set, f->size);
		pthread_mutex_unlock(&f->range_mu);
	} else {
		vec_push(&todo, ((cp_span){0, f->size}));
	}
	for (size_t i = 0; i < todo.n; i++)
		if (todo.v[i].len > 0)
			vec_push(out, ((dispatch_span){todo.v[i].off, todo.v[i].len}));
	vec_free(&todo);
}

/* started lists f as in flight, and gives it to the ordered writer. */
static void cb_started(void *ctx, dispatch_file *d)
{
	copier *e = ctx;
	cp_file *f = cp_file_of(d);
	pthread_mutex_lock(&e->mu);
	cp_map_put(&e->active, (uint64_t)(uintptr_t)f, f);
	pthread_mutex_unlock(&e->mu);
	if (e->ordered != NULL)
		cp_ordered_enqueue(e->ordered, f);
}

static bool cb_gone(void *ctx, dispatch_file *d)
{
	(void)ctx;
	cp_file *f = cp_file_of(d);
	return atomic_load(&f->failed) || atomic_load(&f->canceled);
}

static void cb_ref(void *ctx, dispatch_file *d)
{
	(void)ctx;
	atomic_fetch_add(&cp_file_of(d)->refs, 1);
}

static void cb_release(void *ctx, dispatch_file *d) { cp_release(ctx, cp_file_of(d)); }

static void cb_abandon(void *ctx, dispatch_file *d)
{
	(void)ctx;
	atomic_store(&cp_file_of(d)->abandoned, true); /* C: see cp_retire */
	atomic_store(&cp_file_of(d)->canceled, true);
}

static int eng_open(copier *e, cp_file *f, qerr *err);

static int cb_open(void *ctx, dispatch_file *d, qerr *err) { return eng_open(ctx, cp_file_of(d), err); }

static ssize_t cb_read_at(void *ctx, dispatch_file *d, void *b, size_t n, int64_t off, qerr *err)
{
	int ek;
	int64_t got = cp_read_at(ctx, cp_file_of(d), b, (int64_t)n, off, &ek, err);
	return ek == 2 ? -1 : (ssize_t)got;
}

static void cb_trouble(void *ctx, const char *why) { cp_src_trouble(ctx, why); }

static int64_t copy_chunk(void *ctx, stoptok *stop, const dispatch_job *j, dispatch_buf *buf, int id, bool *clean);

/* eng_open opens f's source, and its part unless the ordered writer has
 * parts in hand, once (Go's sync.Once: a second caller waits for the
 * first). */
static int eng_open(copier *e, cp_file *f, qerr *err)
{
	pthread_mutex_lock(&f->once_mu);
	if (!f->once_done) {
		f->once_done = true;
		/* Timed on its own: the read's clock starts after this whole open
		 * (dispatch_read_starts), so a source that stalls opening a file
		 * is caught here. */
		int64_t t0 = mono_ns();
		int sf = open(f->src, O_RDONLY | O_CLOEXEC);
		int64_t took = mono_ns() - t0;
		if (took > e->stall_line) {
			char why[64];
			snprintf(why, sizeof why, "opening a file took %s", ui_duration(took).s);
			cp_src_trouble(e, why);
		}
		if (sf < 0) {
			qerr_sys(&f->open_err, errno, "open", f->src);
			f->open_failed = true;
		} else {
			if (!e->opt.cached)
				nocache_set(sf);
			int df = -1;
			if (e->ordered == NULL) { /* the ordered writer opens parts itself, in S order */
				if ((df = cp_open_part_file(e, f, &f->open_err)) < 0) {
					close(sf);
					f->open_failed = true;
					goto done;
				}
				cp_tag_add(e, f->tmp);
				if (!e->opt.cached)
					nocache_set(df);
			}
			pthread_mutex_lock(&f->io_mu);
			f->sf = sf;
			f->df = df;
			pthread_mutex_unlock(&f->io_mu);
		}
	}
done:;
	bool failed = f->open_failed;
	if (failed && err)
		*err = f->open_err;
	pthread_mutex_unlock(&f->once_mu);
	return failed ? -1 : 0;
}

/* cp_open_part_file opens f's part, read and write (it may be read back to
 * finish its hashes): the one an earlier run left, when resuming, or a new
 * one. */
int cp_open_part_file(copier *e, cp_file *f, qerr *err)
{
	(void)e;
	if (f->resuming) {
		int fd = open(f->tmp, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			qerr_sys(err, errno, "open", f->tmp);
		return fd;
	}
	int fd = open(f->tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (fd < 0 && errno == EEXIST) {
		/* Not in use this run (the claim says so): qclone's own leftover. */
		unlink(f->tmp);
		fd = open(f->tmp, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	}
	if (fd < 0)
		qerr_sys(err, errno, "open", f->tmp);
	return fd;
}

/* cp_store puts a chunk that was read where it goes: at its offset in the
 * part (a solid-state destination), or in the ordered writer's buffer. */
int cp_store(copier *e, cp_file *f, int64_t off, const void *b, int64_t n)
{
	if (e->ordered != NULL && !atomic_load(&e->direct)) {
		qerr err = {0};
		if (cp_ordered_put(e->ordered, f, off, b, n, &err) != 0) {
			cp_file_fail(f, "buffer", err.msg);
			return -1;
		}
		return 0;
	}
	if (pwrite_all(f->df, b, (size_t)n, off) < 0) {
		qerr err = {0};
		qerr_sys(&err, errno, "write", f->tmp);
		cp_write_failed(e, f, &err);
		return -1;
	}
	cp_feed(e, f, off, b, n);
	cp_add_done(e, f, off, n);
	cp_counted(e, f, n);
	return 0;
}

/* copy_chunk copies one chunk for worker id. *clean is false when it ran
 * into unreadable sectors (and was salvaged piece by piece). The read counts
 * as over (dispatch_end_read) before the write, so a slow destination doesn't
 * make reads look stuck. */
static int64_t copy_chunk(void *ctx, stoptok *stop, const dispatch_job *j, dispatch_buf *buf, int id, bool *clean)
{
	copier *e = ctx;
	cp_file *f = cp_file_of(j->f);
	if (atomic_load(&f->failed) || atomic_load(&f->canceled))
		return 0;
	qerr oerr = {0};
	if (eng_open(e, f, &oerr) != 0) {
		cp_file_fail(f, "open", oerr.msg);
		return 0;
	}
	if (j->n == 0)
		return 0;
	/* The open above may have created the part on the destination and
	 * tagged it: the destination's time, not the source's. */
	dispatch_read_starts(e->d, id);
	uint8_t *b = dispatch_aligned_buf(buf, (size_t)j->n);
	int64_t n = 0;
	int ek = 0;
	bool shrank = false;
	for (int attempt = 1;; attempt++) {
		n = cp_read_at(e, f, b, j->n, j->off, &ek, NULL);
		if (n == j->n) {
			ek = 0;
			break;
		}
		if (ek != 2) {
			shrank = true;
			break;
		}
		if (cp_stopped(e)) {
			atomic_store(&f->canceled, true);
			return 0;
		}
		if (attempt >= e->opt.retries)
			break;
		atomic_fetch_add(&e->retries, 1);
		if (stop_sleep(stop, attempt * 250 * NS_MS) || cp_stopped(e)) {
			atomic_store(&f->canceled, true);
			return 0;
		}
	}
	atomic_fetch_add(&e->read_bytes, n);
	if (shrank) {
		char op[64], why[160];
		snprintf(op, sizeof op, "read at byte %lld", (long long)j->off);
		snprintf(why, sizeof why, "file shrank to %lld bytes while being copied (was %lld)", (long long)(j->off + n),
		         (long long)f->size);
		cp_file_fail(f, op, why);
		return 0;
	}
	if (ek == 2) {
		cp_src_trouble(e, "a read failed");
		*clean = false;
		return cp_salvage(e, f, stop, b, j->n, j->off);
	}
	dispatch_end_read(e->d, id);
	if (cp_store(e, f, j->off, b, n) != 0)
		return 0;
	return n;
}

/* cp_counted adds n freshly copied bytes to the meters and totals. */
void cp_counted(copier *e, cp_file *f, int64_t n)
{
	if (n <= 0)
		return;
	int64_t now = mono_ns();
	rate_meter_add(f->meter, n, now);
	rate_meter_add(e->global, n, now);
	atomic_fetch_add(&f->done, n);
	dispatch_file_add_done(&f->dp, n);
	atomic_fetch_add(&e->bytes_done, n);
}

int64_t cp_read_at(copier *e, cp_file *f, void *b, int64_t len, int64_t off, int *ek, qerr *err)
{
	int64_t n = 0;
	*ek = 0;
	if (e->read_fault != NULL) {
		qerr ferr = {0};
		if (e->read_fault(e->read_fault_ctx, f->show, off, len, &ferr) != 0) {
			*ek = 2;
			if (err)
				*err = ferr;
			goto out;
		}
	}
	if (sim_drive_ok(&e->opt.sim)) {
		ssize_t r = sim_drive_read_at(&e->opt.sim, f->show, f->size, f->sf, b, (size_t)len, off, err);
		if (r < 0) {
			*ek = 2;
		} else {
			n = r;
			if (n < len)
				*ek = 1;
		}
		goto out;
	}
	while (n < len) {
		ssize_t r = pread(f->sf, (char *)b + n, (size_t)(len - n), off + n);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			qerr_sys(err, errno, "read", f->src);
			*ek = 2;
			break;
		}
		if (r == 0) {
			*ek = 1;
			break;
		}
		n += r;
	}
out:
	dispatch_count_read(e->d, n);
	return n;
}

void cp_release(copier *e, cp_file *f)
{
	if (atomic_fetch_sub(&f->refs, 1) == 1)
		eng_finish(e, f);
}

static void eng_finish(copier *e, cp_file *f)
{
	if (e->ordered != NULL && !atomic_load(&e->direct)) {
		cp_ordered_reader_done(e->ordered, f); /* the writer finishes it, in S order */
		return;
	}
	if (e->sw != NULL) {
		cp_sweep_finish(e, f); /* installed beside the sweep, a few at a time */
		return;
	}
	cp_settle(e, f);
}

/* --- finishing a file ------------------------------------------------------------- */

/* discard removes a part that can't be used, and its map. */
static void discard(copier *e, cp_file *f)
{
	(void)e;
	if (f->df >= 0) {
		close(f->df);
		f->df = -1;
	}
	if (f->tmp != NULL)
		unlink(f->tmp); /* qclone's own partial file */
	if (f->base != NULL) {
		char *mp = cp_map_path(f->base);
		unlink(mp);
		free(mp);
	}
}

/* keep_part saves a stopped file's progress for the next run, when there is
 * any worth keeping and the part can be found again; otherwise it discards
 * it. */
static bool keep_part(copier *e, cp_file *f)
{
	pthread_mutex_lock(&f->range_mu);
	/* skipped ranges are worth a map too: the next run starts there */
	int64_t have = cp_ranges_total(&f->done_set) + cp_ranges_total(&f->skip_set);
	pthread_mutex_unlock(&f->range_mu);
	if (f->base == NULL || have == 0 || f->df < 0) {
		discard(e, f);
		return false;
	}
	if (cp_save_progress(e, f, NULL) != 0) {
		discard(e, f);
		return false;
	}
	close(f->df);
	f->df = -1;
	return true;
}

/* install gives the finished temporary file its mode and times and renames
 * it into place. With unreadable ranges (--rescue), it zero-fills them and
 * leaves a .bad marker naming them, written before the rename so the file is
 * never in place without it. */
static int install(copier *e, cp_file *f, const cp_ranges *bad, qerr *err)
{
	char *tb = cp_tmp_base(e, f->dst);
	char *marker = cp_marker_path(tb);
	free(tb);
	char t[128];
	int rc = cp_zero_fill(f->df, f->tmp, bad, err);
	if (rc == 0) {
		struct stat st;
		if (fstat(f->df, &st) == 0 && st.st_size != f->size && ftruncate(f->df, f->size) != 0)
			rc = qerr_sys(err, errno, "truncate", f->tmp);
	}
	/* Data reaches the disk before the name does, so a crash can't leave a
	 * complete-looking file (right size and time, so skipped next run) with
	 * missing data. Plain fsync, not F_FULLFSYNC: the cost stays small. */
	if (rc == 0 && fsync(f->df) != 0)
		rc = qerr_set(err, errno, "%s", errno_text(errno, t));
	/* Attributes while the part is still writable: a read-only source file
	 * makes a read-only copy. */
	if (rc == 0)
		rc = cp_finish_attrs(e, f, f->df, bad, err);
	if (rc == 0 && fchmod(f->df, f->mode & 07777) != 0)
		rc = qerr_sys(err, errno, "chmod", f->tmp);
	if (close(f->df) != 0 && rc == 0)
		rc = qerr_sys(err, errno, "close", f->tmp);
	f->df = -1;
	if (rc == 0)
		rc = cp_chtimes(f->tmp, f->mtime, err);
	if (rc == 0 && bad->n > 0) {
		cp_map_file m = {.v = 1, .name = path_base(f->dst), .size = f->size, .mtime = f->mtime};
		m.done = cp_ranges_gaps(bad, f->size);
		m.bad = cp_ranges_clone(bad);
		rc = cp_save_map(marker, &m, err);
		cp_map_file_free(&m);
	}
	if (rc == 0 && rename(f->tmp, f->dst) != 0)
		rc = link_err(err, errno, "rename", f->tmp, f->dst);
	char *mp = f->base ? cp_map_path(f->base) : NULL;
	if (rc != 0) {
		unlink(f->tmp);
		if (mp)
			unlink(mp);
	} else {
		if (bad->n == 0)
			unlink(marker); /* whole now */
		if (mp)
			unlink(mp);
	}
	free(mp);
	free(marker);
	return rc;
}

/* cp_settle finishes a file: installs it, keeps its part for a rerun, or
 * discards it, and keeps the books. */
void cp_settle(copier *e, cp_file *f)
{
	/* C: dropped from the sweep's open list before io_mu is taken (Go did it
	 * under io_mu), so the two locks are never taken in both orders. */
	cp_forget(e, f);
	pthread_mutex_lock(&f->io_mu);
	f->closed = true;
	if (f->sf >= 0) {
		close(f->sf);
		f->sf = -1;
	}
	pthread_mutex_lock(&f->range_mu);
	cp_ranges bad = cp_ranges_clone(&f->bad_set);
	bool skipped = f->skip_set.n > 0;
	pthread_mutex_unlock(&f->range_mu);
	bool failed = atomic_load(&f->failed), canceled = atomic_load(&f->canceled);
	/* A file re-reading the holes of an earlier rescue is installed whatever
	 * it found: it can only have fewer holes than the one it replaces. */
	bool rescue = bad.n > 0 && (e->opt.rescue || f->patch.n > 0);
	bool kept = false;
	bool deferred = !failed && !canceled && skipped;
	if (!failed && canceled && f->df < 0 && f->resuming) {
		/* Stopped before the writer reached it: an earlier run's part and map
		 * stay as they were. */
	} else if (failed || f->df < 0) {
		discard(e, f);
	} else if (deferred) {
		kept = keep_part(e, f); /* the later phases come back for the skipped ranges */
	} else if (canceled || (bad.n > 0 && !rescue)) {
		kept = keep_part(e, f);
	} else {
		qerr err = {0};
		if (install(e, f, &bad, &err) != 0) {
			cp_file_fail(f, "finish", err.msg);
			failed = true;
		}
	}
	if (f->hash != NULL) {
		pthread_mutex_lock(&f->hash->mu);
		cp_drop_held(e, f->hash);
		pthread_mutex_unlock(&f->hash->mu);
	}
	if (f->tmp != NULL)
		cp_release_tmp(e, f->tmp);
	bool retire = true;
	if (deferred && kept) {
		cp_defer_file(e, f);
		retire = false;
	} else {
		if (deferred) {
			cp_file_fail(f, "keep", "its part couldn't be kept for the skipped ranges");
			failed = true;
		}
		if (failed) {
			pthread_mutex_lock(&f->err_mu);
			cp_log_err(e, f->fail_op, f->src, f->fail_err);
			pthread_mutex_unlock(&f->err_mu);
			atomic_fetch_add(&e->files_failed, 1);
			atomic_fetch_sub(&e->bytes_done, atomic_load(&f->done));
			atomic_fetch_add(&e->bytes_failed, f->size);
		} else if (canceled) {
			atomic_fetch_sub(&e->bytes_done, atomic_load(&f->done));
		} else if (bad.n > 0) {
			char *desc = cp_ranges_describe(&bad, 32), *cnt = cp_count((int64_t)bad.n, "range");
			int64_t total = cp_ranges_total(&bad);
			if (!rescue) {
				const char *next = kept ? "the bytes that read fine are kept for the next run, which retries only these ranges"
				                        : "rerun to retry them";
				cp_log_errf(e, "read", f->src,
				            "unreadable: %s (%s, %lld bytes); not copied: %s, or add --rescue to finish the file with zeros there",
				            desc, cnt, (long long)total, next);
				atomic_fetch_add(&e->files_failed, 1);
				atomic_fetch_sub(&e->bytes_done, atomic_load(&f->done));
				atomic_fetch_add(&e->bytes_failed, f->size);
			} else {
				cp_log_errf(e, "read", f->src,
				            "unreadable: %s (%s, %lld bytes); installed with zeros there (--rescue); a later run tries these ranges again",
				            desc, cnt, (long long)total);
				atomic_fetch_add(&e->files_done, 1);
				atomic_fetch_add(&e->files_rescued, 1);
				atomic_fetch_add(&e->bytes_done, total); /* the file is finished, holes and all */
				atomic_fetch_add(&e->bytes_zeroed, total);
				cp_after_install(e, f, false); /* still yellow: zeros stand in for what couldn't be read */
			}
			free(desc);
			free(cnt);
		} else {
			atomic_fetch_add(&e->files_done, 1);
			cp_after_install(e, f, true);
		}
	}
	cp_ranges_free(&bad);
	pthread_mutex_unlock(&f->io_mu);
	pthread_mutex_lock(&e->mu);
	cp_map_del(&e->active, (uint64_t)(uintptr_t)f);
	pthread_mutex_unlock(&e->mu);
	if (retire)
		cp_retire(e, f);
}

/* --- the walk ----------------------------------------------------------------------- */

void cp_log_err(copier *e, const char *op, const char *path, const char *err)
{
	if (e->opt.errors != NULL)
		errlog_log(e->opt.errors, op, path, err);
}

void cp_log_errf(copier *e, const char *op, const char *path, const char *fmt, ...)
{
	if (e->opt.errors == NULL)
		return;
	va_list ap;
	va_start(ap, fmt);
	char *s = xvasprintf(fmt, ap);
	va_end(ap);
	errlog_log(e->opt.errors, op, path, s);
	free(s);
}

static const char *kind_of(mode_t m)
{
	if (S_ISFIFO(m))
		return "named pipe";
	if (S_ISSOCK(m))
		return "socket";
	if (S_ISBLK(m) || S_ISCHR(m))
		return "device";
	return "special file";
}

/* Go's fs.FileMode.Type().String() for what a destination path is instead of
 * a directory. */
static const char *mode_type_string(mode_t m)
{
	if (S_ISLNK(m))
		return "L---------";
	if (S_ISFIFO(m))
		return "p---------";
	if (S_ISSOCK(m))
		return "S---------";
	if (S_ISBLK(m))
		return "D---------";
	if (S_ISCHR(m))
		return "Dc---------";
	return "----------";
}

static bool near_time(int64_t a, int64_t b, int64_t window)
{
	int64_t d = a - b;
	if (d < 0)
		d = -d;
	return d <= window;
}

/* prepare_dir makes the destination directory for en, or checks the one
 * that's there. Below the destination root it must be a real directory: a
 * symlink there (say, from an earlier copy of a link) would lead writes
 * outside the destination, so that subtree is skipped. It is made writable
 * for the run; fix_dirs gives it the source's mode at the end, so a read-only
 * source directory doesn't block a rerun from retrying files that failed. */
static bool prepare_dir(copier *e, const plan_entry *en)
{
	struct stat st;
	if (en->rel[0] && lstat(en->dst, &st) == 0 && !S_ISDIR(st.st_mode)) {
		cp_log_errf(e, "mkdir", en->dst, "exists and is not a directory (%s); not copying into it",
		            mode_type_string(st.st_mode));
		return false;
	}
	qerr err = {0};
	if (cp_mkdir_all(en->dst, 0755, &err) != 0) {
		cp_log_err(e, "mkdir", en->dst, err.msg);
		return false;
	}
	if (stat(en->dst, &st) == 0 && (st.st_mode & 0700) != 0700) {
		if (chmod(en->dst, (st.st_mode & 0777) | 0700) != 0) {
			qerr_sys(&err, errno, "chmod", en->dst);
			cp_log_err(e, "chmod", en->dst, err.msg);
		}
	}
	if (cp_sync_xattrs(en->src, en->dst, &err) != 0)
		cp_log_errf(e, "xattr", en->dst, "extended attributes not all copied: %s", err.msg);
	return true;
}

/* key is how a destination path is compared with others: folded on a disk
 * that ignores letter case. The caller frees it. */
static char *dst_key(copier *e, const char *p) { return e->fold ? plan_to_lower(p) : xstrdup(p); }

/* cp_tmp_base is .qclone-<hash of the name> beside the destination; the part,
 * its map and a rescue marker are this plus .part, .map and .bad. */
char *cp_tmp_base(copier *e, const char *dst)
{
	(void)e;
	char *b = path_base(dst), *d = path_dir(dst);
	char name[32];
	snprintf(name, sizeof name, ".qclone-%012llx", (unsigned long long)(hash_str(b) & 0xffffffffffffULL));
	char *r = path_join(d, name);
	free(b);
	free(d);
	return r;
}

/* cp_claim_tmp picks the hidden file a copy is written to before it's renamed
 * into place. The plain name (base + ".part") is the same from run to run, so
 * a rerun can resume from it or replace it. Within one run each claim is
 * unique: if another file in flight already holds that name (two names that
 * differ only by case, on a disk that ignores case), a numbered one is used,
 * and *base comes back NULL: that copy can't be resumed. Both are the
 * caller's. */
void cp_claim_tmp(copier *e, const char *dst, char **name, char **base)
{
	char *b = cp_tmp_base(e, dst);
	pthread_mutex_lock(&e->mu);
	char *n = cp_part_path(b);
	char *low = plan_to_lower(n);
	if (!cp_strmap_get(&e->tmps, low, NULL)) {
		cp_strmap_put(&e->tmps, low, (void *)1);
		pthread_mutex_unlock(&e->mu);
		free(low);
		*name = n;
		*base = b;
		return;
	}
	free(low);
	free(n);
	for (int k = 2;; k++) {
		n = xasprintf("%s-%d.part", b, k);
		low = plan_to_lower(n);
		if (!cp_strmap_get(&e->tmps, low, NULL)) {
			cp_strmap_put(&e->tmps, low, (void *)1);
			pthread_mutex_unlock(&e->mu);
			free(low);
			free(b);
			*name = n;
			*base = NULL;
			return;
		}
		free(low);
		free(n);
	}
}

void cp_release_tmp(copier *e, const char *name)
{
	char *low = plan_to_lower(name);
	pthread_mutex_lock(&e->mu);
	cp_strmap_del(&e->tmps, low);
	pthread_mutex_unlock(&e->mu);
	free(low);
}

static void copy_link(copier *e, const plan_entry *en)
{
	qerr err = {0};
	char *target = read_link(en->src, &err);
	if (target == NULL) {
		cp_log_err(e, "link", en->src, err.msg);
		return;
	}
	char *have = read_link(en->dst, NULL);
	if (have != NULL && strcmp(have, target) == 0) {
		atomic_fetch_add(&e->files_skipped, 1);
		free(have);
		free(target);
		return;
	}
	free(have);
	char *tmp, *base;
	cp_claim_tmp(e, en->dst, &tmp, &base);
	free(base);
	unlink(tmp); /* a leftover of qclone's own, from an earlier run */
	if (symlink(target, tmp) != 0) {
		link_err(&err, errno, "symlink", target, tmp);
		cp_log_err(e, "link", en->dst, err.msg);
	} else if (rename(tmp, en->dst) != 0) {
		link_err(&err, errno, "rename", tmp, en->dst);
		unlink(tmp);
		cp_log_err(e, "link", en->dst, err.msg);
	} else {
		atomic_fetch_add(&e->links, 1);
	}
	cp_release_tmp(e, tmp);
	free(tmp);
	free(target);
}

static bool scan_visit(void *arg, const plan_entry *en)
{
	copier *e = arg;
	if (en->err != NULL) {
		cp_log_err(e, "scan", en->src, en->err->msg);
		return false;
	}
	mode_t m = en->info->st_mode;
	if (S_ISDIR(m)) {
		if (!prepare_dir(e, en))
			return false;
		cp_dir_for(e, en->dst, en->src);
		atomic_fetch_add(&e->dirs_seen, 1);
		pthread_mutex_lock(&e->mu);
		vec_push(&e->dirs, ((cp_dir_attr){xstrdup(en->dst), m, stat_mtime(en->info)}));
		pthread_mutex_unlock(&e->mu);
	} else if (S_ISREG(m)) {
		if (e->plan->overlap) {
			char *key = dst_key(e, en->dst);
			pthread_mutex_lock(&e->mu);
			bool dup;
			cp_strmap_get(&e->seen, key, &dup);
			cp_strmap_put(&e->seen, key, NULL);
			pthread_mutex_unlock(&e->mu);
			free(key);
			if (dup) {
				cp_log_errf(e, "skip", en->src, "an earlier source already copies to %s", en->dst);
				return true;
			}
		}
		int64_t size = en->info->st_size, mtime = stat_mtime(en->info);
		cp_file *f = file_new(en->show, en->src, en->dst, size, m, mtime);
		/* Size and modification time decide, as in v5, whatever attributes
		 * either side carries. */
		struct stat st;
		if (lstat(en->dst, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == size &&
		    near_time(stat_mtime(&st), mtime, e->opt.modify_window)) {
			/* Unchanged, unless an earlier --rescue installed it with zeros. */
			f->patch = cp_load_marker(e, f);
			if (f->patch.n == 0) {
				atomic_fetch_add(&e->files_skipped, 1);
				atomic_fetch_add(&e->bytes_skipped, size);
				file_free(f);
				return true;
			}
		}
		char *dir = path_dir(en->dst);
		f->dir = cp_dir_for(e, dir, "");
		free(dir);
		cp_pending_up(e, f->dir);
		if (e->sw != NULL)
			cp_cache_source_xattrs(e, f); /* now, while the walk is in the catalog */
		atomic_fetch_add(&e->files_total, 1);
		atomic_fetch_add(&e->bytes_total, size);
		pthread_mutex_lock(&e->files_mu);
		cp_map_put(&e->files, (uint64_t)(uintptr_t)f, f);
		pthread_mutex_unlock(&e->files_mu);
		uint64_t seq = atomic_fetch_add(&e->seq, 1) + 1, key = seq;
		if (e->opt.order == PLAN_ORDER_HASH)
			key = hash_str(en->show);
		dispatch_file_init(&f->dp, size, key, seq, f);
		dispatch_queue_push(dispatch_get_queue(e->d), &f->dp);
	} else if (S_ISLNK(m)) {
		copy_link(e, en);
	} else {
		cp_log_errf(e, "skip", en->src, "not copied: %s", kind_of(m));
	}
	return true;
}

static void *scan_main(void *arg)
{
	copier *e = arg;
	plan_walk(&e->run, e->plan, cp_walk_sort(e), scan_visit, e, NULL);
	cp_walk_ended(e);
	atomic_store(&e->scanning, false);
	dispatch_queue_close(dispatch_get_queue(e->d));
	cp_event_set(&e->scan_end); /* nothing may log after run returns */
	return NULL;
}

/* fix_dirs gives directories their source modes and times, deepest first,
 * once nothing more will be written inside them. */
static void fix_dirs(copier *e)
{
	pthread_mutex_lock(&e->mu);
	size_t n = e->dirs.n;
	cp_dir_attr *dirs = e->dirs.v;
	pthread_mutex_unlock(&e->mu);
	for (size_t i = n; i-- > 0;) {
		cp_dir_attr d = dirs[i];
		qerr err = {0};
		if (chmod(d.dst, d.mode & 0777) != 0) {
			qerr_sys(&err, errno, "chmod", d.dst);
			cp_log_err(e, "chmod", d.dst, err.msg);
		}
		if (cp_chtimes(d.dst, d.mtime, &err) != 0)
			cp_log_err(e, "times", d.dst, err.msg);
	}
}

/* --- the control loop ---------------------------------------------------------------- */

/* near_end: less than 10 s of work left, too little to measure anything by. */
static bool near_end(copier *e, int64_t now)
{
	if (atomic_load(&e->scanning))
		return false;
	int64_t left = atomic_load(&e->bytes_total) - atomic_load(&e->bytes_done) - atomic_load(&e->bytes_failed);
	double r;
	return rate_meter_rate(e->global, now, &r) && (double)left < r * 10;
}

typedef struct {
	copier *e;
	stoptok *stop;
} loop_arg;

/* control has the dispatcher mark stuck reads and step the tuners every
 * CP_CONTROL_TICK, samples the peak rate, and polls the disks. */
static void *control_main(void *arg)
{
	loop_arg *a = arg;
	copier *e = a->e;
	int64_t next = mono_ns() + CP_CONTROL_TICK;
	for (int i = 0;; i++) {
		if (stop_sleep(a->stop, next - mono_ns()))
			return NULL;
		int64_t now = mono_ns();
		next += CP_CONTROL_TICK;
		if (next <= now) /* a ticker drops the ticks it missed */
			next = now + CP_CONTROL_TICK;
		cp_watch_stalls(e, now);
		cp_poll_devices(e, now, false);
		/* Stuck reads, split reads, and the tuners' turn. */
		dispatch_tick(e->d, now, near_end(e, now));
		if (i % 5 != 0)
			continue;
		double r;
		if (rate_meter_rate(e->global, now, &r)) {
			for (;;) {
				uint64_t old = atomic_load(&e->peak);
				if (r <= cp_float64frombits(old) || atomic_compare_exchange_strong(&e->peak, &old, cp_float64bits(r)))
					break;
			}
		}
	}
}

static void *flush_main(void *arg)
{
	loop_arg *a = arg;
	int64_t next = mono_ns() + CP_FLUSH_EVERY / 4;
	for (;;) {
		if (stop_sleep(a->stop, next - mono_ns()))
			return NULL;
		int64_t now = mono_ns();
		next += CP_FLUSH_EVERY / 4;
		if (next <= now)
			next = now + CP_FLUSH_EVERY / 4;
		cp_flush_maps(a->e, now);
	}
}

typedef struct {
	copier *e;
	stoptok *parent;
} watch_arg;

/* watch_main is the run's context: a stop of the caller's stops the run, and
 * a stopped run (by the caller, by a destination with a problem, or because
 * it's over) closes the dispatcher's queue. */
static void *watch_main(void *arg)
{
	watch_arg *a = arg;
	copier *e = a->e;
	while (!stop_done(&e->run)) {
		if (a->parent != NULL && stop_done(a->parent)) {
			stop_cancel(&e->run);
			break;
		}
		stop_sleep(&e->run, 5 * NS_MS);
	}
	dispatch_queue_close(dispatch_get_queue(e->d));
	if (e->sw != NULL)
		cp_elevator_wake(&e->sw->el); /* Go's context.AfterFunc(ctx, el.wake) */
	return NULL;
}

static void *writer_main(void *arg)
{
	copier *e = arg;
	cp_ordered_run(e->ordered, &e->run, &e->scan_end);
	return NULL;
}

static void *readers_main(void *arg)
{
	copier *e = arg;
	dispatch_run(e->d, &e->run);
	return NULL;
}

/* --- the engine ----------------------------------------------------------------------- */

copier *copier_new(const plan *p, copier_options opt)
{
	if (opt.retries < 1)
		opt.retries = 1;
	opt.src_medium = opt.src_medium ? xstrdup(opt.src_medium) : NULL;
	opt.dst_medium = opt.dst_medium ? xstrdup(opt.dst_medium) : NULL;
	opt.scratch = opt.scratch ? xstrdup(opt.scratch) : NULL;
	int64_t now = mono_ns();
	copier *e = xcalloc(1, sizeof *e);
	e->plan = p;
	e->opt = opt;
	e->start = now;
	e->global = rate_new(now);
	pthread_mutex_init(&e->mu, NULL);
	pthread_mutex_init(&e->dir_mu, NULL);
	pthread_mutex_init(&e->files_mu, NULL);
	cp_map_init(&e->active);
	cp_map_init(&e->files);
	cp_event_init(&e->scan_end);
	stop_init(&e->run);
	char *anc = cp_existing_ancestor(p->dst);
	e->fold = !cp_case_sensitive(anc);
	free(anc);
	e->stall_line = opt.stall_line;
	if (e->stall_line <= 0)
		e->stall_line = CP_DEFAULT_STALL_LINE;
	if (opt.rescue)
		cp_src_trouble(e, "--rescue: the source is being rescued");
	atomic_store(&e->scanning, true);
	open_devices(e);
	cp_set_profiles(e);
	int window = 1;
	if (opt.order == PLAN_ORDER_HASH && e->ordered == NULL)
		window = DISPATCH_HASH_WINDOW;
	/* The source disks' largest read in one command, for the chunk. */
	int64_t most = 0;
	for (size_t i = 0; i < e->devs.n; i++) {
		cp_dev_watch *w = e->devs.v[i];
		int64_t m = w->view.info.max_read;
		if (strcmp(w->role, "dest") != 0 && m > 0 && (most == 0 || m < most))
			most = m;
	}
	dispatch_options d = {
	    .readers = opt.readers,
	    .tuner = opt.tuner,
	    .slow_lane = opt.slow_lane,
	    .slow_fixed = opt.slow_fixed,
	    .queue = opt.queue,
	    .no_lanes = opt.no_lanes,
	    .stuck_after = opt.stuck_after,
	    .stall_line = e->stall_line,
	    .chunk = opt.chunk,
	    .max_read = most,
	    .region_size = opt.region_size,
	    .fixed = opt.fixed,
	    .window = window,
	};
	if (e->src_dev != NULL)
		d.source_stats = e->src_dev->src;
	if (opt.slow_tuner_set)
		dispatch_options_with_slow_tuner(&d, opt.slow_tuner);
	dispatch_caller c = {
	    .ctx = e,
	    .start = cb_start,
	    .started = cb_started,
	    .gone = cb_gone,
	    .ref = cb_ref,
	    .release = cb_release,
	    .abandon = cb_abandon,
	    .read = copy_chunk,
	    .open = cb_open,
	    .read_at = cb_read_at,
	    .trouble = cb_trouble,
	};
	int batch_files;
	cp_fd_split(fd_limit(), e->ordered != NULL, opt.verify, &d.max_open, &batch_files);
	dispatch_ahead a = {e->ordered, cp_ordered_ahead}; /* left out without the ordered writer */
	e->d = dispatch_new(&c, e->ordered ? &a : NULL, d, now);
	return e;
}

int copier_run(copier *e, stoptok *parent, qerr *err)
{
	int rc = 0;
	if (e->start_err != NULL) {
		rc = qerr_set(err, 0, "%s", e->start_err);
		goto out;
	}
	if (cp_mkdir_all(e->plan->dst, 0755, err) != 0) {
		rc = -1;
		goto out;
	}
	atomic_store(&e->run_live, true);
	e->parent = parent;
	cp_dir_for(e, e->plan->dst, "");
	watch_arg wa = {e, parent};
	pthread_t watcher = thread_start(watch_main, &wa);
	pthread_t scanner = thread_start(scan_main, e);
	pthread_t writer = {0}, readers = {0};
	if (e->ordered != NULL)
		writer = thread_start(writer_main, e);
	if (e->sw == NULL)
		readers = thread_start(readers_main, e); /* v5's workers, through the dispatcher */
	stoptok stop;
	stop_init(&stop);
	loop_arg la = {e, &stop};
	pthread_t ctl = thread_start(control_main, &la);
	pthread_t flusher = thread_start(flush_main, &la);
	if (e->sw != NULL) {
		cp_sweep_all(e, &e->run, &writer, e->ordered != NULL); /* a spinning source: it closes the writer itself */
	} else {
		pthread_join(readers, NULL);
		if (e->ordered != NULL) {
			cp_ordered_close(e->ordered);
			pthread_join(writer, NULL);
		}
		bury(e);
	}
	pthread_join(scanner, NULL); /* nothing may log after run returns */
	if (e->ordered != NULL && e->ordered->scratch != NULL)
		cp_scratch_close(e->ordered->scratch);
	stop_cancel(&stop);
	pthread_join(ctl, NULL);
	pthread_join(flusher, NULL);
	stop_destroy(&stop);
	if ((parent != NULL && stop_done(parent)) || atomic_load(&e->dst_problem.on))
		atomic_store(&e->canceled, true);
	else
		fix_dirs(e);
	cp_poll_devices(e, mono_ns(), true);
	atomic_store(&e->done, true);
	stop_cancel(&e->run); /* Go's deferred cancel */
	pthread_join(watcher, NULL);
	e->parent = NULL; /* the caller's token may go now */
out:
	close_devices(e);
	return rc;
}

static int by_age(const void *a, const void *b)
{
	int64_t x = ((const status_active *)a)->age, y = ((const status_active *)b)->age;
	return x > y ? -1 : x < y;
}

void copier_snapshot(copier *e, status_snapshot *s)
{
	int64_t now = mono_ns();
	s->now = now;
	s->start = e->start;
	s->scanning = atomic_load(&e->scanning);
	s->files_total = atomic_load(&e->files_total);
	s->files_done = atomic_load(&e->files_done);
	s->files_skipped = atomic_load(&e->files_skipped);
	s->files_failed = atomic_load(&e->files_failed);
	s->links = atomic_load(&e->links);
	s->dirs = atomic_load(&e->dirs_seen);
	s->bytes_total = atomic_load(&e->bytes_total);
	s->bytes_done = atomic_load(&e->bytes_done);
	s->bytes_skipped = atomic_load(&e->bytes_skipped);
	s->bytes_failed = atomic_load(&e->bytes_failed);
	s->retries = atomic_load(&e->retries);
	s->canceled = atomic_load(&e->canceled);
	s->done = atomic_load(&e->done);
	s->bytes_resumed = atomic_load(&e->bytes_resumed);
	s->bytes_zeroed = atomic_load(&e->bytes_zeroed);
	s->bad_ranges = atomic_load(&e->bad_ranges);
	s->bad_bytes = atomic_load(&e->bad_bytes);
	s->bad_files = atomic_load(&e->bad_files);
	s->files_rescued = atomic_load(&e->files_rescued);
	s->rescue = e->opt.rescue;
	s->peak = cp_float64frombits(atomic_load(&e->peak));
	s->verified = atomic_load(&e->verified);
	status_set(&s->src_problem, cp_problem_reason(&e->src_problem));
	status_set(&s->dst_problem, cp_problem_reason(&e->dst_problem));
	cp_sweep_snapshot(e, s);
	status_set(&s->src_profile, cp_profile_name(e->src_hdd));
	status_set(&s->dst_profile, cp_profile_name(e->dst_hdd));
	status_set(&s->src_profile_how, e->src_how);
	status_set(&s->dst_profile_how, e->dst_how);
	cp_ordered *w = e->ordered;
	if (w != NULL) {
		s->ordered = true;
		status_set(&s->layout, plan_layout_string(e->opt.layout));
		s->buffer_held = atomic_load(&w->held_now);
		s->buffer_peak = atomic_load(&w->held_peak);
		s->buffer_ram = w->ram;
		s->scratch_held = atomic_load(&w->scratch_now);
		if (w->scratch != NULL)
			s->scratch_cap = w->scratch->cap;
		s->batches = atomic_load(&w->batches);
		s->flush_time = atomic_load(&w->flush_time);
		s->writer_waiting = atomic_load(&w->waiting);
		s->landed_adjacent = atomic_load(&w->adjacent);
		s->landed_apart = atomic_load(&w->apart);
		s->landed_split = atomic_load(&w->split);
	}
	dispatch_stats ds;
	dispatch_get_stats(e->d, now, &ds);
	s->tuner = ds.tuner;
	s->slow_tuner = ds.slow_tuner;
	s->queue = ds.queue;
	status_set(&s->queue_how, ds.queue_how);
	s->slow_lane = ds.slow_lane;
	s->in_fly = ds.in_fly;
	s->in_slow = ds.in_slow;
	s->in_try = ds.in_try;
	s->in_probe = ds.in_probe;
	s->reserve = ds.reserve;
	s->filling = ds.filling;
	s->probed = ds.probed;
	s->probed_fresh = ds.probed_fresh;
	s->sweep = ds.sweep;
	s->sweep_done = ds.sweep_done;
	s->sweep_of = ds.sweep_of;
	status_set(&s->chunk_how, ds.chunk_how);
	s->reading = ds.reading;
	s->stuck = ds.stuck;
	s->peak_stuck = ds.peak_stuck;
	s->quarantined = ds.quarantined;
	s->chunk = ds.chunk;
	s->rate_ok = rate_meter_rate(e->global, now, &s->rate);
	s->rate_settled = rate_meter_settled(e->global);
	rate_meter_average(e->global, now, &s->avg);
	/* The peak is sampled ten times a second; a run shorter than that, or the
	 * moment now, may be higher. */
	s->peak = fmax(s->peak, fmax(s->rate, s->avg));
	s->idle = rate_meter_idle(e->global, now);
	if (e->opt.errors != NULL) {
		s->errors = errlog_count(e->opt.errors);
		status_set(&s->error_file, errlog_path(e->opt.errors));
		char *last = errlog_last(e->opt.errors);
		status_set(&s->last_error, last);
		free(last);
	}
	pthread_mutex_lock(&e->mu);
	for (size_t i = 0; i < e->active.cap; i++) {
		if (e->active.used[i] != 1)
			continue;
		cp_file *f = e->active.vals[i];
		status_active a = {
		    .show = xstrdup(f->show),
		    .size = f->size,
		    .done = atomic_load(&f->done),
		    .age = now - f->started,
		    .reading = atomic_load(&f->reads) > 0 || dispatch_file_reading(&f->dp),
		    .quarantined = dispatch_file_quarantined(&f->dp),
		};
		a.recovered = dispatch_file_recovered(&f->dp);
		a.slow_lane = dispatch_file_in_slow_lane(&f->dp);
		if (f->meter != NULL)
			a.rate_ok = rate_meter_rate(f->meter, now, &a.rate);
		vec_push(&s->active, a);
	}
	for (size_t i = 0; i < e->devs.n; i++)
		vec_push(&s->devices, e->devs.v[i]->view);
	pthread_mutex_unlock(&e->mu);
	if (s->active.n > 1)
		qsort(s->active.v, s->active.n, sizeof s->active.v[0], by_age);
}

void copier_free(copier *e)
{
	if (e == NULL)
		return;
	close_devices(e);
	dispatch_free(e->d);
	bury(e);
	for (size_t i = 0; i < e->files.cap; i++)
		if (e->files.used[i] == 1)
			file_free(e->files.vals[i]);
	cp_map_free(&e->files);
	cp_map_free(&e->active);
	for (size_t i = 0; i < e->dirs.n; i++)
		free(e->dirs.v[i].dst);
	vec_free(&e->dirs);
	cp_strmap_free(&e->seen);
	cp_strmap_free(&e->tmps);
	for (size_t i = 0; i < e->dir_by_dst.cap; i++) {
		if (e->dir_by_dst.used[i] == 1) {
			cp_dir_state *d = e->dir_by_dst.vals[i];
			free(d->dst);
			free(d->src);
			free(d);
		}
	}
	cp_strmap_free(&e->dir_by_dst);
	for (size_t i = 0; i < e->devs.n; i++) {
		vec_free(&e->devs.v[i]->hist);
		free(e->devs.v[i]);
	}
	vec_free(&e->devs);
	if (e->ordered != NULL) {
		cp_scratch *sc = e->ordered->scratch;
		cp_ordered_free(e->ordered);
		cp_scratch_free(sc);
	}
	cp_sweeper_free(e->sw);
	rate_meter_free(e->global);
	free(atomic_load(&e->src_problem.why));
	free(atomic_load(&e->dst_problem.why));
	free(e->start_err);
	free((char *)e->opt.src_medium);
	free((char *)e->opt.dst_medium);
	free((char *)e->opt.scratch);
	cp_event_destroy(&e->scan_end);
	stop_destroy(&e->run);
	pthread_mutex_destroy(&e->mu);
	pthread_mutex_destroy(&e->dir_mu);
	pthread_mutex_destroy(&e->files_mu);
	free(e);
}
