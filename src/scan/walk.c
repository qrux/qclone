/* walk.c: the walk (5.5): each ROOT depth first, through the FS seam, never
 * following a link; every regular file becomes a record, its names and
 * folders kept compactly; v6.2's records are counted by name. */
#include "scan/internal.h"

#include "plan/plan.h"
#include "sim/sim.h"

#include <unistd.h>

/* walkFrame is one folder on the walk's way down. */
typedef struct {
	char *path;
	int32_t dir;
	uint64_t dev;
} walk_frame;

typedef struct {
	uint64_t dev;
	bool can;
} clone_of;

typedef struct {
	scan *s;
	scan_root *r;
	scan_found_fn found;
	void *arg;
	VEC(walk_frame) stack;
	VEC(clone_of) clone; /* Go's cloneOf map: each device's file system can clone */
	uint64_t pos;
} walk_state;

/* scan_walk_group walks a disk group's ROOTs, one after another in argument
 * order, calling found for each new file, and after each ROOT's walk, done
 * (NULL: nothing), which reads that ROOT before the next is walked: ROOTs on
 * one disk are read one after another (5.6.1). */
static void walk_root(scan *s, scan_root *r, scan_found_fn found, void *arg);

void scan_walk_group(scan *s, scan_group *g, scan_found_fn found, scan_done_fn done, void *arg)
{
	for (size_t i = 0; i < g->roots.n; i++) {
		scan_root *r = g->roots.v[i];
		if (scan_ctx_done(s))
			break;
		walk_root(s, r, found, arg);
		if (i == g->roots.n - 1 && !scan_ctx_done(s)) {
			/* The last ROOT is walked: everything is found, though it may
			 * not all be read yet. */
			atomic_store(&g->walked, true);
			atomic_store(&g->walk_complete, true);
		}
		if (done != NULL && !scan_ctx_done(s))
			done(s, g, r, arg);
	}
	if (!scan_ctx_done(s))
		atomic_store(&g->walk_complete, true);
	atomic_store(&g->walked, true);
}

static int32_t add_dir(scan *s, int32_t parent, const char *name)
{
	pthread_mutex_lock(&s->paths_mu);
	scan_dir_rec d = {parent, xstrdup(name)};
	vec_push(&s->dirs, d);
	atomic_fetch_add(&s->names_bytes, (int64_t)strlen(name));
	int32_t i = (int32_t)(s->dirs.n - 1);
	pthread_mutex_unlock(&s->paths_mu);
	return i;
}

/* scan_path_of rebuilds path i. */
char *scan_path_of(scan *s, int32_t i)
{
	pthread_mutex_lock(&s->paths_mu);
	scan_path_rec p = s->paths.v[i];
	pthread_mutex_unlock(&s->paths_mu);
	return scan_dir_path(s, p.dir, p.name ? p.name : "");
}

char *scan_dir_path(scan *s, int32_t dir, const char *name)
{
	VEC(const char *) parts = {0};
	if (name[0] != 0)
		vec_push(&parts, name);
	pthread_mutex_lock(&s->paths_mu);
	for (int32_t d = dir; d >= 0; d = s->dirs.v[d].parent)
		vec_push(&parts, s->dirs.v[d].name);
	sbuf b = {0};
	for (size_t i = parts.n; i-- > 0;) {
		if (b.n > 0)
			sb_addc(&b, '/');
		sb_add(&b, parts.v[i]);
	}
	pthread_mutex_unlock(&s->paths_mu);
	vec_free(&parts);
	char *c = path_clean(sb_str(&b));
	if (b.n == 0) {
		free(c);
		c = xstrdup("");
	}
	sb_free(&b);
	return c;
}

/* ext_id is an extension's row; the caller holds paths_mu. */
static int32_t ext_id(scan *s, const char *e)
{
	uint8_t key[24] = {0};
	memcpy(key, e, strlen(e)); /* at most 12 bytes */
	void *v = kmap_get(&s->exts, key);
	if (v != NULL)
		return (int32_t)((intptr_t)v - 1);
	int32_t id = (int32_t)s->ext_names.n;
	kmap_put(&s->exts, key, (void *)(intptr_t)(id + 1));
	strvec_push(&s->ext_names, e);
	return id;
}

