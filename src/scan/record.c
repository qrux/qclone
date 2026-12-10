/* record.c: SCAN_RECORD's own pieces (spec qclone-9.1 W2): reading a
 * file's record during the walk, writing it after a whole read that passed
 * the after-read check, and refusing read-only volumes. Every write a
 * scan ever makes to a scanned tree is the one xattr_fset call here. */
#include "scan/internal.h"

#include "ui/ui.h"
#include "xattr/xattr.h"

#include <unistd.h>

uint8_t *scan_os_get_xattr(void *ctx, const char *path, const char *name, size_t *n, qerr *err)
{
	(void)ctx;
	return xattr_get(path, name, n, err);
}

void scan_record_key(scan *s, const uint8_t key[32])
{
	if (s->rk == NULL)
		s->rk = xcalloc(1, sizeof *s->rk);
	hashrec_derive(key, s->rk);
}

bool scan_record_look(scan *s, scan_file *f, const char *path)
{
	size_t n = 0;
	qerr err = {0};
	uint8_t *v = s->fsys.get_xattr(s->fsys.ctx, path, HASHREC_ATTR, &n, &err);
	if (v == NULL) {
		if (xattr_is_missing(&err) || xattr_not_supported(&err)) {
			f->rec_old = REC_NONE; /* on a file system without attributes, the write says so */
			return false;
		}
		f->rec_old = REC_UNREADABLE;
		char buf[128];
		char *msg = xasprintf("its record couldn't be read (%s); the file is read and recorded again",
		                      scan_why(&err, buf));
		errlog_note(s->errs, "record", path, msg);
		free(msg);
		return false;
	}
	hashrec r;
	switch (hashrec_decode(s->rk, v, n, &r)) {
	case HASHREC_OK:
		if (hashrec_fresh(&r, f->m.size, f->m.mtime)) {
			f->rec_old = REC_FRESH;
			atomic_fetch_add(&s->c.rec_fresh, 1);
		} else {
			f->rec_old = REC_STALE;
		}
		break;
	case HASHREC_OTHER_KEY:
		f->rec_old = REC_OTHER_KEY;
		break;
	case HASHREC_BAD_TAG:
		f->rec_old = REC_DAMAGED;
		break;
	case HASHREC_MALFORMED:
		f->rec_old = REC_MALFORMED;
		break;
	}
	free(v);
	return f->rec_old == REC_FRESH;
}

static const char *old_word(uint8_t k)
{
	switch (k) {
	case REC_STALE:
		return "stale";
	case REC_OTHER_KEY:
		return "made under another key";
	case REC_DAMAGED:
		return "damaged";
	case REC_MALFORMED:
		return "malformed";
	case REC_UNREADABLE:
		return "unreadable";
	}
	return "";
}

void scan_record_kept(scan *s, scan_file *f)
{
	if (f->rec_old == REC_NONE || f->rec_old == REC_FRESH)
		return;
	char *p = scan_path_of(s, f->open);
	char *msg = xasprintf("no record written; the one it had (%s) is left as it was", old_word(f->rec_old));
	errlog_note(s->errs, "record", p, msg);
	free(msg);
	free(p);
}

/* write writes f's record through fd: hashed at hashed_at, with content tag
 * tag. A modification time at or after the hash time gets none (call 6). */
static void write_record(scan *s, scan_file *f, int fd, int64_t hashed_at, const uint8_t tag[HASHREC_TAG_LEN])
{
	if (f->m.mtime >= hashed_at) {
		atomic_fetch_add(&s->c.rec_future, 1);
		char *p = scan_path_of(s, f->open);
		errlog_log(s->errs, "record", p,
		           "its modification time is in the future (at or after the moment it was read), so a record "
		           "made now would never be fresh; no record written");
		free(p);
		scan_record_kept(s, f);
		return;
	}
	hashrec r = {.size = f->m.size, .mtime = f->m.mtime, .hashed = hashed_at};
	memcpy(r.content, tag, HASHREC_TAG_LEN);
	uint8_t v[HASHREC_LEN];
	hashrec_encode(s->rk, &r, v);
	qerr err = {0};
	if (fd < 0 || xattr_fset(fd, HASHREC_ATTR, v, sizeof v, &err) != 0) {
		atomic_fetch_add(&s->c.rec_write_failed, 1);
		char buf[128];
		char *msg = xasprintf("its record couldn't be written: %s",
		                      fd < 0 ? "the file isn't open" : scan_why(&err, buf));
		char *p = scan_path_of(s, f->open);
		errlog_log(s->errs, "record", p, msg);
		free(p);
		free(msg);
		scan_record_kept(s, f);
		return;
	}
	atomic_fetch_add(f->rec_old == REC_NONE ? &s->c.rec_new : &s->c.rec_replaced, 1);
}

void scan_record_write(scan *s, scan_reading *r)
{
	uint8_t tag[HASHREC_TAG_LEN];
	hashrec_stream_final(r->st->rec, tag);
	r->st->rec = NULL;
	write_record(s, r->f, r->fd, r->st->hashed_at, tag);
}

void scan_record_empty(scan *s, scan_file *f)
{
	int64_t hashed_at = wall_ns();
	qerr err = {0};
	bool changed = false;
	int fd = scan_open_read(s, f, &err, &changed);
	if (fd < 0) {
		scan_open_failed(s, f, &err, changed);
		return;
	}
	if (!scan_after_read(fd, f)) {
		close(fd);
		atomic_store(&f->state, ST_CHANGED);
		atomic_fetch_add(&s->c.changed, 1);
		char *p = scan_path_of(s, f->open);
		errlog_log(s->errs, "read", p, "changed while it was looked at; no record written");
		free(p);
		scan_record_kept(s, f);
		return;
	}
	uint8_t tag[HASHREC_TAG_LEN];
	hashrec_stream_final(hashrec_stream_new(s->rk), tag);
	write_record(s, f, fd, hashed_at, tag);
	close(fd);
	atomic_store(&f->state, ST_DONE);
	scan_applied(s);
}

static exit_refusal *root_named(scan *s, exit_refusal *x, int n)
{
	char what[32];
	snprintf(what, sizeof what, "root %d", n);
	char *q = ui_shell_quote(s->opt.roots[n - 1]);
	exit_refusal_name(x, what, q);
	free(q);
	return x;
}

exit_refusal *scan_record_volumes(scan *s)
{
	char buf[128];
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		qerr err = {0};
		if (s->fsys.statfs(s->fsys.ctx, r->arg, &r->vol, &err) != 0) {
			exit_refusal *x =
			    exit_new(EXIT_NOTDIR, "root %d's volume can't be looked at: %s", r->n, scan_why(&err, buf));
			return root_named(s, x, r->n);
		}
		r->fs_can_clone = r->vol.can_clone;
		r->atime = "not checked";
		if (r->vol.read_only) {
			exit_refusal *x = exit_new(EXIT_READONLY,
			                           "root %d is on a volume mounted read-only, so no record can be written there",
			                           r->n);
			return root_named(s, x, r->n);
		}
	}
	return NULL;
}
