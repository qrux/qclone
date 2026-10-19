/* rescue.c: resuming interrupted files and mapping unreadable regions.
 *
 * A file in progress has a hidden .part file beside its destination. Every two
 * seconds, and when a run stops, qclone records which byte ranges of the part
 * are written (after an fsync, so the record never claims more than the disk
 * has) in a .map file next to it: the same idea as ddrescue's mapfile. A rerun
 * with the same source (same size and modification time) copies only what the
 * map says is missing.
 *
 * A chunk that still can't be read after its retries is split in halves, and
 * the halves that fail are split again, down to 4 KiB sectors: the readable
 * pieces are kept, and the unreadable ranges are recorded. Without --rescue
 * such a file is not installed; its part and map stay for the next run, which
 * retries only those ranges. With --rescue the ranges are filled with zeros,
 * the file is installed, and a .bad marker beside it lists the ranges, so a
 * later run doesn't take the file as finished (its size and time match) but
 * re-reads just those ranges into a clone of it. */
#include "copier/internal.h"

#include <fcntl.h>
#include <unistd.h>

/* --- ranges ---------------------------------------------------------------- */

void cp_ranges_add(cp_ranges *r, int64_t off, int64_t n)
{
	if (n <= 0)
		return;
	cp_span s = {off, n};
	/* the first span that ends at or after s starts (sort.Search) */
	size_t lo = 0, hi = r->n;
	while (lo < hi) {
		size_t mid = lo + (hi - lo) / 2;
		if (cp_span_end(r->v[mid]) >= s.off)
			hi = mid;
		else
			lo = mid + 1;
	}
	size_t i = lo, j = i;
	while (j < r->n && r->v[j].off <= cp_span_end(s)) {
		if (r->v[j].off < s.off) {
			s.len += s.off - r->v[j].off;
			s.off = r->v[j].off;
		}
		if (cp_span_end(r->v[j]) > cp_span_end(s))
			s.len = cp_span_end(r->v[j]) - s.off;
		j++;
	}
	/* r[:i] + s + r[j:] */
	if (j == i) {
		vec_reserve(r, r->n + 1);
		memmove(&r->v[i + 1], &r->v[i], (r->n - i) * sizeof r->v[0]);
		r->n++;
	} else if (j > i + 1) {
		memmove(&r->v[i + 1], &r->v[j], (r->n - j) * sizeof r->v[0]);
		r->n -= j - i - 1;
	}
	r->v[i] = s;
}

int64_t cp_ranges_total(const cp_ranges *r)
{
	int64_t t = 0;
	for (size_t i = 0; i < r->n; i++)
		t += r->v[i].len;
	return t;
}

int64_t cp_ranges_last(const cp_ranges *r) { return r->n == 0 ? 0 : cp_span_end(r->v[r->n - 1]); }

cp_ranges cp_ranges_gaps(const cp_ranges *r, int64_t size)
{
	cp_ranges g = {0};
	int64_t at = 0;
	for (size_t i = 0; i < r->n; i++) {
		if (r->v[i].off > at)
			vec_push(&g, ((cp_span){at, r->v[i].off - at}));
		at = cp_span_end(r->v[i]);
	}
	if (at < size)
		vec_push(&g, ((cp_span){at, size - at}));
	return g;
}

cp_ranges cp_ranges_clone(const cp_ranges *r)
{
	cp_ranges c = {0};
	if (r->n) {
		vec_reserve(&c, r->n);
		memcpy(c.v, r->v, r->n * sizeof r->v[0]);
		c.n = r->n;
	}
	return c;
}

cp_ranges cp_ranges_minus(const cp_ranges *r, int64_t off, int64_t n)
{
	int64_t end = off + n;
	cp_ranges out = {0};
	for (size_t i = 0; i < r->n; i++) {
		cp_span s = r->v[i];
		if (cp_span_end(s) <= off || s.off >= end) {
			vec_push(&out, s);
			continue;
		}
		if (s.off < off)
			vec_push(&out, ((cp_span){s.off, off - s.off}));
		if (cp_span_end(s) > end)
			vec_push(&out, ((cp_span){end, cp_span_end(s) - end}));
	}
	return out;
}

bool cp_ranges_from_pairs(const cp_ranges *p, int64_t size, cp_ranges *out)
{
	cp_ranges r = {0};
	for (size_t i = 0; i < p->n; i++) {
		int64_t a = p->v[i].off, b = p->v[i].len;
		if (a < 0 || b <= 0 || a + b > size) {
			vec_free(&r);
			*out = (cp_ranges){0};
			return false;
		}
		cp_ranges_add(&r, a, b);
	}
	*out = r;
	return true;
}