/* add_path records one name of f; full keeps its folder and name (the dup
 * log's, and the path a file is opened by). */
static int32_t add_path(scan *s, scan_file *f, int32_t dir, const char *name, bool full)
{
	char e[16];
	scan_ext_of(name, e);
	pthread_mutex_lock(&s->paths_mu);
	scan_path_rec p = {.file = f, .ext = ext_id(s, e), .dir = -1};
	if (full) {
		p.dir = dir;
		p.name = xstrdup(name);
		atomic_fetch_add(&s->names_bytes, (int64_t)strlen(name));
	}
	vec_push(&s->paths, p);
	int32_t i = (int32_t)(s->paths.n - 1);
	pthread_mutex_unlock(&s->paths_mu);
	return i;
}

/* has_record: names holds a v6.2 record's attribute. */
static bool has_record(const strvec *names)
{
	for (size_t i = 0; i < names->n; i++)
		if (str_has_prefix(names->v[i], SCAN_RECORD_PREFIX))
			return true;
	return false;
}

typedef enum { KIND_FILE, KIND_DIR, KIND_LINK } count_kind;

/* records counts an entry carrying a record, by kind and under its ROOT. */
static bool records(scan *s, scan_root *r, const char *path, count_kind kind, bool crossed)
{
	strvec names = {0};
	qerr err = {0};
	if (s->fsys.list_xattr(s->fsys.ctx, path, &names, &err) != 0) {
		strvec_free(&names);
		if (!scan_not_supported(&err)) {
			atomic_fetch_add(&s->c.xattr_notes, 1);
			char buf[128];
			char *msg = xasprintf("its attribute names couldn't be listed (%s); it isn't counted for records",
			                      scan_why(&err, buf));
			errlog_note(s->errs, "xattr", path, msg);
			free(msg);
		}
		return false;
	}
	bool has = has_record(&names);
	strvec_free(&names);
	if (!has)
		return false;
	switch (kind) {
	case KIND_FILE:
		atomic_fetch_add(&s->c.record_files, 1);
		atomic_fetch_add(&r->rec_files, 1);
		break;
	case KIND_DIR:
		atomic_fetch_add(&s->c.record_dirs, 1);
		atomic_fetch_add(&r->rec_dirs, 1);
		break;
	case KIND_LINK:
		atomic_fetch_add(&s->c.record_links, 1);
		atomic_fetch_add(&r->rec_links, 1);
		break;
	}
	atomic_fetch_add(&r->records, 1);
	if (crossed)
		atomic_store(&r->crossed, true);
	return true;
}

static bool clone_get(walk_state *w, uint64_t dev)
{
	for (size_t i = 0; i < w->clone.n; i++)
		if (w->clone.v[i].dev == dev)
			return w->clone.v[i].can;
	return false;
}

static void clone_set(walk_state *w, uint64_t dev, bool can)
{
	for (size_t i = 0; i < w->clone.n; i++)
		if (w->clone.v[i].dev == dev) {
			w->clone.v[i].can = can;
			return;
		}
	vec_push(&w->clone, ((clone_of){dev, can}));
}

/* enter_mount decides whether the walk enters a folder on another file
 * system (5.5.3): not without --cross-mounts; with it, only a volume
 * mounted noatime or read-only (or with --ignore-noatime) (5.3.3). */
static bool enter_mount(walk_state *w, const char *path, uint64_t dev)
{
	scan *s = w->s;
	if (!s->opt.cross_mounts) {
		atomic_fetch_add(&s->c.mounts_not_entered, 1);
		return false;
	}
	scan_volume v;
	if (s->opt.mode == SCAN_RECORD) { /* no noatime rule (call 8); records can't go on a read-only volume */
		if (s->fsys.statfs(s->fsys.ctx, path, &v, NULL) != 0 || v.read_only) {
			atomic_fetch_add(&s->c.mounts_not_entered, 1);
			errlog_note(s->errs, "mount", path, "not entered: its volume is mounted read-only, so no record could be written");
			return false;
		}
		clone_set(w, dev, v.can_clone);
		return true;
	}
	if (s->fsys.statfs(s->fsys.ctx, path, &v, NULL) != 0 || (!v.no_atime && !v.read_only && !s->opt.ignore_noatime)) {
		atomic_fetch_add(&s->c.mounts_no_atime, 1);
		errlog_note(s->errs, "mount", path,
		            "not entered: its volume isn't mounted noatime (or read-only), so reading it would change "
		            "access times");
		return false;
	}
	clone_set(w, dev, v.can_clone);
	return true;
}

