/* cleanup.c: qclone --remove-revfs-xattrs (spec qclone-v7.3 section 7): it
 * counts, and with --apply removes, every extended attribute whose name
 * starts with user.qrux.revfs. (v6.2's hash records) on every regular file,
 * folder and symlink under each ROOT, the ROOT included; for a symlink, the
 * link's own. Nothing else is touched: no other attribute, no data, mode,
 * owner, ACL, flags or times, and no file is created, renamed or removed.
 * It's qclone's only operation that writes to a source, and it writes only
 * those removals. Symlinks are never followed, and no value is ever read.
 * See cleanup.h. */
#include "cleanup/cleanup.h"

#include "devstat/devstat.h"
#include "errlog/errlog.h"
#include "plan/plan.h"
#include "rate/rate.h"
#include "ui/ui.h"
#include "xattr/xattr.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/* names are v6.2's eight, counted by name; any other name with the prefix
 * is "other names", never shown, since it could be anything. */
static const char *const names[] = {"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"};
#define NNAMES ((int)QC_LEN(names))

/* The kinds of entry a record can be on. */
enum { KIND_FILE = 1, KIND_DIR, KIND_LINK };

/* root is one ROOT and its counts. */
typedef struct {
	int n;
	char *arg, *abs;
	struct stat info;
	_Atomic int64_t entries;
	_Atomic int64_t files, dirs, links; /* entries carrying a record */
	_Atomic int64_t with_records;
} root;

struct cleanup {
	cleanup_options opt; /* its strings and arrays are the run's own copies */
	strvec roots_typed, args;
	char *errors;
	scan_fs fsys;
	VEC(root *) roots;
	char *err_path;
	errlog *errs;
	atomic_bool stopped;
	stoptok stop; /* the walk's: cancelled by the visit that sees stopped */

	_Atomic int64_t by_name[NNAMES + 1]; /* the eight names, then "other names" */
	_Atomic int64_t attrs, entries_touched; /* attributes removed (or found), and entries they were on */
	_Atomic int64_t failed_entries, failed_att;
	_Atomic int64_t not_entered;
	_Atomic int64_t walked;

	/* The display's (cleanup_snapshot). */
	int64_t start;     /* mono_ns */
	rate_meter *meter; /* entries walked */
	pthread_mutex_t current_mu;
	char *current; /* the entry in hand (NULL: none yet) */
	atomic_bool finished;
	status_watcher *watch;
};

/* why is an error's reason without its operation and path (Go's
 * PathError.Err): the errno's text, or the message of an error that has
 * none. */
static const char *why(const qerr *e, char buf[128])
{
	if (e->code != 0)
		return errno_text(e->code, buf);
	return e->msg;
}

/* named adds the terminal-only line naming root n. */
static exit_refusal *named(cleanup *r, exit_refusal *ref, int n)
{
	char what[32];
	snprintf(what, sizeof what, "root %d", n);
	char *q = ui_shell_quote(r->opt.roots[n - 1]);
	exit_refusal_name(ref, what, q);
	free(q);
	return ref;
}

/* inside is the first ROOT whose tree holds dir, or 0. */
static int inside(cleanup *r, const char *dir)
{
	for (size_t i = 0; i < r->roots.n; i++)
		if (plan_under(dir, &r->roots.v[i]->info))
			return r->roots.v[i]->n;
	return 0;
}

/* create_error_file makes the error file at the first error: checked again,
 * exclusive, never through a symlink, mode 0600. It's the one file this
 * mode creates. */
static int create_error_file(const char *path, void *ctx, qerr *err)
{
	cleanup *r = ctx;
	char *dir = path_dir(path);
	int n = inside(r, dir);
	free(dir);
	if (n > 0)
		return qerr_set(err, 0, "it would be inside root %d", n);
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return qerr_sys(err, errno, "open", path);
	return fd;
}

static cleanup *refuse(cleanup *r, exit_refusal *ref, exit_refusal **out)
{
	if (out != NULL)
		*out = ref;
	else
		exit_refusal_free(ref);
	cleanup_free(r);
	return NULL;
}

/* check_errors: the error file can't be inside a ROOT (11), whether it's the
 * default one in the current folder or --errors names it, through a
 * symlinked parent or not. */