char *cp_count(int64_t n, const char *word)
{
	if (n == 1)
		return xasprintf("1 %s", word);
	return xasprintf("%lld %ss", (long long)n, word);
}

char *cp_ranges_describe(const cp_ranges *r, int max)
{
	sbuf b = {0};
	for (size_t i = 0; i < r->n; i++) {
		if (i)
			sb_add(&b, ", ");
		if ((int)i == max) {
			sb_printf(&b, "and %lld more (all in the .map or .bad file)", (long long)(r->n - (size_t)max));
			break;
		}
		sb_printf(&b, "%lld bytes at %lld", (long long)r->v[i].len, (long long)r->v[i].off);
	}
	return sb_take(&b);
}

/* --- .map files ------------------------------------------------------------- */

void cp_map_file_free(cp_map_file *m)
{
	if (m == NULL)
		return;
	free(m->name);
	vec_free(&m->done);
	vec_free(&m->bad);
	vec_free(&m->skip);
	memset(m, 0, sizeof *m);
}

/* pairs reads a [][2]int64 the way Go's Unmarshal does: null is none; each
 * element an array whose first two values are integers (a shorter one leaves
 * zeros; more are ignored). */
static bool pairs(const cp_json *j, cp_ranges *out)
{
	if (j == NULL || j->t == CP_JNULL)
		return true;
	if (j->t != CP_JARR)
		return false;
	for (size_t i = 0; i < j->n; i++) {
		const cp_json *x = &j->items[i];
		int64_t a[2] = {0, 0};
		if (x->t == CP_JARR) {
			for (size_t k = 0; k < x->n && k < 2; k++)
				if (!cp_json_int(&x->items[k], &a[k]))
					return false;
		} else if (x->t != CP_JNULL) {
			return false;
		}
		vec_push(out, ((cp_span){a[0], a[1]}));
	}
	return true;
}

int cp_load_map(const char *path, cp_map_file *m, qerr *err)
{
	memset(m, 0, sizeof *m);
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return qerr_sys(err, errno, "open", path);
	sbuf b = {0};
	char buf[16384];
	for (;;) {
		ssize_t k = read(fd, buf, sizeof buf);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			int code = errno;
			close(fd);
			sb_free(&b);
			return qerr_sys(err, code, "read", path);
		}
		if (k == 0)
			break;
		sb_addn(&b, buf, (size_t)k);
	}
	close(fd);
	cp_json *j = cp_json_parse(sb_str(&b), b.n);
	sb_free(&b);
	if (j == NULL)
		return qerr_set(err, 0, "invalid JSON in %s", path);
	bool ok = true;
	if (j->t == CP_JOBJ) {
		const cp_json *name = cp_json_field(j, "name");
		ok = cp_json_int(cp_json_field(j, "v"), &m->v) && cp_json_int(cp_json_field(j, "size"), &m->size) &&
		     cp_json_int(cp_json_field(j, "mtime_ns"), &m->mtime) && pairs(cp_json_field(j, "done"), &m->done) &&
		     pairs(cp_json_field(j, "bad"), &m->bad) && pairs(cp_json_field(j, "skip"), &m->skip);
		if (name && name->t == CP_JSTR) {
			m->name_len = name->slen; /* a NUL in it is kept: it can't match a real name */
			m->name = xmalloc(name->slen + 1);
			memcpy(m->name, name->s, name->slen);
			m->name[name->slen] = 0;
		} else if (name && name->t != CP_JNULL) {
			ok = false;
		}
	} else if (j->t != CP_JNULL) {
		ok = false;
	}
	cp_json_free(j);
	if (!ok) {
		cp_map_file_free(m);
		return qerr_set(err, 0, "json: cannot unmarshal into a map record (%s)", path);
	}
	if (m->name == NULL)
		m->name = xstrdup("");
	if (m->v != 1) {
		int64_t v = m->v;
		cp_map_file_free(m);
		return qerr_set(err, 0, "unknown map version %lld", (long long)v);
	}
	return 0;
}

static void put_pairs(sbuf *b, const cp_ranges *r)
{
	sb_addc(b, '[');
	for (size_t i = 0; i < r->n; i++)
		sb_printf(b, "%s[%lld,%lld]", i ? "," : "", (long long)r->v[i].off, (long long)r->v[i].len);
	sb_addc(b, ']');
}

