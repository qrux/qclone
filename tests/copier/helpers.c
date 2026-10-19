/* helpers.c: see helpers.h. */
#include "helpers.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

char *jn(const char *a, const char *b) { return path_join(a, b); }

char *slash(const char *p) { return xasprintf("%s/", p); }

char *sub(const char *name)
{
	char *p = path_join(t_tmpdir(), name);
	mkdir(p, 0755);
	return p;
}

static void mkdirs(const char *p)
{
	struct stat st;
	if (stat(p, &st) == 0)
		return;
	char *d = path_dir(p);
	if (strcmp(d, p) != 0)
		mkdirs(d);
	free(d);
	mkdir(p, 0755);
}

void set_mtime(const char *path, int64_t t)
{
	struct timespec ts[2] = {{(time_t)(t / NS_S), (long)(t % NS_S)}, {(time_t)(t / NS_S), (long)(t % NS_S)}};
	utimensat(AT_FDCWD, path, ts, AT_SYMLINK_NOFOLLOW);
}

void make_tree(const char *root, const spec *files, size_t n)
{
	uint64_t rng = 0x9e3779b97f4a7c15ULL ^ (uint64_t)n;
	for (size_t i = 0; i < n; i++) {
		char *p = path_join(root, files[i].path);
		char *d = path_dir(p);
		mkdirs(d);
		free(d);
		size_t size = (size_t)files[i].size;
		uint8_t *b = xmalloc(size ? size : 1);
		for (size_t k = 0; k < size; k++) {
			rng ^= rng << 13;
			rng ^= rng >> 7;
			rng ^= rng << 17;
			b[k] = (uint8_t)(rng >> 24);
		}
		mode_t mode = files[i].mode ? files[i].mode : 0644;
		int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, mode);
		REQUIRE(fd >= 0, "create %s: %s", p, strerror(errno));
		REQUIRE(write_all(fd, b, size) == 0, "write %s", p);
		close(fd);
		chmod(p, mode);
		set_mtime(p, TREE_MTIME);
		free(b);
		free(p);
	}
}

copier_options opts(const char *err_path)
{
	tuner_config cfg = tuner_default_config();
	cfg.max_readers = 8;
	char *args[] = {"test"};
	return (copier_options){
	    .readers = 4,
	    .tuner = cfg,
	    .slow_lane = 4,
	    .queue = 32,
	    .chunk = 256 << 10,
	    .modify_window = NS_S,
	    .retries = 3,
	    .errors = errlog_new(err_path, args, 1, wall_ns()),
	};
}

copier_options lanes(const char *err_path, int w, int r, int q, plan_order order)
{
	copier_options o = opts(err_path);
	o.fixed = o.slow_fixed = true;
	o.readers = w;
	o.slow_lane = r;
	o.queue = q;
	o.chunk = 64 << 10;
	o.order = order;
	return o;
}

copier_options in_order(const char *err_path, int readers, plan_order order)
{
	copier_options o = opts(err_path);
	o.fixed = o.no_lanes = true;
	o.readers = readers;
	o.chunk = 128 << 10;
	o.order = order;
	return o;
}

plan *resolve_v(const char *const *args)
{
	size_t n = 0;
	while (args[n])
		n++;
	plan_error *perr = NULL;
	plan *p = plan_resolve(args, n, &perr);
	REQUIRE(p != NULL, "plan: %s", perr ? perr->msg : "?");
	return p;
}

/* The plans of the engines the helpers made, freed with them. */
static struct {
	copier *e;
	plan *p;
} engines[64];

static void keep_plan(copier *e, plan *p)
{
	for (size_t i = 0; i < QC_LEN(engines); i++) {
		if (engines[i].e == NULL) {
			engines[i].e = e;
			engines[i].p = p;
			return;
		}
	}
	qc_fatal("too many engines in one test");
}

copier *new_engine(const char *const *args, copier_options o)
{
	plan *p = resolve_v(args);
	copier *e = copier_new(p, o);
	keep_plan(e, p);
	return e;
}

void engine_free(copier *e)
{
	for (size_t i = 0; i < QC_LEN(engines); i++) {
		if (engines[i].e == e && e != NULL) {
			copier_free(e);
			plan_free(engines[i].p);
			engines[i].e = NULL;
			engines[i].p = NULL;
			return;
		}
	}
	copier_free(e);
}

void run_engine(copier *e, copier_options *o, stoptok *stop)
{
	qerr err = {0};
	int rc = copier_run(e, stop, &err);
	if (o->errors)
		errlog_close(o->errors);
	REQUIRE(rc == 0, "run: %s", err.msg);
}

