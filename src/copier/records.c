/* records.c: attributes (spec v6.2 5.10, 6.1, as amended by qclone-v7.3
 * section 6): extended attributes, --verify, the yellow tag, and the problem
 * state.
 *
 * Copy mode writes no hash record and reads none: v6.2's user.qrux.revfs.*
 * records are gone (7.3 section 6), and a file already at the destination is
 * skipped by size and modification time alone, as in v5. With --verify each
 * file's bytes are hashed with unkeyed BLAKE3 as they're written (in order,
 * holding a chunk that arrives ahead of its turn within a budget), the part
 * is read back past the cache and hashed again, and the two must match. The
 * hashes live in memory only.
 *
 * Source extended attributes are copied to the destination, all but the old
 * records' (CP_RECORD_PREFIX), so no copy made now carries one. Anything not
 * finished wears Finder's yellow tag: a directory from when it first has
 * something to copy in it until everything in it is done, and a file's part
 * from when it's created until it's installed whole.
 *
 * A disk enters the problem state, for the rest of the run, on: a read
 * error; its own error or retry counters moving; a read past the stall line;
 * skip-ahead firing; SMART pending sectors; or --rescue (the source). In it,
 * qclone writes nothing to that disk. A destination in the problem state
 * stops the run. */
#include "copier/internal.h"
#include "sysmem/sysmem.h"
#include "tag/tag.h"
#include "xattr/xattr.h"

#include <unistd.h>

/* A chunk held for the hash until its turn. */
typedef struct {
	uint8_t *b;
	int64_t n;
} cp_held;

static void fh_write(cp_file_hash *fh, const void *b, int64_t n)
{
	blake3_hasher_update(&fh->h, b, (size_t)n);
	fh->n += n;
}

/* --- the problem state ------------------------------------------------------- */

bool cp_problem_set(cp_problem *p, const char *why)
{
	bool f = false;
	if (atomic_compare_exchange_strong(&p->on, &f, true)) {
		atomic_store(&p->why, xstrdup(why));
		return true;
	}
	return false;
}

const char *cp_problem_reason(cp_problem *p)
{
	const char *s = atomic_load(&p->why);
	return s ? s : "";
}

/* cp_src_trouble puts the source in the problem state: nothing more is
 * written to it. */
void cp_src_trouble(copier *e, const char *why) { cp_problem_set(&e->src_problem, why); }

/* cp_dst_trouble puts the destination in the problem state, which stops the
 * run: qclone never writes to a disk that has a problem. */
void cp_dst_trouble(copier *e, const char *why)
{
	if (cp_problem_set(&e->dst_problem, why)) {
		cp_log_errf(e, "stop", e->plan->dst,
		            "the destination has a problem (%s); stopping: qclone doesn't write to a disk with a problem", why);
		if (atomic_load(&e->run_live))
			stop_cancel(&e->run);
	}
}

/* cp_disk_error: an error that says the disk itself failed, not the request. */
bool cp_disk_error(int code) { return code == EIO || code == ENXIO || code == ENODEV; }

/* --- extended attributes -------------------------------------------------------- */

/* cp_keep_xattr says which source attributes are copied: all but v6.2's hash
 * records (CP_RECORD_PREFIX); on Linux, only user. names (the others need
 * privileges, or are another system's, such as com.apple.). */
bool cp_keep_xattr(const char *name)
{
	if (str_has_prefix(name, CP_RECORD_PREFIX))
		return false;
#if defined(__linux__)
	return str_has_prefix(name, "user.");
#else
	return true;
#endif
}

static bool same_value(const char *path, const char *name, const uint8_t *v, size_t n)
{
	size_t hn;
	uint8_t *have = xattr_get(path, name, &hn, NULL);
	bool same = have != NULL && hn == n && (n == 0 || memcmp(have, v, n) == 0);
	free(have);
	return same;
}