int cp_save_map(const char *path, const cp_map_file *m, qerr *err)
{
	/* As Go's json.Marshal of mapFile writes it, with a newline. */
	sbuf b = {0};
	sb_printf(&b, "{\"v\":%lld,\"name\":", (long long)m->v);
	cp_json_quote(&b, m->name ? m->name : "");
	sb_printf(&b, ",\"size\":%lld,\"mtime_ns\":%lld,\"done\":", (long long)m->size, (long long)m->mtime);
	put_pairs(&b, &m->done);
	sb_add(&b, ",\"bad\":");
	put_pairs(&b, &m->bad);
	if (m->skip.n > 0) {
		sb_add(&b, ",\"skip\":");
		put_pairs(&b, &m->skip);
	}
	sb_add(&b, "}\n");
	char *tmp = xasprintf("%s.tmp", path);
	int rc = 0;
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	if (fd < 0) {
		rc = qerr_sys(err, errno, "open", tmp);
	} else {
		if (write_all(fd, b.s, b.n) != 0)
			rc = qerr_sys(err, errno, "write", tmp);
		if (rc == 0 && fsync(fd) != 0) {
			char t[128];
			rc = qerr_set(err, errno, "%s", cp_errno_text(errno, t));
		}
		if (close(fd) != 0 && rc == 0)
			rc = qerr_sys(err, errno, "close", tmp);
		if (rc == 0 && rename(tmp, path) != 0) {
			int code = errno;
			char t[128];
			rc = qerr_set(err, code, "rename %s %s: %s", tmp, path, cp_errno_text(code, t));
		}
		if (rc != 0)
			unlink(tmp);
	}
	free(tmp);
	sb_free(&b);
	return rc;
}

/* matches says whether a record was made for this source. */
static bool map_matches(const cp_map_file *m, const cp_file *f)
{
	char *name = path_base(f->dst);
	bool ok = m->name_len == strlen(name) && memcmp(m->name, name, m->name_len) == 0 && m->size == f->size &&
	          m->mtime == f->mtime;
	free(name);
	return ok;
}

char *cp_part_path(const char *base) { return xasprintf("%s.part", base); }
char *cp_map_path(const char *base) { return xasprintf("%s.map", base); }
char *cp_marker_path(const char *base) { return xasprintf("%s.bad", base); }

/* --- progress ----------------------------------------------------------------- */

/* cp_add_done and cp_add_bad record progress; the counts shown live are kept
 * in step. */
void cp_add_done(copier *e, cp_file *f, int64_t off, int64_t n)
{
	(void)e;
	pthread_mutex_lock(&f->range_mu);
	cp_ranges_add(&f->done_set, off, n);
	f->dirty = true;
	pthread_mutex_unlock(&f->range_mu);
}

void cp_add_bad(copier *e, cp_file *f, int64_t off, int64_t n)
{
	pthread_mutex_lock(&f->range_mu);
	size_t before = f->bad_set.n;
	int64_t before_bytes = cp_ranges_total(&f->bad_set);
	cp_ranges_add(&f->bad_set, off, n);
	f->dirty = true;
	size_t after = f->bad_set.n;
	int64_t after_bytes = cp_ranges_total(&f->bad_set);
	pthread_mutex_unlock(&f->range_mu);
	if (before == 0)
		atomic_fetch_add(&e->bad_files, 1);
	if (e->ordered != NULL && !atomic_load(&e->direct))
		cp_ordered_hole(e->ordered, f, off, n);
	atomic_fetch_add(&e->bad_ranges, (int64_t)after - (int64_t)before);
	atomic_fetch_add(&e->bad_bytes, after_bytes - before_bytes);
}

/* --- salvage ------------------------------------------------------------------- */

typedef struct {
	copier *e;
	cp_file *f;
	stoptok *stop;
	uint8_t *b;
	int64_t base;
	int budget;
	int64_t good;
} salvager;

static void split(salvager *s, int64_t o, int64_t l)
{
	copier *e = s->e;
	cp_file *f = s->f;
	if (atomic_load(&f->failed))
		return;
	if (cp_stopped(e)) {
		atomic_store(&f->canceled, true);
		return;
	}
	if (l <= CP_SECTOR || s->budget <= 0) {
		cp_add_bad(e, f, o, l);
		return;
	}
	int64_t half = (l / 2) & ~(int64_t)(CP_SECTOR - 1);
	if (half == 0)
		half = CP_SECTOR;
	cp_span parts[2] = {{o, half}, {o + half, l - half}};
	for (int k = 0; k < 2; k++) {
		cp_span p = parts[k];
		if (p.len <= 0 || atomic_load(&f->failed) || atomic_load(&f->canceled))
			continue;
		uint8_t *piece = s->b + (p.off - s->base);
		int ek;
		int64_t got = cp_read_at(e, f, piece, p.len, p.off, &ek, NULL);
		atomic_fetch_add(&e->read_bytes, got);
		if (got == p.len) {
			if (cp_store(e, f, p.off, piece, p.len) != 0)
				return;
			s->good += p.len;
		} else if (ek != 2) {
			char op[64], why[128];
			snprintf(op, sizeof op, "read at byte %lld", (long long)p.off);
			snprintf(why, sizeof why, "file shrank while being copied (was %lld bytes)", (long long)f->size);
			cp_file_fail(f, op, why);
			return;
		} else {
			s->budget--;
			split(s, p.off, p.len);
		}
	}
}

