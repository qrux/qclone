/* reader.c: the scan's side of a reader other than the dispatcher. See
 * reader.h. */
#include "scan/reader.h"

typedef struct {
	scan_reading r;
	scan *s;
} reader_reading;

static scan *scan_of(scan_reading *r) { return ((reader_reading *)r)->s; }

scan_reading *scan_reading_begin(scan *s, scan_file *f)
{
	reader_reading *rr = xcalloc(1, sizeof *rr);
	reading_init(&rr->r, s, f);
	rr->s = s;
	scan_active_add(s, &rr->r);
	return &rr->r;
}

int scan_reading_open(scan_reading *r, bool *changed, qerr *err)
{
	pthread_mutex_lock(&r->mu);
	if (r->fd < 0 && !r->open_failed) {
		r->fd = scan_open_read(scan_of(r), r->f, &r->open_err, &r->open_changed);
		r->open_failed = r->fd < 0;
	}
	int fd = r->fd;
	if (changed)
		*changed = r->open_changed;
	if (fd < 0 && err != NULL)
		*err = r->open_err;
	pthread_mutex_unlock(&r->mu);
	return fd;
}

ssize_t scan_reading_read_at(scan_reading *r, void *b, size_t n, int64_t off, qerr *err)
{
	pthread_mutex_lock(&r->mu);
	int fd = r->fd;
	pthread_mutex_unlock(&r->mu);
	return scan_read_at(scan_of(r), r->f, fd, b, n, off, err);
}

void scan_reading_count(scan_reading *r, int64_t n) { scan_counted(scan_of(r), r->f->group, r, n); }

void scan_reading_inflight(scan_reading *r, int delta)
{
	pthread_mutex_lock(&r->mu);
	r->inflight += delta;
	pthread_mutex_unlock(&r->mu);
}

bool scan_reading_feed(scan_reading *r, int64_t off, const uint8_t *b, size_t n)
{
	stream_deliver(r->st, off, b, n);
	pthread_mutex_lock(&r->st->mu);
	bool alive = !r->st->dead;
	pthread_mutex_unlock(&r->st->mu);
	return alive;
}

int64_t scan_reading_cursor(scan_reading *r) { return stream_cursor(r->st); }

void scan_reading_finish(scan_reading *r, scan_end how, const qerr *err)
{
	scan *s = scan_of(r);
	switch (how) {
	case SCAN_END_COMPLETE:
		scan_finish_read(s, r);
		break;
	case SCAN_END_UNREADABLE:
		stream_drop(r->st);
		atomic_store(&r->failed, true);
		scan_unreadable(s, r->f, err);
		break;
	case SCAN_END_CHANGED:
		stream_drop(r->st);
		if (err != NULL) {
			scan_open_failed(s, r->f, err, true);
		} else {
			atomic_store(&r->short_read, true);
			atomic_store(&r->f->state, ST_CHANGED);
			atomic_fetch_add(&s->c.changed, 1);
			char *p = scan_path_of(s, r->f->open);
			errlog_log(s->errs, "read", p, "changed while it was read (a read came up short); not counted");
			free(p);
			if (s->opt.mode == SCAN_RECORD)
				scan_record_kept(s, r->f);
		}
		break;
	case SCAN_END_GIVEN_UP:
		stream_drop(r->st);
		break;
	}
	scan_active_del(s, r);
	reading_destroy(r);
	free(r);
}

char *scan_file_path(scan *s, scan_file *f) { return scan_path_of(s, f->open); }