status_snapshot snap(copier *e)
{
	status_snapshot s = {0};
	copier_snapshot(e, &s);
	return s;
}

copier *run(const char *const *args, copier_options o, status_snapshot *s)
{
	copier *e = new_engine(args, o);
	run_engine(e, &o, NULL);
	if (s)
		copier_snapshot(e, s);
	return e;
}

copier *run_with(const char *const *args, copier_options o, fault_fn fault, void *ctx)
{
	copier *e = new_engine(args, o);
	e->read_fault = fault;
	e->read_fault_ctx = ctx;
	run_engine(e, &o, NULL);
	return e;
}

typedef struct {
	copier *e;
	poll_fn poll;
	void *ctx;
	stoptok ran;
} poller;

static void *poll_main(void *arg)
{
	poller *p = arg;
	while (!stop_sleep(&p->ran, 5 * NS_MS)) {
		status_snapshot s = snap(p->e);
		p->poll(p->ctx, mono_ns(), &s);
		status_snapshot_free(&s);
	}
	return NULL;
}

copier *run_polled(const char *const *args, copier_options o, fault_fn fault, void *fctx, poll_fn poll, void *pctx)
{
	copier *e = new_engine(args, o);
	e->read_fault = fault;
	e->read_fault_ctx = fctx;
	poller p = {e, poll, pctx, {0}};
	stop_init(&p.ran);
	pthread_t t = thread_start(poll_main, &p);
	qerr err = {0};
	int rc = copier_run(e, NULL, &err);
	stop_cancel(&p.ran);
	pthread_join(t, NULL);
	stop_destroy(&p.ran);
	REQUIRE(rc == 0, "run: %s", err.msg);
	if (o.errors)
		errlog_close(o.errors);
	return e;
}

char *read_all(const char *path, size_t *n)
{
	size_t k = 0;
	char *b = t_read_file(path, &k);
	if (b == NULL) {
		b = xstrdup("");
		k = 0;
	}
	if (n)
		*n = k;
	return b;
}

bool same_file(const char *a, const char *b)
{
	size_t na, nb;
	char *x = t_read_file(a, &na), *y = t_read_file(b, &nb);
	bool same = x != NULL && y != NULL && na == nb && memcmp(x, y, na) == 0;
	free(x);
	free(y);
	return same;
}

bool exists(const char *path)
{
	struct stat st;
	return lstat(path, &st) == 0;
}

static int64_t st_mtime_ns(const struct stat *st)
{
#if defined(__APPLE__)
	return (int64_t)st->st_mtimespec.tv_sec * NS_S + st->st_mtimespec.tv_nsec;
#else
	return (int64_t)st->st_mtim.tv_sec * NS_S + st->st_mtim.tv_nsec;
#endif
}

int64_t mtime_of(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0)
		return 0;
	return st_mtime_ns(&st);
}

static char *read_link_s(const char *p)
{
	char buf[4096];
	ssize_t n = readlink(p, buf, sizeof buf - 1);
	if (n < 0)
		return xstrdup("");
	buf[n] = 0;
	return xstrdup(buf);
}

static void tree_walk(const char *src, const char *dst, const char *rel, int *count)
{
	char *p = rel[0] ? path_join(src, rel) : xstrdup(src);
	char *q = rel[0] ? path_join(dst, rel) : xstrdup(dst);
	const char *name = rel[0] ? rel : ".";
	struct stat si, di;
	if (lstat(p, &si) != 0)
		goto out;
	if (lstat(q, &di) != 0) {
		t_fail(__FILE__, __LINE__, "missing %s", name);
		goto out;
	}
	if (si.st_mode != di.st_mode)
		t_fail(__FILE__, __LINE__, "%s: mode %o, want %o", name, (unsigned)di.st_mode, (unsigned)si.st_mode);
	if (S_ISREG(si.st_mode)) {
		(*count)++;
		if (!same_file(p, q))
			t_fail(__FILE__, __LINE__, "%s: contents differ", name);
		if (st_mtime_ns(&si) != st_mtime_ns(&di))
			t_fail(__FILE__, __LINE__, "%s: mtime %lld, want %lld", name, (long long)st_mtime_ns(&di),
			       (long long)st_mtime_ns(&si));
	} else if (S_ISLNK(si.st_mode)) {
		char *a = read_link_s(p), *b = read_link_s(q);
		if (strcmp(a, b) != 0)
			t_fail(__FILE__, __LINE__, "%s: link \"%s\", want \"%s\"", name, b, a);
		free(a);
		free(b);
	} else if (S_ISDIR(si.st_mode)) {
		if (rel[0] && st_mtime_ns(&si) != st_mtime_ns(&di))
			t_fail(__FILE__, __LINE__, "dir %s: mtime %lld, want %lld", name, (long long)st_mtime_ns(&di),
			       (long long)st_mtime_ns(&si));
		DIR *d = opendir(p);
		if (d != NULL) {
			strvec names = {0};
			struct dirent *de;
			while ((de = readdir(d)) != NULL)
				if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0)
					strvec_push(&names, de->d_name);
			closedir(d);
			for (size_t i = 0; i < names.n; i++) {
				char *r = rel[0] ? path_join(rel, names.v[i]) : xstrdup(names.v[i]);
				tree_walk(src, dst, r, count);
				free(r);
			}
			strvec_free(&names);
		}
	}