int64_t cp_salvage(copier *e, cp_file *f, stoptok *stop, uint8_t *b, int64_t len, int64_t off)
{
	salvager s = {e, f, stop, b, off, CP_SALVAGE_BUDGET, 0};
	split(&s, off, len);
	return s.good;
}

/* --- resuming -------------------------------------------------------------------- */

/* cp_prepare runs in the dispatcher before a file's chunks are cut: it claims
 * the part's name and, when an earlier run left usable progress, starts from
 * it. */
void cp_prepare(copier *e, cp_file *f)
{
	cp_claim_tmp(e, f->dst, &f->tmp, &f->base);
	if (f->base == NULL)
		return; /* a second file with this name in flight: no resuming for it */
	char *part = cp_part_path(f->base), *mp = cp_map_path(f->base);
	if (f->patch.n > 0) {
		/* Installed earlier with zeros in unreadable ranges: work on a clone of
		 * it (instant on APFS) and read only those ranges again. */
		unlink(part);
		unlink(mp);
		if (cp_clone_file(f->dst, part, NULL) != 0) {
			unlink(part);
			cp_ranges_free(&f->patch);
			goto out; /* copy it whole instead */
		}
		cp_ranges_free(&f->done_set);
		f->done_set = cp_ranges_gaps(&f->patch, f->size);
		f->resuming = true;
	} else {
		cp_map_file m;
		qerr err = {0};
		if (cp_load_map(mp, &m, &err) != 0 || !map_matches(&m, f)) {
			bool loaded = err.msg[0] == 0;
			if (loaded || err.code != ENOENT)
				unlink(mp); /* a record for an older version of the source, or unreadable */
			if (loaded)
				cp_map_file_free(&m);
			goto out;
		}
		cp_ranges done;
		bool ok = cp_ranges_from_pairs(&m.done, f->size, &done);
		struct stat st;
		bool serr = lstat(part, &st) != 0;
		if (!ok || serr || !S_ISREG(st.st_mode) || st.st_size < cp_ranges_last(&done) || st.st_size > f->size) {
			unlink(mp);
			cp_ranges_free(&done);
			cp_map_file_free(&m);
			goto out;
		}
		cp_ranges_free(&f->done_set);
		f->done_set = done;
		f->resuming = true;
		cp_ranges skip;
		if (cp_ranges_from_pairs(&m.skip, f->size, &skip) && e->sw != NULL) {
			cp_ranges_free(&f->skip_set);
			f->skip_set = skip; /* a spinning source: these go to the gentle return */
		} else {
			cp_ranges_free(&skip);
		}
		cp_map_file_free(&m);
	}
	int64_t n = cp_ranges_total(&f->done_set);
	if (n > 0) {
		atomic_fetch_add(&f->done, n);
		dispatch_file_add_done(&f->dp, n);
		atomic_fetch_add(&e->bytes_done, n);
		atomic_fetch_add(&e->bytes_resumed, n);
	}
out:
	free(part);
	free(mp);
}

/* cp_load_marker returns the unreadable ranges recorded for a destination
 * file that was installed with zeros (--rescue), if the record is for this
 * source (empty otherwise). */
cp_ranges cp_load_marker(copier *e, cp_file *f)
{
	char *b = cp_tmp_base(e, f->dst);
	char *path = cp_marker_path(b);
	free(b);
	cp_ranges bad = {0};
	cp_map_file m;
	qerr err = {0};
	if (cp_load_map(path, &m, &err) != 0) {
		if (err.code != ENOENT)
			unlink(path);
		free(path);
		return bad;
	}
	bool ok = cp_ranges_from_pairs(&m.bad, f->size, &bad);
	if (!map_matches(&m, f) || !ok || bad.n == 0) {
		unlink(path); /* stale: the source changed since */
		cp_ranges_free(&bad);
	}
	cp_map_file_free(&m);
	free(path);
	return bad;
}