/* cp_sync_xattrs copies src's attributes to dst, setting only those that
 * differ, so a rerun over an unchanged directory writes nothing. */
int cp_sync_xattrs(const char *src, const char *dst, qerr *err)
{
	strvec names = {0};
	qerr lerr = {0};
	if (xattr_list(src, &names, &lerr) != 0) {
		strvec_free(&names);
		if (xattr_not_supported(&lerr))
			return 0;
		if (err)
			*err = lerr;
		return -1;
	}
	bool failed = false;
	for (size_t i = 0; i < names.n; i++) {
		const char *n = names.v[i];
		if (!cp_keep_xattr(n))
			continue;
		size_t vn;
		uint8_t *v = xattr_get(src, n, &vn, NULL);
		if (v == NULL)
			continue;
		if (!same_value(dst, n, v, vn)) {
			qerr serr = {0};
			if (xattr_set(dst, n, v, vn, &serr) != 0 && !failed) {
				failed = true;
				if (err)
					*err = serr;
			}
		}
		free(v);
	}
	strvec_free(&names);
	return failed ? -1 : 0;
}

/* cp_own_yellow: the source item has a yellow tag of its own, which the copy
 * keeps. */
bool cp_own_yellow(const char *src)
{
	strvec tags = {0};
	bool y = tag_read(src, &tags, NULL) == 0 && tag_has_yellow(tags.v, tags.n);
	strvec_free(&tags);
	return y;
}

/* --- directories and the yellow tag ------------------------------------------------ */

static cp_dir_state *dir_for_locked(copier *e, const char *dst, const char *src)
{
	cp_dir_state *d = cp_strmap_get(&e->dir_by_dst, dst, NULL);
	if (d != NULL) {
		if (d->src == NULL && src != NULL && src[0])
			d->src = xstrdup(src);
		return d;
	}
	d = xcalloc(1, sizeof *d);
	d->dst = xstrdup(dst);
	d->src = src && src[0] ? xstrdup(src) : NULL;
	if (strcmp(dst, e->plan->dst) != 0) {
		char *parent = path_dir(dst);
		if (strcmp(parent, dst) != 0)
			d->parent = dir_for_locked(e, parent, NULL);
		free(parent);
	}
	cp_strmap_put(&e->dir_by_dst, dst, d);
	return d;
}

/* cp_dir_for returns the state of the destination directory dst, making it
 * if it's new (parent first). src is its source, when there is one ("" or
 * NULL when not). */
cp_dir_state *cp_dir_for(copier *e, const char *dst, const char *src)
{
	pthread_mutex_lock(&e->dir_mu);
	cp_dir_state *d = dir_for_locked(e, dst, src);
	pthread_mutex_unlock(&e->dir_mu);
	return d;
}

/* cp_pending_up: d has one more unfinished child. The first one tags it, and
 * makes it an unfinished child of its parent. */
void cp_pending_up(copier *e, cp_dir_state *d)
{
	if (d == NULL)
		return;
	VEC(cp_dir_state *) tag_now = {0};
	pthread_mutex_lock(&e->dir_mu);
	for (; d != NULL; d = d->parent) {
		d->pending++;
		if (d->pending > 1 || d->done)
			break;
		if (!d->tagged) {
			d->tagged = true;
			vec_push(&tag_now, d);
		}
	}
	pthread_mutex_unlock(&e->dir_mu);
	for (size_t i = 0; i < tag_now.n; i++) {
		cp_dir_state *t = tag_now.v[i];
		if (t->src != NULL)
			t->keep = cp_own_yellow(t->src);
		cp_tag_add(e, t->dst);
	}
	vec_free(&tag_now);
}

/* cp_pending_down: one of d's children finished. Once the walk is over, a
 * directory with nothing unfinished in it is done: its tag comes off, and it
 * counts as finished in its parent. */