out:
	free(p);
	free(q);
}

int same_tree(const char *src, const char *dst)
{
	int n = 0;
	tree_walk(src, dst, "", &n);
	return n;
}

static void count_partials(const char *dir, int *n, bool report)
{
	DIR *d = opendir(dir);
	if (d == NULL)
		return;
	struct dirent *de;
	strvec subs = {0};
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		char *p = path_join(dir, de->d_name);
		if (str_has_prefix(de->d_name, ".qclone-")) {
			(*n)++;
			if (report)
				t_fail(__FILE__, __LINE__, "leftover partial file %s", p);
		}
		struct stat st;
		if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode))
			strvec_push(&subs, p);
		free(p);
	}
	closedir(d);
	for (size_t i = 0; i < subs.n; i++)
		count_partials(subs.v[i], n, report);
	strvec_free(&subs);
}

void no_partials(const char *dst)
{
	int n = 0;
	count_partials(dst, &n, true);
}

int partials(const char *dst)
{
	int n = 0;
	count_partials(dst, &n, false);
	return n;
}

void check_run(copier *e, int64_t files, const char *src, const char *dst)
{
	status_snapshot s = snap(e);
	REQUIRE(s.files_done == files && s.errors == 0 && s.stuck == 0,
	        "done %lld of %lld, errors %lld (%s), %d still counted stuck", (long long)s.files_done, (long long)files,
	        (long long)s.errors, status_str(s.last_error), s.stuck);
	status_snapshot_free(&s);
	same_tree(src, dst);
}

int bad_drive(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)show;
	const cp_ranges *bad = ctx;
	for (size_t i = 0; i < bad->n; i++) {
		cp_span s = bad->v[i];
		if (off < cp_span_end(s) && s.off < off + n)
			return qerr_set(err, EIO, "input/output error");
	}
	return 0;
}

/* --- drive ----------------------------------------------------------------- */

drive *new_drive(bool (*slow)(void *, const char *, int64_t), void *slow_ctx, int64_t slow_for, int64_t fast_for,
                 int fast_total)
{
	drive *d = xcalloc(1, sizeof *d);
	d->slow = slow;
	d->slow_ctx = slow_ctx;
	d->slow_for = slow_for;
	d->fast_for = fast_for;
	d->fast_left = fast_total;
	d->fast_at_slow_key = -1;
	d->fast_at_slow = -1;
	pthread_mutex_init(&d->mu, NULL);
	return d;
}

static int get_count(cp_strmap *m, const char *k) { return (int)(intptr_t)cp_strmap_get(m, k, NULL); }

int drive_per_max(drive *d, const char *show)
{
	pthread_mutex_lock(&d->mu);
	int n = get_count(&d->per_max, show);
	pthread_mutex_unlock(&d->mu);
	return n;
}

int drive_read(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)n;
	(void)err;
	drive *d = ctx;
	bool slow = d->slow(d->slow_ctx, show, off);
	pthread_mutex_lock(&d->mu);
	d->all++;
	d->all_max = QC_MAX(d->all_max, d->all);
	int per = get_count(&d->per, show) + 1;
	cp_strmap_put(&d->per, show, (void *)(intptr_t)per);
	cp_strmap_put(&d->per_max, show, (void *)(intptr_t)QC_MAX(get_count(&d->per_max, show), per));
	if (slow && d->fast_left > 0) {
		int in_slow = 0;
		for (size_t i = 0; i < d->per.cap; i++)
			if (d->per.used[i] == 1 && str_has_prefix(d->per.keys[i], "a-"))
				in_slow += (int)(intptr_t)d->per.vals[i];
		d->slow_before_fast_done = QC_MAX(d->slow_before_fast_done, in_slow);
	}
	pthread_mutex_unlock(&d->mu);
	sleep_ns(slow ? d->slow_for : d->fast_for);
	pthread_mutex_lock(&d->mu);
	d->all--;
	cp_strmap_put(&d->per, show, (void *)(intptr_t)(get_count(&d->per, show) - 1));
	if (slow) {
		d->slow_done++;
		if (d->slow_done == d->fast_at_slow_key)
			d->fast_at_slow = d->fast_done;
	} else {
		d->fast_done++;
		d->fast_left--;
		d->last_fast = mono_ns();
		if (d->first_fast == 0)
			d->first_fast = d->last_fast;
	}
	pthread_mutex_unlock(&d->mu);
	return 0;
}