static exit_refusal *check_errors(cleanup *r)
{
	if (r->errors == NULL || r->errors[0] == 0) {
		r->err_path = errlog_default_path(r->opt.started);
		char cwd[4096];
		if (getcwd(cwd, sizeof cwd) != NULL) {
			int n = inside(r, cwd);
			if (n > 0)
				return named(r,
				             exit_new(EXIT_INSIDE,
				                      "the error file would be made in this folder, which is inside root %d; pass "
				                      "--errors with a file outside every folder given, or run qclone from elsewhere",
				                      n),
				             n);
		}
		return NULL;
	}
	r->err_path = xstrdup(r->errors);
	char *parent = path_dir(r->err_path);
	int n = inside(r, parent);
	free(parent);
	if (n > 0)
		return named(r, exit_new(EXIT_INSIDE, "--errors would be inside root %d; put it outside every folder given", n),
		             n);
	char *real = realpath(r->err_path, NULL);
	if (real != NULL) {
		char *d = path_dir(real);
		n = inside(r, d);
		free(d);
		free(real);
		if (n > 0)
			return named(
			    r, exit_new(EXIT_INSIDE, "--errors would be inside root %d; put it outside every folder given", n), n);
	}
	return NULL;
}

/* check_roots: each ROOT is a folder (15), none is inside another (14), and
 * none is on a volume mounted read-only (18). */
static exit_refusal *check_roots(cleanup *r)
{
	char buf[128];
	for (size_t i = 0; i < r->opt.nroots; i++) {
		const char *arg = r->opt.roots[i];
		int n = (int)i + 1;
		struct stat fi;
		qerr err = {0};
		if (r->fsys.stat(r->fsys.ctx, arg, &fi, &err) != 0) {
			if (err.code == ENOENT)
				return named(r, exit_new(EXIT_NOTDIR, "root %d doesn't exist", n), n);
			return named(r, exit_new(EXIT_NOTDIR, "root %d can't be opened: %s", n, why(&err, buf)), n);
		}
		if (!S_ISDIR(fi.st_mode))
			return named(r, exit_new(EXIT_NOTDIR, "root %d isn't a folder", n), n);
		root *rt = xcalloc(1, sizeof *rt);
		rt->n = n;
		rt->arg = xstrdup(arg);
		rt->abs = path_abs(arg, NULL);
		if (rt->abs == NULL)
			rt->abs = xstrdup(""); /* Go's filepath.Abs on an error */
		rt->info = fi;
		vec_push(&r->roots, rt);
	}
	for (size_t i = 0; i < r->roots.n; i++)
		for (size_t j = 0; j < r->roots.n; j++) {
			root *a = r->roots.v[i], *b = r->roots.v[j];
			if (i != j && plan_under(a->abs, &b->info))
				return named(r, named(r, exit_new(EXIT_NESTED, "root %d is inside root %d", a->n, b->n), a->n), b->n);
		}
	for (size_t i = 0; i < r->roots.n; i++) {
		root *rt = r->roots.v[i];
		scan_volume v;
		qerr err = {0};
		if (r->fsys.statfs(r->fsys.ctx, rt->arg, &v, &err) != 0)
			return named(r, exit_new(EXIT_NOTDIR, "root %d's volume can't be looked at: %s", rt->n, why(&err, buf)),
			             rt->n);
		if (v.read_only) {
			char *q = ui_shell_quote(v.mount_point);
			exit_refusal *ref =
			    exit_new(EXIT_READONLY, "root %d's volume %s is mounted read-only; nothing can be removed", rt->n, q);
			free(q);
			return named(r, ref, rt->n);
		}
	}
	return NULL;
}