void cp_pending_down(copier *e, cp_dir_state *d)
{
	if (d == NULL)
		return;
	VEC(cp_dir_state *) untag = {0};
	pthread_mutex_lock(&e->dir_mu);
	for (; d != NULL; d = d->parent) {
		d->pending--;
		if (d->pending > 0 || !e->walk_over || d->done)
			break;
		d->done = true;
		vec_push(&untag, d);
	}
	pthread_mutex_unlock(&e->dir_mu);
	for (size_t i = 0; i < untag.n; i++)
		cp_tag_remove(e, untag.v[i]->dst, untag.v[i]->keep);
	vec_free(&untag);
}

/* cp_walk_ended marks the walk over and finishes every directory already
 * empty of work, deepest first (parents follow through cp_pending_down). */
void cp_walk_ended(copier *e)
{
	VEC(cp_dir_state *) ready = {0};
	pthread_mutex_lock(&e->dir_mu);
	e->walk_over = true;
	for (size_t i = 0; i < e->dir_by_dst.cap; i++) {
		if (e->dir_by_dst.used[i] != 1)
			continue;
		cp_dir_state *d = e->dir_by_dst.vals[i];
		if (d->tagged && d->pending == 0 && !d->done)
			vec_push(&ready, d);
	}
	pthread_mutex_unlock(&e->dir_mu);
	for (size_t i = 0; i < ready.n; i++) {
		cp_dir_state *d = ready.v[i];
		/* cp_pending_down's own count: a done child takes one off its parent. */
		pthread_mutex_lock(&e->dir_mu);
		if (d->done || d->pending != 0) {
			pthread_mutex_unlock(&e->dir_mu);
			continue;
		}
		d->done = true;
		cp_dir_state *p = d->parent;
		pthread_mutex_unlock(&e->dir_mu);
		cp_tag_remove(e, d->dst, d->keep);
		if (p != NULL)
			cp_pending_down(e, p);
	}
	vec_free(&ready);
}

void cp_tag_add(copier *e, const char *path)
{
	if (!tag_enabled || atomic_load(&e->dst_problem.on))
		return;
	if (e->ordered != NULL && !atomic_load(&e->direct)) {
		cp_ordered_meta_later(e->ordered, CP_META_TAG_ADD, path, false);
		return;
	}
	tag_add(path, NULL);
}

void cp_tag_remove(copier *e, const char *path, bool keep)
{
	if (!tag_enabled || atomic_load(&e->dst_problem.on))
		return;
	if (e->ordered != NULL && !atomic_load(&e->direct)) {
		cp_ordered_meta_later(e->ordered, CP_META_TAG_REMOVE, path, keep);
		return;
	}
	tag_remove(path, keep, NULL);
}

/* --- --verify ------------------------------------------------------------------------ */

/* cp_start_hash readies f's --verify hash, unkeyed BLAKE3 of its bytes as
 * they're written. Without --verify nothing is hashed. What an earlier run
 * wrote can only be hashed by reading it back, so a resumed file isn't hashed
 * from the stream. */
void cp_start_hash(copier *e, cp_file *f)
{
	if (!e->opt.verify)
		return;
	cp_file_hash *fh = xcalloc(1, sizeof *fh);
	pthread_mutex_init(&fh->mu, NULL);
	blake3_hasher_init(&fh->h);
	cp_map_init(&fh->held);
	fh->lost = f->resuming;
	f->hash = fh;
}

void cp_file_hash_free(cp_file_hash *fh)
{
	if (fh == NULL)
		return;
	for (size_t i = 0; i < fh->held.cap; i++) {
		if (fh->held.used[i] == 1) {
			cp_held *h = fh->held.vals[i];
			free(h->b);
			free(h);
		}
	}
	cp_map_free(&fh->held);
	pthread_mutex_destroy(&fh->mu);
	free(fh);
}

/* cp_feed hashes a chunk just written at off, if it's next; one that's ahead
 * of its turn is held while the budget allows. */