/* cp_save_progress records a part's progress, after making sure the disk has
 * it. */
int cp_save_progress(copier *e, cp_file *f, qerr *err)
{
	(void)e;
	cp_map_file m = {0};
	pthread_mutex_lock(&f->range_mu);
	m.v = 1;
	m.name = path_base(f->dst);
	m.size = f->size;
	m.mtime = f->mtime;
	m.done = cp_ranges_clone(&f->done_set);
	m.bad = cp_ranges_clone(&f->bad_set);
	m.skip = cp_ranges_clone(&f->skip_set);
	f->dirty = false;
	pthread_mutex_unlock(&f->range_mu);
	int rc = 0;
	if (fsync(f->df) != 0) {
		char t[128];
		rc = qerr_set(err, errno, "%s", cp_errno_text(errno, t));
	} else {
		char *mp = cp_map_path(f->base);
		rc = cp_save_map(mp, &m, err);
		free(mp);
		if (rc == 0)
			f->mapped = true;
	}
	cp_map_file_free(&m);
	return rc;
}

/* cp_flush_maps writes progress for files that have been going a while, so a
 * crash or a forced quit loses at most a couple of seconds of work. */
void cp_flush_maps(copier *e, int64_t now)
{
	if (e->ordered != NULL)
		return; /* the ordered writer saves maps at each batch's end */
	VEC(cp_file *) fs = {0};
	pthread_mutex_lock(&e->mu);
	for (size_t i = 0; i < e->active.cap; i++) {
		if (e->active.used[i] == 1) {
			cp_file *f = e->active.vals[i];
			cp_file_hold(f); /* C: it may be settled and retired while this looks at it */
			vec_push(&fs, f);
		}
	}
	pthread_mutex_unlock(&e->mu);
	for (size_t i = 0; i < fs.n; i++) {
		cp_file *f = fs.v[i];
		pthread_mutex_lock(&f->io_mu);
		pthread_mutex_lock(&f->range_mu);
		bool due = f->dirty && f->base != NULL && f->df >= 0 && !f->closed && now - f->started >= CP_FLUSH_EVERY &&
		           (f->flushed == 0 || now - f->flushed >= CP_FLUSH_EVERY);
		pthread_mutex_unlock(&f->range_mu);
		if (due && cp_save_progress(e, f, NULL) == 0)
			f->flushed = now;
		pthread_mutex_unlock(&f->io_mu);
		cp_file_unhold(f);
	}
	vec_free(&fs);
}

/* cp_zero_fill writes zeros over the unreadable ranges of a part (name is
 * its path, for the error). */
int cp_zero_fill(int df, const char *name, const cp_ranges *bad, qerr *err)
{
	enum { Z = 1 << 20 };
	uint8_t *zeros = xcalloc(1, Z);
	int rc = 0;
	for (size_t i = 0; i < bad->n && rc == 0; i++) {
		cp_span s = bad->v[i];
		for (int64_t o = s.off; o < cp_span_end(s);) {
			int64_t n = Z;
			if (cp_span_end(s) - o < n)
				n = cp_span_end(s) - o;
			ssize_t w = pwrite(df, zeros, (size_t)n, o);
			if (w < 0 && errno == EINTR)
				continue;
			if (w < 0) {
				rc = qerr_sys(err, errno, "write", name);
				break;
			}
			o += w;
		}
	}
	free(zeros);
	return rc;
}

/* cp_copy_plain copies src to dst byte for byte (when cloning isn't
 * possible). */
int cp_copy_plain(const char *src, const char *dst, qerr *err)
{
	int in = open(src, O_RDONLY | O_CLOEXEC);
	if (in < 0)
		return qerr_sys(err, errno, "open", src);
	int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	if (out < 0) {
		int code = errno;
		close(in);
		return qerr_sys(err, code, "open", dst);
	}
	int rc = 0;
	char *buf = xmalloc(1 << 20);
	for (;;) {
		ssize_t k = read(in, buf, 1 << 20);
		if (k < 0 && errno == EINTR)
			continue;
		if (k < 0) {
			rc = qerr_sys(err, errno, "read", src);
			break;
		}
		if (k == 0)
			break;
		if (write_all(out, buf, (size_t)k) != 0) {
			rc = qerr_sys(err, errno, "write", dst);
			break;
		}
	}
	free(buf);
	if (close(out) != 0 && rc == 0)
		rc = qerr_sys(err, errno, "close", dst);
	close(in);
	return rc;
}