cleanup *cleanup_prepare(const cleanup_options *o, exit_refusal **refusal)
{
	if (refusal != NULL)
		*refusal = NULL;
	cleanup *r = xcalloc(1, sizeof *r);
	r->opt = *o;
	for (size_t i = 0; i < o->nroots; i++)
		strvec_push(&r->roots_typed, o->roots[i]);
	for (size_t i = 0; i < o->nargs; i++)
		strvec_push(&r->args, o->args[i]);
	r->opt.roots = r->roots_typed.v;
	r->opt.args = r->args.v;
	r->errors = o->errors ? xstrdup(o->errors) : NULL;
	r->opt.errors = r->errors;
	r->fsys = o->fs ? *o->fs : scan_os();
	pthread_mutex_init(&r->current_mu, NULL);
	stop_init(&r->stop);
	if (o->nroots == 0)
		return refuse(r, exit_new(EXIT_USAGE, "--remove-revfs-xattrs needs at least one folder"), refusal);
	exit_refusal *ref = check_roots(r);
	if (ref == NULL)
		ref = check_errors(r);
	if (ref != NULL)
		return refuse(r, ref, refusal);
	r->errs = errlog_new(r->err_path, r->opt.args, r->opt.nargs, r->opt.started);
	errlog_set_opener(r->errs, create_error_file, r);
	r->start = mono_ns();
	r->meter = rate_new(r->start);
	devstat_source src = {0};
	if (devstat_for_path(r->roots.v[0]->abs, &src, NULL) == 0)
		r->watch = status_watcher_new("source+dest", src);
	return r;
}

int cleanup_error_file(cleanup *r, qerr *err) { return errlog_open_now(r->errs, err); }

void cleanup_stop(cleanup *r) { atomic_store(&r->stopped, true); }

void cleanup_log_panic(cleanup *r, const char *msg)
{
	errlog_log(r->errs, "panic", "qclone", msg);
	errlog_close(r->errs);
}

/* The FS as plan_walkfs takes it. */
static int seam_lstat(void *ctx, const char *path, struct stat *st, qerr *err)
{
	cleanup *r = ctx;
	return r->fsys.lstat(r->fsys.ctx, path, st, err);
}

static int seam_open_dir(void *ctx, const char *path, qerr *err)
{
	cleanup *r = ctx;
	return r->fsys.open_dir(r->fsys.ctx, path, err);
}

/* inode is one hard-linked file seen, by device and inode: a chain per hash
 * in the seen map. */
typedef struct inode {
	uint64_t dev, ino;
	struct inode *next;
} inode;

/* seen_before notes dev and ino, and says whether they were noted already. */
static bool seen_before(u64map *m, uint64_t dev, uint64_t ino)
{
	uint64_t k = hash_u64(hash_u64(dev) ^ ino);
	bool found;
	inode *head = u64map_get(m, k, &found);
	for (inode *i = head; i != NULL; i = i->next)
		if (i->dev == dev && i->ino == ino)
			return true;
	inode *in = xmalloc(sizeof *in);
	*in = (inode){dev, ino, head};
	u64map_put(m, k, in);
	return false;
}

static void seen_free(u64map *m)
{
	for (size_t i = 0; i < m->cap; i++)
		if (m->used[i] == 1)
			for (inode *in = m->vals[i], *next; in != NULL; in = next) {
				next = in->next;
				free(in);
			}
	u64map_free(m);
}

static int name_index(const char *n)
{
	const char *s = n + strlen(CLEANUP_PREFIX);
	for (int i = 0; i < NNAMES; i++)
		if (strcmp(s, names[i]) == 0)
			return i;
	return NNAMES;
}

/* entry does one entry: its names listed (after lstat shows it's still the
 * entry the walk saw), and with --apply each record's name removed. */