void cp_feed(copier *e, cp_file *f, int64_t off, const void *b, int64_t n)
{
	cp_file_hash *fh = f->hash;
	if (fh == NULL || n == 0)
		return;
	pthread_mutex_lock(&fh->mu);
	if (fh->lost)
		goto out;
	int64_t at = fh->n;
	if (off == at) {
		fh_write(fh, b, n);
		for (;;) {
			bool ok;
			cp_held *next = cp_map_get(&fh->held, (uint64_t)fh->n, &ok);
			if (!ok)
				break;
			cp_map_del(&fh->held, (uint64_t)fh->n);
			atomic_fetch_sub(&e->held, next->n);
			fh_write(fh, next->b, next->n);
			free(next->b);
			free(next);
		}
	} else if (off > at) {
		if (atomic_fetch_add(&e->held, n) + n > CP_HOLD_BUDGET) {
			atomic_fetch_sub(&e->held, n);
			cp_drop_held(e, fh);
			goto out;
		}
		cp_held *h = xmalloc(sizeof *h);
		h->b = xmalloc((size_t)n);
		memcpy(h->b, b, (size_t)n);
		h->n = n;
		bool had;
		cp_held *old = cp_map_get(&fh->held, (uint64_t)off, &had);
		if (had) { /* Go's map assignment replaces it (its bytes stay counted) */
			free(old->b);
			free(old);
		}
		cp_map_put(&fh->held, (uint64_t)off, h);
	} else {
		cp_drop_held(e, fh); /* written twice: nothing to compare the read-back with */
	}
out:
	pthread_mutex_unlock(&fh->mu);
}

/* cp_drop_held gives up on hashing from the stream; the caller holds fh->mu. */
void cp_drop_held(copier *e, cp_file_hash *fh)
{
	fh->lost = true;
	for (size_t i = 0; i < fh->held.cap; i++) {
		if (fh->held.used[i] == 1) {
			cp_held *h = fh->held.vals[i];
			atomic_fetch_sub(&e->held, h->n);
			free(h->b);
			free(h);
		}
	}
	cp_map_free(&fh->held);
	cp_map_init(&fh->held);
}

/* hash_from hashes [from, to) of fd (name for the error): what reads, up to
 * the end of the file (Go's io.Copy from a SectionReader). */
static int hash_from(blake3_hasher *h, int fd, const char *name, int64_t from, int64_t to, qerr *err)
{
	if (from >= to)
		return 0;
	size_t cap = 1 << 20;
	uint8_t *buf = xmalloc(cap);
	int rc = 0;
	for (int64_t at = from; at < to;) {
		size_t want = (size_t)QC_MIN((int64_t)cap, to - at);
		ssize_t k = pread(fd, buf, want, at);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			rc = qerr_sys(err, errno, "read", name);
			break;
		}
		if (k == 0)
			break;
		blake3_hasher_update(h, buf, (size_t)k);
		at += k;
	}
	free(buf);
	return rc;
}

#define CP_ERR_VERIFY \
	"what was read back from the destination doesn't match what was written (--verify): not installed"

/* cp_verify_part is --verify for one finished part: it's read back past the
 * cache and hashed, and must match what was hashed from the stream. When the
 * stream couldn't be hashed in order (reads too far out of order for the
 * hold, or a resumed file), the part is still read back, with nothing to
 * compare it to. Both hashes live in memory only. */
int cp_verify_part(copier *e, cp_file *f, int df, qerr *err)
{
	cp_file_hash *fh = f->hash;
	if (fh == NULL)
		return 0;
	if (e->before_verify != NULL)
		e->before_verify(e->before_verify_ctx, f->show, df);
	pthread_mutex_lock(&fh->mu);
	bool streamed = !fh->lost && fh->n == f->size;
	uint8_t want[BLAKE3_OUT_LEN] = {0};
	if (streamed)
		blake3_hasher_finalize(&fh->h, want, sizeof want);
	cp_drop_held(e, fh);
	blake3_hasher h;
	blake3_hasher_init(&h);
	int rc = hash_from(&h, df, f->tmp, 0, f->size, err);
	if (rc == 0) {
		uint8_t got[BLAKE3_OUT_LEN];
		blake3_hasher_finalize(&h, got, sizeof got);
		if (streamed && memcmp(got, want, sizeof got) != 0)
			rc = qerr_set(err, 0, "%s", CP_ERR_VERIFY);
		else
			atomic_fetch_add(&e->verified, 1);
	}
	pthread_mutex_unlock(&fh->mu);
	return rc;
}