/* min_path_of is f's first path in byte order so far. */
static char *min_path_of(scan *s, scan_file *f) { return scan_path_of(s, f->min); }

static bool visit(void *arg, const char *path, const struct stat *fi, const qerr *err)
{
	walk_state *w = arg;
	scan *s = w->s;
	scan_root *r = w->r;
	scan_group *g = r->group;
	char *parent = path_dir(path);
	while (w->stack.n > 0 && strcmp(w->stack.v[w->stack.n - 1].path, parent) != 0) {
		free(w->stack.v[w->stack.n - 1].path);
		w->stack.n--;
	}
	free(parent);
	char buf[128];
	if (err != NULL) {
		char *msg;
		if (fi != NULL && S_ISDIR(fi->st_mode)) {
			msg = xasprintf("the folder can't be read: %s", scan_why(err, buf));
			errlog_log(s->errs, "list", path, msg);
		} else {
			msg = xasprintf("can't be looked at: %s", scan_why(err, buf));
			errlog_log(s->errs, "stat", path, msg);
		}
		free(msg);
		return false;
	}
	scan_meta m = scan_meta_of(fi);
	bool top = w->stack.n == 0;
	uint64_t parent_dev = r->dev;
	int32_t dir = -1;
	if (!top) {
		parent_dev = w->stack.v[w->stack.n - 1].dev;
		dir = w->stack.v[w->stack.n - 1].dir;
	}
	bool crossed = m.dev != r->dev;
	mode_t mode = fi->st_mode;
	if (S_ISDIR(mode)) {
		if (!top && m.dev != parent_dev && !enter_mount(w, path, m.dev))
			return false;
		atomic_fetch_add(&s->c.dirs, 1);
		if (top) { /* the ROOT may be a link to the folder meant: the folder's names */
			char real[4096];
			records(s, r, realpath(path, real) != NULL ? real : path, KIND_DIR, crossed);
		} else {
			records(s, r, path, KIND_DIR, crossed);
		}
		int32_t idx;
		if (top) {
			idx = add_dir(s, -1, r->abs);
		} else {
			char *name = path_base(path);
			idx = add_dir(s, dir, name);
			free(name);
		}
		walk_frame fr = {xstrdup(path), idx, m.dev};
		vec_push(&w->stack, fr);
		return true;
	}
	if (S_ISLNK(mode)) {
		atomic_fetch_add(&s->c.links, 1);
		records(s, r, path, KIND_LINK, crossed);
		return false;
	}
	if (!S_ISREG(mode)) {
		if (S_ISFIFO(mode))
			atomic_fetch_add(&s->c.fifos, 1);
		else if (S_ISSOCK(mode))
			atomic_fetch_add(&s->c.sockets, 1);
		else if (S_ISCHR(mode) || S_ISBLK(mode))
			atomic_fetch_add(&s->c.devices, 1);
		else
			atomic_fetch_add(&s->c.others, 1);
		return false;
	}
	atomic_fetch_add(&s->c.regular_paths, 1);
	w->pos++;
	char *name = path_base(path);
	uint8_t ikey[24] = {0};
	memcpy(ikey, &m.dev, 8);
	memcpy(ikey + 8, &m.ino, 8);
	if (m.nlink > 1) {
		pthread_mutex_lock(&s->files_mu);
		scan_file *f = kmap_get(&s->by_inode, ikey);
		pthread_mutex_unlock(&s->files_mu);
		if (f != NULL) { /* another name of a file already found: it joins it */
			int32_t i = add_path(s, f, dir, name, s->duplog != NULL);
			f->npaths++;
			char *mp = min_path_of(s, f);
			if (strcmp(path, mp) < 0) {
				f->min = i;
				if (s->duplog == NULL) { /* the first path in byte order is kept, for the rows */
					pthread_mutex_lock(&s->paths_mu);
					s->paths.v[i].dir = dir;
					s->paths.v[i].name = xstrdup(name);
					pthread_mutex_unlock(&s->paths_mu);
				}
			}
			free(mp);
			free(name);
			return false;
		}
	}
	if (scan_dataless(m)) {
		atomic_fetch_add(&s->c.dataless, 1);
		records(s, r, path, KIND_FILE, crossed);
		free(name);
		return false; /* reading it would download it (5.2.7) */
	}
	scan_file *f = xcalloc(1, sizeof *f);
	f->key = (uint64_t)r->n << 48 | w->pos;
	f->root = r;
	f->group = g;
	f->m = m;
	f->clone = clone_get(w, m.dev);
	f->npaths = 1;
	f->rep_first = f->rep_last = -1;
	f->open = add_path(s, f, dir, name, true);
	f->min = f->open;
	free(name);
	f->record = records(s, r, path, KIND_FILE, crossed);
	f->hash_key = hash_str(path);
	f->id = ft_add(s->ft, f);
	if (m.nlink > 1) {
		pthread_mutex_lock(&s->files_mu);
		kmap_put(&s->by_inode, ikey, f);
		pthread_mutex_unlock(&s->files_mu);
	}
	atomic_fetch_add(&s->c.inodes, 1);
	atomic_fetch_add(&s->c.bytes_found, m.size);
	atomic_fetch_add(&g->files_found, 1);
	atomic_fetch_add(&g->bytes_found, m.size);
	if (s->opt.mode == SCAN_RECORD && scan_record_look(s, f, path)) {
		atomic_store(&f->state, ST_FRESH); /* D11: not read */
		scan_applied(s);
		scan_check_memory(s);
		return false;
	}
	if (g->hdd && m.size > 0 && s->opt.mode != SCAN_FILES_ONLY)
		scan_look_extents(s, f, path);
	w->found(s, f, w->arg);
	scan_check_memory(s);
	return false;
}