static void entry(cleanup *r, root *rt, const char *path, const struct stat *walked, int kind)
{
	char *real = NULL;
	if (strcmp(path, rt->abs) == 0) {
		/* A ROOT may be a link to the folder meant: the folder's own
		 * attributes, not the link's. */
		real = realpath(path, NULL);
		if (real != NULL)
			path = real;
	}
	char buf[128];
	struct stat now;
	strvec all = {0};
	VEC(const char *) ours = {0};
	qerr err = {0};
	if (r->fsys.lstat(r->fsys.ctx, path, &now, NULL) != 0 || now.st_dev != walked->st_dev ||
	    now.st_ino != walked->st_ino || (now.st_mode & S_IFMT) != (walked->st_mode & S_IFMT)) {
		errlog_log(r->errs, "changed", path, "it changed since the walk found it; skipped");
		goto out;
	}
	if (xattr_list(path, &all, &err) != 0) {
		if (!xattr_not_supported(&err)) {
			char *msg = xasprintf("its attribute names couldn't be listed: %s", why(&err, buf));
			errlog_log(r->errs, "list", path, msg);
			free(msg);
		}
		goto out;
	}
	for (size_t i = 0; i < all.n; i++)
		if (str_has_prefix(all.v[i], CLEANUP_PREFIX))
			vec_push(&ours, all.v[i]);
	if (ours.n == 0)
		goto out;
	atomic_fetch_add(&rt->with_records, 1);
	switch (kind) {
	case KIND_FILE:
		atomic_fetch_add(&rt->files, 1);
		break;
	case KIND_DIR:
		atomic_fetch_add(&rt->dirs, 1);
		break;
	case KIND_LINK:
		atomic_fetch_add(&rt->links, 1);
		break;
	}
	size_t done = 0;
	for (size_t i = 0; i < ours.n; i++) {
		const char *n = ours.v[i];
		if (r->opt.apply) {
			qerr_clear(&err);
			if (xattr_remove(path, n, &err) != 0) {
				atomic_fetch_add(&r->failed_att, 1);
				char *msg = xasprintf("%s couldn't be removed: %s", n, why(&err, buf));
				errlog_log(r->errs, "remove", path, msg);
				free(msg);
				continue;
			}
		}
		done++;
		atomic_fetch_add(&r->attrs, 1);
		atomic_fetch_add(&r->by_name[name_index(n)], 1);
	}
	if (done > 0)
		atomic_fetch_add(&r->entries_touched, 1);
	if (done < ours.n)
		atomic_fetch_add(&r->failed_entries, 1);
out:
	vec_free(&ours);
	strvec_free(&all);
	free(real);
}

/* walk_state is one ROOT's walk. */
typedef struct {
	cleanup *r;
	root *rt;
	VEC(uint64_t) stack; /* the devices of the folders on the way down */
	u64map *seen;        /* hard-linked files, once per inode, across every ROOT */
} walk_state;

static bool visit(void *arg, const char *path, const struct stat *fi, const qerr *err)
{
	walk_state *w = arg;
	cleanup *r = w->r;
	root *rt = w->rt;
	if (atomic_load(&r->stopped)) {
		stop_cancel(&r->stop);
		return false;
	}
	if (r->opt.panic && atomic_load(&r->walked) > 2)
		qc_fatal("a test hook's panic");
	char buf[128];
	if (err != NULL) {
		char *msg;
		if (fi != NULL && S_ISDIR(fi->st_mode)) {
			msg = xasprintf("the folder can't be read: %s", why(err, buf));
			errlog_log(r->errs, "list", path, msg);
		} else {
			msg = xasprintf("can't be looked at: %s", why(err, buf));
			errlog_log(r->errs, "stat", path, msg);
		}
		free(msg);
		return false;
	}
	uint64_t dev = (uint64_t)fi->st_dev, ino = (uint64_t)fi->st_ino, nlink = (uint64_t)fi->st_nlink;
	const char *rest = str_has_prefix(path, rt->abs) ? path + strlen(rt->abs) : path;
	size_t depth = 0;
	for (const char *c = rest; *c; c++)
		depth += *c == '/';
	if (depth < w->stack.n)
		w->stack.n = depth;
	bool dir = S_ISDIR(fi->st_mode);
	if (dir && depth > 0 && w->stack.n > 0 && dev != w->stack.v[w->stack.n - 1]) {
		if (!r->opt.cross_mounts) {
			atomic_fetch_add(&r->not_entered, 1);
			return false;
		}
		scan_volume v;
		if (r->fsys.statfs(r->fsys.ctx, path, &v, NULL) != 0 || v.read_only) {
			atomic_fetch_add(&r->not_entered, 1);
			errlog_note(r->errs, "mount", path, "not entered: its volume is mounted read-only");
			return false;
		}
	}
	if (dir)
		vec_push(&w->stack, dev);
	int kind;
	if (dir) {
		kind = KIND_DIR;
	} else if (S_ISREG(fi->st_mode)) {
		kind = KIND_FILE;
		if (nlink > 1 && seen_before(w->seen, dev, ino))
			return false; /* once per inode */
	} else if (S_ISLNK(fi->st_mode)) {
		kind = KIND_LINK;
	} else {
		return false;
	}
	atomic_fetch_add(&rt->entries, 1);
	atomic_fetch_add(&r->walked, 1);
	pthread_mutex_lock(&r->current_mu);
	free(r->current);
	r->current = xstrdup(path);
	pthread_mutex_unlock(&r->current_mu);
	rate_meter_add(r->meter, 1, mono_ns());
	entry(r, rt, path, fi, kind);
	if (r->opt.after_entries > 0 && atomic_load(&r->walked) == r->opt.after_entries && r->opt.pause != NULL)
		r->opt.pause(r, r->opt.pause_ctx);
	return kind == KIND_DIR;
}