/* --- slots_drive ------------------------------------------------------------ */

void slots_init(slots_drive *s, int slots, int64_t hold)
{
	memset(s, 0, sizeof *s);
	pthread_mutex_init(&s->mu, NULL);
	s->slots = slots;
	s->hold = hold;
}

void slots_take(slots_drive *s)
{
	pthread_mutex_lock(&s->mu);
	if (s->in < s->slots && s->head == NULL) {
		s->in++;
		pthread_mutex_unlock(&s->mu);
		return;
	}
	slot_waiter w = {.go = false, .next = NULL};
	pthread_cond_init(&w.c, NULL);
	if (s->tail)
		s->tail->next = &w;
	else
		s->head = &w;
	s->tail = &w;
	while (!w.go)
		pthread_cond_wait(&w.c, &s->mu);
	pthread_mutex_unlock(&s->mu);
	pthread_cond_destroy(&w.c);
}

void slots_give(slots_drive *s)
{
	pthread_mutex_lock(&s->mu);
	slot_waiter *w = s->head;
	if (w != NULL) { /* the slot passes to the oldest waiter */
		s->head = w->next;
		if (s->head == NULL)
			s->tail = NULL;
		w->go = true;
		pthread_cond_signal(&w->c);
	} else {
		s->in--;
	}
	pthread_mutex_unlock(&s->mu);
}

int slots_read(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)show, (void)off, (void)n, (void)err;
	slots_drive *s = ctx;
	slots_take(s);
	sleep_ns(s->hold);
	slots_give(s);
	return 0;
}

/* --- the ordered writer's log ------------------------------------------------ */

void write_log_init(write_log *l)
{
	memset(l, 0, sizeof *l);
	pthread_mutex_init(&l->mu, NULL);
}

void write_log_hook(void *ctx, const char *show, int64_t off, int64_t n, bool walking)
{
	write_log *l = ctx;
	pthread_mutex_lock(&l->mu);
	if (walking)
		l->walking++;
	bool seen;
	int64_t at = (int64_t)(intptr_t)cp_strmap_get(&l->last, show, &seen) - 1;
	if (!seen)
		strvec_push(&l->files, show);
	else if (off < at)
		strvec_push(&l->back, show);
	if (l->files.n > 0 && strcmp(l->files.v[l->files.n - 1], show) != 0) {
		char *s = xasprintf("%s (after another file)", show);
		strvec_push(&l->back, s);
		free(s);
	}
	cp_strmap_put(&l->last, show, (void *)(intptr_t)(off + n + 1));
	pthread_mutex_unlock(&l->mu);
}

char *joined(const strvec *v, const char *sep) { return strvec_join(v, sep); }

/* --- records and tags ---------------------------------------------------------- */

/* The eight attributes of a v6.2 hash record. */
static const char *const record_names[] = {"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"};

/* write_record gives path a full v6.2 record, as v6.2 wrote them (the values
 * only look like one: nothing reads them now). */
void write_record(const char *path)
{
	for (size_t i = 0; i < QC_LEN(record_names); i++) {
		char *name = xasprintf("%s%s", CP_RECORD_PREFIX, record_names[i]);
		char *val = xasprintf("00%s", record_names[i]);
		qerr err = {0};
		REQUIRE(xattr_set(path, name, val, strlen(val), &err) == 0, "%s", err.msg);
		free(name);
		free(val);
	}
}

/* no_record: path carries no user.qrux.revfs.* attribute. */
void no_record(const char *path)
{
	strvec names = {0};
	xattr_list(path, &names, NULL);
	for (size_t i = 0; i < names.n; i++) {
		if (str_has_prefix(names.v[i], CP_RECORD_PREFIX)) {
			char *b = path_base(path);
			t_fail(__FILE__, __LINE__, "%s carries %s", b, names.v[i]);
			free(b);
		}
	}
	strvec_free(&names);
}

bool yellow(const char *path)
{
	strvec tags = {0};
	tag_read(path, &tags, NULL);
	bool y = tag_has_yellow(tags.v, tags.n);
	strvec_free(&tags);
	return y;
}