/* cp_finish_attrs does a finished part's attributes before it's installed:
 * the source's attributes, --verify, and the yellow tag (off, unless the file
 * has unreadable ranges filled with zeros, or its source was yellow). */
int cp_finish_attrs(copier *e, cp_file *f, int df, const cp_ranges *bad, qerr *err)
{
	qerr xerr = {0};
	if (cp_copy_xattrs(e, f, f->tmp, &xerr) != 0)
		cp_log_errf(e, "xattr", f->src, "extended attributes not all copied: %s", xerr.msg);
	if (bad->n > 0) {
		cp_tag_add(e, f->tmp); /* still not finished: zeros stand in for what couldn't be read */
		return 0;
	}
	if (cp_verify_part(e, f, df, err) != 0)
		return -1;
	cp_tag_remove(e, f->tmp, cp_src_yellow(e, f));
	return 0;
}

/* cp_after_install counts an installed file finished in its directory, when
 * it's whole (not installed with zeros by --rescue). */
void cp_after_install(copier *e, cp_file *f, bool whole)
{
	if (whole)
		cp_pending_down(e, f->dir);
}

/* cp_write_failed fails f's copy; a write the disk itself failed puts the
 * destination in the problem state, which stops the run. */
void cp_write_failed(copier *e, cp_file *f, const qerr *err)
{
	cp_file_fail(f, "write", err->msg);
	if (cp_disk_error(err->code)) {
		char *why = xasprintf("a write failed: %s", err->msg);
		cp_dst_trouble(e, why);
		free(why);
	}
}

/* cp_walk_sort is the walk's order: the layout's, for a destination that
 * takes files in order (a spinning one); otherwise --order's, as in v5. */
plan_sort cp_walk_sort(copier *e)
{
	if (e->ordered != NULL)
		return plan_layout_sort(e->opt.layout);
	if (e->opt.order == PLAN_ORDER_DIRENT)
		return PLAN_SORT_DIRENT;
	return PLAN_SORT_BYTES;
}

const char *cp_profile_name(bool hdd) { return hdd ? "hdd" : "ssd"; }

/* cp_set_profiles decides how each side is treated (spec v6.2 5.1): spinning
 * or solid state, from what each disk says (a source is spinning if any of
 * its disks is), unless --medium-src or --medium-dst says otherwise. A disk
 * that says nothing counts as solid state, as in v5. A spinning destination
 * gets the ordered writer and its reorder buffer. */
