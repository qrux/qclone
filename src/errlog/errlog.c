/* errlog.c: see errlog.h. */
#include "errlog/errlog.h"

#include <fcntl.h>
#include <unistd.h>

struct errlog {
	pthread_mutex_t mu;
	char *path;
	char *header;
	int fd; /* -1 until the file is created */
	int64_t count;
	char *last;
	qerr open_err;
	bool open_failed;
	bool closed;
	errlog_opener open; /* creates the file; NULL: copy mode's way */
	void *open_ctx;
	bool wrote; /* the file was created */
};

void errlog_header_line(errlog *l, const char *line)
{
	pthread_mutex_lock(&l->mu);
	if (l->fd < 0 && !l->wrote) {
		char *h = xasprintf("%s# %s\n", l->header, line);
		free(l->header);
		l->header = h;
	}
	pthread_mutex_unlock(&l->mu);
}

char *errlog_default_path(int64_t now)
{
	char stamp[20];
	fmt_stamp(stamp, now);
	return xasprintf("%s-qclone-errors.txt", stamp);
}

static errlog *new_log(const char *what, const char *path, char *const *args, size_t nargs,
                       int64_t started)
{
	errlog *l = xcalloc(1, sizeof *l);
	pthread_mutex_init(&l->mu, NULL);
	l->path = xstrdup(path);
	l->fd = -1;
	l->last = xstrdup("");
	char when[40];
	fmt_rfc3339(when, started);
	sbuf h = {0};
	sb_printf(&h, "# qclone %s\n# started %s\n# command: qclone ", what, when);
	for (size_t i = 0; i < nargs; i++) {
		if (i)
			sb_addc(&h, ' ');
		sb_add(&h, args[i]);
	}
	sb_addc(&h, '\n');
	l->header = sb_take(&h);
	return l;
}

errlog *errlog_new(const char *path, char *const *args, size_t nargs, int64_t started)
{
	return new_log("errors", path, args, nargs, started);
}

void errlog_free(errlog *l)
{
	if (l == NULL)
		return;
	if (l->fd >= 0)
		close(l->fd);
	pthread_mutex_destroy(&l->mu);
	free(l->path);
	free(l->header);
	free(l->last);
	free(l);
}

/* open_file creates the file and writes the header, once; the caller holds
 * l->mu. */
static void open_file(errlog *l)
{
	if (l->fd >= 0 || l->open_failed || l->closed)
		return;
	if (l->open != NULL) {
		l->fd = l->open(l->path, l->open_ctx, &l->open_err);
	} else {
		l->fd = open(l->path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
		if (l->fd < 0)
			qerr_sys(&l->open_err, errno, "open", l->path);
	}
	l->open_failed = l->fd < 0;
	l->wrote = !l->open_failed;
	if (!l->open_failed)
		write_all(l->fd, l->header, strlen(l->header));
}

/* write_line appends line, creating the file first; the caller holds l->mu. */
static void write_line(errlog *l, const char *line)
{
	open_file(l);
	if (l->fd >= 0)
		write_all(l->fd, line, strlen(line));
}

void errlog_log(errlog *l, const char *op, const char *path, const char *err)
{
	char now[40];
	pthread_mutex_lock(&l->mu);
	fmt_rfc3339(now, wall_ns());
	char *line = xasprintf("%s  %-6s %s: %s\n", now, op, path, err);
	l->count++;
	free(l->last);
	l->last = xasprintf("%s %s: %s", op, path, err);
	write_line(l, line);
	pthread_mutex_unlock(&l->mu);
	free(line);
}

void errlog_log_err(errlog *l, const char *op, const char *path, const qerr *e)
{
	errlog_log(l, op, path, e->msg);
}

void errlog_note(errlog *l, const char *op, const char *path, const char *msg)
{
	char now[40];
	pthread_mutex_lock(&l->mu);
	fmt_rfc3339(now, wall_ns());
	char *line = xasprintf("%s  %-6s %s: note: %s\n", now, op, path, msg);
	write_line(l, line);
	pthread_mutex_unlock(&l->mu);
	free(line);
}

void errlog_set_opener(errlog *l, errlog_opener open, void *ctx)
{
	pthread_mutex_lock(&l->mu);
	l->open = open;
	l->open_ctx = ctx;
	pthread_mutex_unlock(&l->mu);
}

int errlog_open_now(errlog *l, qerr *err)
{
	pthread_mutex_lock(&l->mu);
	open_file(l);
	int fd = l->fd;
	if (fd < 0 && err != NULL) {
		if (l->open_failed)
			*err = l->open_err;
		else /* closed before it was ever opened: Go returned a nil file and no error */
			qerr_clear(err);
	}
	pthread_mutex_unlock(&l->mu);
	return fd;
}

bool errlog_written(errlog *l)
{
	pthread_mutex_lock(&l->mu);
	bool w = l->fd >= 0 || (l->closed && l->wrote);
	pthread_mutex_unlock(&l->mu);
	return w;
}

int64_t errlog_count(errlog *l)
{
	pthread_mutex_lock(&l->mu);
	int64_t n = l->count;
	pthread_mutex_unlock(&l->mu);
	return n;
}

char *errlog_last(errlog *l)
{
	pthread_mutex_lock(&l->mu);
	char *s = xstrdup(l->last);
	pthread_mutex_unlock(&l->mu);
	return s;
}

const char *errlog_path(errlog *l) { return l->path; }

bool errlog_write_err(errlog *l, qerr *out)
{
	pthread_mutex_lock(&l->mu);
	bool failed = l->open_failed;
	if (failed && out != NULL)
		*out = l->open_err;
	pthread_mutex_unlock(&l->mu);
	return failed;
}

void errlog_close(errlog *l)
{
	pthread_mutex_lock(&l->mu);
	l->closed = true;
	if (l->fd >= 0) {
		char now[40];
		fmt_rfc3339(now, wall_ns());
		dprintf_all(l->fd, "# stopped %s, %lld errors\n", now, (long long)l->count);
		close(l->fd);
		l->fd = -1;
	}
	pthread_mutex_unlock(&l->mu);
}