/* say puts one line of the report on the terminal. */
static void say(cleanup *r, const char *fmt, ...) QC_PRINTF(2, 3);
static void say(cleanup *r, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char *s = xvasprintf(fmt, ap);
	va_end(ap);
	sbuf b = {0};
	sb_add(&b, s);
	sb_addc(&b, '\n');
	r->opt.term(r->opt.term_ctx, b.s, b.n);
	sb_free(&b);
	free(s);
}

static char *plural(int64_t n, const char *one, const char *many)
{
	if (n == 1)
		return xasprintf("1 %s", one);
	return xasprintf("%s %s", ui_count(n).s, many);
}

/* report is the end, on the terminal only (7.8): the counts, each ROOT's
 * path once, quoted, and no other path or name. */
static void report(cleanup *r)
{
	if (r->opt.term == NULL)
		return;
	if (r->opt.apply)
		say(r, "remove-revfs-xattrs: removed %s user.qrux.revfs.* attributes from %s entries",
		    ui_count(atomic_load(&r->attrs)).s, ui_count(atomic_load(&r->entries_touched)).s);
	else
		say(r, "remove-revfs-xattrs: counted only, nothing removed (add --apply to remove)");
	for (size_t i = 0; i < r->roots.n; i++) {
		root *rt = r->roots.v[i];
		char *q = ui_shell_quote(rt->abs);
		say(r, "  root %d %s: %s entries walked; records on %s files, %s folders, %s links", rt->n, q,
		    ui_count(atomic_load(&rt->entries)).s, ui_count(atomic_load(&rt->files)).s,
		    ui_count(atomic_load(&rt->dirs)).s, ui_count(atomic_load(&rt->links)).s);
		free(q);
	}
	if (!r->opt.apply)
		say(r, "  would remove %s attributes from %s entries", ui_count(atomic_load(&r->attrs)).s,
		    ui_count(atomic_load(&r->entries_touched)).s);
	sbuf first = {0}, second = {0};
	for (int i = 0; i < NNAMES; i++) {
		sbuf *b = i < 5 ? &first : &second;
		sb_printf(b, "%s%s %s", b->n ? "  " : "", names[i], ui_count(atomic_load(&r->by_name[i])).s);
	}
	say(r, "  by name: %s", sb_str(&first));
	say(r, "           %s  other names %s", sb_str(&second), ui_count(atomic_load(&r->by_name[NNAMES])).s);
	sb_free(&first);
	sb_free(&second);
	int64_t n = atomic_load(&r->not_entered);
	if (n > 0)
		say(r, "  mount points not entered: %s", ui_count(n).s);
	char *q = ui_shell_quote(r->err_path);
	if (atomic_load(&r->failed_att) > 0) {
		char *e = plural(atomic_load(&r->failed_entries), "entry", "entries");
		char *a = plural(atomic_load(&r->failed_att), "attribute", "attributes");
		say(r, "  failed: %s, %s kept (see %s)", e, a, q);
		free(e);
		free(a);
	} else if ((n = errlog_count(r->errs)) > 0) {
		char *e = plural(n, "error", "errors");
		say(r, "  %s: see %s", e, q);
		free(e);
	}
	free(q);
	if (atomic_load(&r->stopped))
		say(r, "  stopped (Ctrl-C) after the entry in hand; what was removed stays removed; rerun to finish");
}