/* The FS as plan_walkfs takes it. */
static int seam_lstat(void *ctx, const char *path, struct stat *st, qerr *err)
{
	scan *s = ctx;
	return s->fsys.lstat(s->fsys.ctx, path, st, err);
}

static int seam_open_dir(void *ctx, const char *path, qerr *err)
{
	scan *s = ctx;
	return s->fsys.open_dir(s->fsys.ctx, path, err);
}

/* walk_root walks one ROOT (5.5). */
static void walk_root(scan *s, scan_root *r, scan_found_fn found, void *arg)
{
	struct stat info;
	qerr err = {0};
	if (s->fsys.stat(s->fsys.ctx, r->arg, &info, &err) != 0) {
		errlog_log(s->errs, "list", r->abs, err.msg);
		return;
	}
	walk_state w = {.s = s, .r = r, .found = found, .arg = arg};
	clone_set(&w, r->dev, r->vol.can_clone);
	plan_dirfs seam = {.ctx = s, .lstat = seam_lstat, .open_dir = seam_open_dir};
	plan_walkfs(&s->stop, &seam, r->abs, &info, visit, &w, NULL);
	for (size_t i = 0; i < w.stack.n; i++)
		free(w.stack.v[i].path);
	vec_free(&w.stack);
	vec_free(&w.clone);
}

/* scan_look_extents finds where f sits on a spinning disk, during the walk,
 * as copy mode does for a spinning source (5.5.6): opened as for reading,
 * and the extents asked of that descriptor. Metadata only. */
void scan_look_extents(scan *s, scan_file *f, const char *path)
{
	sim_mapper m;
	if (sim_drive_mapper(&f->group->drive, &m)) {
		m.extents(m.ctx, path, f->m.size, &f->extents);
	} else {
		int fd = s->fsys.open_file(s->fsys.ctx, path, SCAN_READ_FLAGS, NULL);
		if (fd < 0)
			return; /* it goes after the mapped files; reading it says what's wrong */
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && scan_same_file(scan_meta_of(&st), f->m))
			extent_of(fd, f->m.size, &f->extents, NULL);
		close(fd);
	}
	if (f->extents.n > 1)
		atomic_fetch_add(&f->group->fragmented, 1);
}