void cp_set_profiles(copier *e)
{
	bool src_said = false, dst_said = false;
	for (size_t i = 0; i < e->devs.n; i++) {
		cp_dev_watch *w = e->devs.v[i];
		bool rot = strcmp(w->view.info.medium, "Rotational") == 0;
		bool said = w->view.info.medium[0] != 0;
		if (strcmp(w->role, "dest") != 0) {
			e->src_hdd = e->src_hdd || rot;
			src_said = src_said || said;
		}
		if (strcmp(w->role, "source") != 0) {
			e->dst_hdd = e->dst_hdd || rot;
			dst_said = dst_said || said;
		}
	}
	e->src_how = src_said ? "from the disk" : "not known";
	e->dst_how = dst_said ? "from the disk" : "not known";
	if (e->opt.src_medium && e->opt.src_medium[0]) {
		e->src_hdd = strcmp(e->opt.src_medium, "hdd") == 0;
		e->src_how = "set";
	}
	if (e->opt.dst_medium && e->opt.dst_medium[0]) {
		e->dst_hdd = strcmp(e->opt.dst_medium, "hdd") == 0;
		e->dst_how = "set";
	}
	if (e->src_hdd) {
		e->sw = cp_sweeper_new();
		atomic_store(&e->sw->skip_size, CP_SKIP_START);
	}
	if (!e->dst_hdd)
		return;
	int64_t ram = e->opt.buffer;
	if (ram <= 0)
		ram = sysmem_default();
	if (ram <= 0)
		ram = 1LL << 30;
	cp_scratch *sc = NULL;
	if (e->opt.scratch && e->opt.scratch[0]) {
		qerr err = {0};
		if ((sc = cp_scratch_new(e->opt.scratch, &err)) == NULL)
			e->start_err = xasprintf("the scratch folder: %s", err.msg);
	}
	e->ordered = cp_ordered_new(e, ram, sc);
}

/* --- a spinning source's attributes, read in the walk ----------------------------- */

void cp_src_attrs_free(cp_src_attrs *a)
{
	if (a == NULL)
		return;
	strvec_free(&a->names);
	for (size_t i = 0; i < a->values.n; i++)
		free(a->values.v[i]);
	vec_free(&a->values);
	vec_free(&a->lens);
	free(a);
}

static bool own_yellow_in(const uint8_t *b, size_t n)
{
	strvec tags = {0};
	bool y = tag_decode(b, n, &tags, NULL) == 0 && tag_has_yellow(tags.v, tags.n);
	strvec_free(&tags);
	return y;
}

/* cp_cache_source_xattrs reads f's attributes now, while the walk is in the
 * catalog (a spinning source only). */
void cp_cache_source_xattrs(copier *e, cp_file *f)
{
	(void)e;
	strvec names = {0};
	if (xattr_list(f->src, &names, NULL) != 0) {
		strvec_free(&names);
		return;
	}
	cp_src_attrs *a = xcalloc(1, sizeof *a);
	size_t total = 0;
	for (size_t i = 0; i < names.n; i++) {
		const char *n = names.v[i];
		if (!cp_keep_xattr(n))
			continue;
		size_t vn;
		uint8_t *v = xattr_get(f->src, n, &vn, NULL);
		if (v == NULL)
			continue;
		if ((total += vn) > CP_CACHE_XATTRS) {
			free(v);
			cp_src_attrs_free(a);
			strvec_free(&names);
			return;
		}
		strvec_push(&a->names, n);
		vec_push(&a->values, v);
		vec_push(&a->lens, vn);
		if (strcmp(n, TAG_ATTR) == 0)
			a->yellow = own_yellow_in(v, vn);
	}
	strvec_free(&names);
	f->attrs = a;
}

/* cp_copy_xattrs gives dst f's source attributes: from the walk's copy when
 * there is one, else read now. */
int cp_copy_xattrs(copier *e, cp_file *f, const char *dst, qerr *err)
{
	(void)e;
	cp_src_attrs *a = f->attrs;
	if (a == NULL)
		return cp_sync_xattrs(f->src, dst, err);
	bool failed = false;
	for (size_t i = 0; i < a->names.n; i++) {
		if (same_value(dst, a->names.v[i], a->values.v[i], a->lens.v[i]))
			continue;
		qerr serr = {0};
		if (xattr_set(dst, a->names.v[i], a->values.v[i], a->lens.v[i], &serr) != 0 && !failed) {
			failed = true;
			if (err)
				*err = serr;
		}
	}
	return failed ? -1 : 0;
}

/* cp_src_yellow: f's source has a yellow tag of its own. */
bool cp_src_yellow(copier *e, cp_file *f)
{
	(void)e;
	if (f->attrs != NULL)
		return f->attrs->yellow;
	return cp_own_yellow(f->src);
}