int cleanup_do(cleanup *r)
{
	u64map seen;
	u64map_init(&seen);
	plan_dirfs seam = {.ctx = r, .lstat = seam_lstat, .open_dir = seam_open_dir};
	for (size_t i = 0; i < r->roots.n; i++) {
		if (atomic_load(&r->stopped))
			break;
		walk_state w = {.r = r, .rt = r->roots.v[i], .seen = &seen};
		plan_walkfs(&r->stop, &seam, w.rt->abs, &w.rt->info, visit, &w, NULL);
		vec_free(&w.stack);
	}
	seen_free(&seen);
	atomic_store(&r->finished, true);
	if (r->opt.before_report != NULL)
		r->opt.before_report(r->opt.before_report_ctx);
	errlog_close(r->errs);
	report(r);
	if (r->watch != NULL)
		status_watcher_close(r->watch);
	if (atomic_load(&r->stopped))
		return EXIT_STOPPED;
	if (errlog_count(r->errs) > 0)
		return EXIT_ERRORS;
	return EXIT_OK;
}

void cleanup_snapshot(cleanup *r, status_snapshot *s)
{
	int64_t now = mono_ns();
	s->now = now;
	s->start = r->start;
	status_set(&s->mode, "remove");
	status_set(&s->unit, "entries");
	s->scanning = !atomic_load(&r->finished);
	s->files_done = atomic_load(&r->walked);
	s->done = atomic_load(&r->finished);
	s->canceled = atomic_load(&r->stopped);
	if (s->done)
		s->files_total = s->files_done;
	s->rate_ok = rate_meter_rate(r->meter, now, &s->rate);
	s->rate_settled = rate_meter_settled(r->meter);
	rate_meter_average(r->meter, now, &s->avg);
	s->peak = QC_MAX(s->rate, s->avg);
	s->idle = rate_meter_idle(r->meter, now);
	pthread_mutex_lock(&r->current_mu);
	if (r->current != NULL && !s->done) {
		status_active a = {0};
		status_set(&a.show, r->current);
		a.reading = true;
		vec_push(&s->active, a);
		s->reading = 1;
	}
	pthread_mutex_unlock(&r->current_mu);
	if (r->watch != NULL) {
		status_watcher_poll(r->watch, now, false);
		status_device_view v = status_watcher_view(r->watch);
		vec_push(&s->devices, v);
	}
	int64_t files = 0, dirs = 0, links = 0;
	for (size_t i = 0; i < r->roots.n; i++) {
		files += atomic_load(&r->roots.v[i]->files);
		dirs += atomic_load(&r->roots.v[i]->dirs);
		links += atomic_load(&r->roots.v[i]->links);
	}
	const char *verb = r->opt.apply ? "removed" : "found (counting only; --apply removes)";
	char *l = xasprintf("records on %s files, %s folders, %s links; %s attributes %s", ui_count(files).s,
	                    ui_count(dirs).s, ui_count(links).s, ui_count(atomic_load(&r->attrs)).s, verb);
	strvec_push(&s->extra, l);
	free(l);
	int64_t n = atomic_load(&r->failed_att);
	if (n > 0) {
		l = xasprintf("%s attributes couldn't be removed", ui_count(n).s);
		strvec_push(&s->extra, l);
		free(l);
	}
	s->errors = errlog_count(r->errs);
	status_set(&s->error_file, errlog_path(r->errs));
	char *last = errlog_last(r->errs);
	status_set(&s->last_error, last);
	free(last);
}

void cleanup_free(cleanup *r)
{
	if (r == NULL)
		return;
	for (size_t i = 0; i < r->roots.n; i++) {
		free(r->roots.v[i]->arg);
		free(r->roots.v[i]->abs);
		free(r->roots.v[i]);
	}
	vec_free(&r->roots);
	strvec_free(&r->roots_typed);
	strvec_free(&r->args);
	free(r->errors);
	free(r->err_path);
	errlog_free(r->errs);
	rate_meter_free(r->meter);
	status_watcher_free(r->watch);
	free(r->current);
	pthread_mutex_destroy(&r->current_mu);
	stop_destroy(&r->stop);
	free(r);
}
