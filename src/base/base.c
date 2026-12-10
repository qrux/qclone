/* base.c: see base.h. */
#include "base.h"

#include <limits.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

_Noreturn void qc_fatal(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("qclone: fatal: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	abort();
}

void *xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);
	if (p == NULL)
		qc_fatal("out of memory (%zu bytes)", n);
	return p;
}

void *xcalloc(size_t n, size_t size)
{
	void *p = calloc(n ? n : 1, size ? size : 1);
	if (p == NULL)
		qc_fatal("out of memory (%zu x %zu bytes)", n, size);
	return p;
}

void *xrealloc(void *p, size_t n)
{
	void *q = realloc(p, n ? n : 1);
	if (q == NULL)
		qc_fatal("out of memory (%zu bytes)", n);
	return q;
}

char *xstrdup(const char *s) { return xstrndup(s, strlen(s)); }

char *xstrndup(const char *s, size_t n)
{
	size_t len = strnlen(s, n);
	char *d = xmalloc(len + 1);
	memcpy(d, s, len);
	d[len] = 0;
	return d;
}

char *xvasprintf(const char *fmt, va_list ap)
{
	char *s = NULL;
	if (vasprintf(&s, fmt, ap) < 0 || s == NULL)
		qc_fatal("out of memory (format)");
	return s;
}

char *xasprintf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char *s = xvasprintf(fmt, ap);
	va_end(ap);
	return s;
}

/* --- strvec ------------------------------------------------------------ */

void strvec_push(strvec *v, const char *s) { vec_push(v, xstrdup(s)); }

void strvec_free(strvec *v)
{
	for (size_t i = 0; i < v->n; i++)
		free(v->v[i]);
	vec_free(v);
}

char *strvec_join(const strvec *v, const char *sep)
{
	sbuf b = {0};
	for (size_t i = 0; i < v->n; i++) {
		if (i)
			sb_add(&b, sep);
		sb_add(&b, v->v[i]);
	}
	return sb_take(&b);
}

/* --- sbuf -------------------------------------------------------------- */

static void sb_grow(sbuf *b, size_t extra)
{
	if (b->n + extra + 1 > b->cap) {
		size_t nc = b->cap ? b->cap * 2 : 64;
		while (nc < b->n + extra + 1)
			nc *= 2;
		b->s = xrealloc(b->s, nc);
		b->cap = nc;
	}
}

void sb_addn(sbuf *b, const char *s, size_t n)
{
	sb_grow(b, n);
	memcpy(b->s + b->n, s, n);
	b->n += n;
	b->s[b->n] = 0;
}

void sb_add(sbuf *b, const char *s) { sb_addn(b, s, strlen(s)); }

void sb_addc(sbuf *b, char c) { sb_addn(b, &c, 1); }

void sb_vprintf(sbuf *b, const char *fmt, va_list ap)
{
	va_list ap2;
	va_copy(ap2, ap);
	int n = vsnprintf(NULL, 0, fmt, ap2);
	va_end(ap2);
	if (n < 0)
		return;
	sb_grow(b, (size_t)n);
	vsnprintf(b->s + b->n, (size_t)n + 1, fmt, ap);
	b->n += (size_t)n;
}

void sb_printf(sbuf *b, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	sb_vprintf(b, fmt, ap);
	va_end(ap);
}

const char *sb_str(sbuf *b) { return b->s ? b->s : ""; }

char *sb_take(sbuf *b)
{
	char *s = b->s ? b->s : xstrdup("");
	b->s = NULL;
	b->n = b->cap = 0;
	return s;
}

void sb_reset(sbuf *b)
{
	b->n = 0;
	if (b->s)
		b->s[0] = 0;
}

void sb_free(sbuf *b)
{
	free(b->s);
	b->s = NULL;
	b->n = b->cap = 0;
}

bool str_has_prefix(const char *s, const char *prefix)
{
	return strncmp(s, prefix, strlen(prefix)) == 0;
}

bool str_has_suffix(const char *s, const char *suffix)
{
	size_t a = strlen(s), b = strlen(suffix);
	return a >= b && memcmp(s + a - b, suffix, b) == 0;
}

/* --- qerr -------------------------------------------------------------- */

int qerr_set(qerr *e, int code, const char *fmt, ...)
{
	if (e == NULL)
		return -1;
	va_list ap;
	va_start(ap, fmt);
	e->code = code;
	vsnprintf(e->msg, sizeof e->msg, fmt, ap);
	va_end(ap);
	return -1;
}

const char *errno_text(int code, char out[128])
{
	char buf[128];
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
	const char *s = strerror_r(code, buf, sizeof buf);
#else
	const char *s = strerror_r(code, buf, sizeof buf) == 0 ? buf : "";
#endif
	if (s[0] == 0 || str_has_prefix(s, "Unknown error")) {
		snprintf(out, 128, "errno %d", code);
		return out;
	}
	snprintf(out, 128, "%s", s);
	/* Go's mkerrors: lowercase the first letter unless the second is a capital */
	if (out[0] >= 'A' && out[0] <= 'Z' && out[1] >= 'a' && out[1] <= 'z')
		out[0] = (char)(out[0] + ('a' - 'A'));
	return out;
}

int qerr_sys(qerr *e, int code, const char *op, const char *path)
{
	char t[128];
	return qerr_set(e, code, "%s %s: %s", op, path, errno_text(code, t));
}

int qerr_wrap(qerr *e, const char *fmt, ...)
{
	if (e == NULL)
		return -1;
	char prefix[512], old[sizeof e->msg];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(prefix, sizeof prefix, fmt, ap);
	va_end(ap);
	memcpy(old, e->msg, sizeof old);
	snprintf(e->msg, sizeof e->msg, "%s: %s", prefix, old);
	return -1;
}

void qerr_clear(qerr *e)
{
	if (e) {
		e->code = 0;
		e->msg[0] = 0;
	}
}

/* --- time -------------------------------------------------------------- */

int64_t mono_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * NS_S + t.tv_nsec;
}

int64_t wall_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return (int64_t)t.tv_sec * NS_S + t.tv_nsec;
}

void sleep_ns(int64_t ns)
{
	if (ns <= 0)
		return;
	struct timespec t = {(time_t)(ns / NS_S), (long)(ns % NS_S)};
	while (nanosleep(&t, &t) != 0 && errno == EINTR) {
	}
}

void fmt_rfc3339(char out[40], int64_t wall)
{
	time_t s = (time_t)(wall / NS_S);
	struct tm tm;
	localtime_r(&s, &tm);
	char base[32];
	strftime(base, sizeof base, "%Y-%m-%dT%H:%M:%S", &tm);
	long off = tm.tm_gmtoff;
	if (off == 0) {
		snprintf(out, 40, "%sZ", base);
		return;
	}
	char sign = off < 0 ? '-' : '+';
	if (off < 0)
		off = -off;
	snprintf(out, 40, "%s%c%02ld:%02ld", base, sign, off / 3600, (off % 3600) / 60);
}

void fmt_stamp(char out[20], int64_t wall)
{
	time_t s = (time_t)(wall / NS_S);
	struct tm tm;
	localtime_r(&s, &tm);
	strftime(out, 20, "%Y%m%d-%H%M%S", &tm);
}

/* --- threads ----------------------------------------------------------- */

pthread_t thread_start(thread_fn fn, void *arg)
{
	pthread_t t;
	int rc = pthread_create(&t, NULL, fn, arg);
	if (rc != 0)
		qc_fatal("can't start a thread: %s", strerror(rc));
	return t;
}

int cond_wait_ns(pthread_cond_t *c, pthread_mutex_t *m, int64_t ns)
{
	if (ns <= 0)
		return ETIMEDOUT;
#if defined(__APPLE__)
	struct timespec rel = {(time_t)(ns / NS_S), (long)(ns % NS_S)};
	return pthread_cond_timedwait_relative_np(c, m, &rel);
#else
	/* Linux: cond variables made by this file use CLOCK_REALTIME by default;
	 * a wall clock step only lengthens or shortens one wait. */
	int64_t at = wall_ns() + ns;
	struct timespec abs = {(time_t)(at / NS_S), (long)(at % NS_S)};
	return pthread_cond_timedwait(c, m, &abs);
#endif
}

void thread_qos_user_initiated(void)
{
#if defined(__APPLE__)
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
}

void wg_init(waitgroup *w)
{
	pthread_mutex_init(&w->m, NULL);
	pthread_cond_init(&w->c, NULL);
	w->n = 0;
}

void wg_add(waitgroup *w, long d)
{
	pthread_mutex_lock(&w->m);
	w->n += d;
	if (w->n < 0)
		qc_fatal("negative wait group");
	if (w->n == 0)
		pthread_cond_broadcast(&w->c);
	pthread_mutex_unlock(&w->m);
}

void wg_done(waitgroup *w) { wg_add(w, -1); }

void wg_wait(waitgroup *w)
{
	pthread_mutex_lock(&w->m);
	while (w->n > 0)
		pthread_cond_wait(&w->c, &w->m);
	pthread_mutex_unlock(&w->m);
}

void wg_destroy(waitgroup *w)
{
	pthread_mutex_destroy(&w->m);
	pthread_cond_destroy(&w->c);
}

void stop_init(stoptok *s)
{
	atomic_init(&s->stopped, false);
	pthread_mutex_init(&s->m, NULL);
	pthread_cond_init(&s->c, NULL);
}

void stop_cancel(stoptok *s)
{
	pthread_mutex_lock(&s->m);
	atomic_store_explicit(&s->stopped, true, memory_order_release);
	pthread_cond_broadcast(&s->c);
	pthread_mutex_unlock(&s->m);
}

bool stop_sleep(stoptok *s, int64_t ns)
{
	int64_t until = mono_ns() + ns;
	pthread_mutex_lock(&s->m);
	while (!stop_done(s)) {
		int64_t left = until - mono_ns();
		if (left <= 0)
			break;
		cond_wait_ns(&s->c, &s->m, left);
	}
	bool done = stop_done(s);
	pthread_mutex_unlock(&s->m);
	return done;
}

void stop_destroy(stoptok *s)
{
	pthread_mutex_destroy(&s->m);
	pthread_cond_destroy(&s->c);
}

/* --- chan -------------------------------------------------------------- */

struct chan {
	pthread_mutex_t m;
	pthread_cond_t can_send, can_recv;
	void **buf;
	size_t cap, head, n;
	bool closed;
};

chan *chan_new(size_t cap)
{
	chan *c = xcalloc(1, sizeof *c);
	c->cap = cap ? cap : 1;
	c->buf = xcalloc(c->cap, sizeof(void *));
	pthread_mutex_init(&c->m, NULL);
	pthread_cond_init(&c->can_send, NULL);
	pthread_cond_init(&c->can_recv, NULL);
	return c;
}

static void put(chan *c, void *v)
{
	c->buf[(c->head + c->n) % c->cap] = v;
	c->n++;
	pthread_cond_signal(&c->can_recv);
}

static void *take(chan *c)
{
	void *v = c->buf[c->head];
	c->head = (c->head + 1) % c->cap;
	c->n--;
	pthread_cond_signal(&c->can_send);
	return v;
}

bool chan_send(chan *c, void *v)
{
	pthread_mutex_lock(&c->m);
	while (!c->closed && c->n == c->cap)
		pthread_cond_wait(&c->can_send, &c->m);
	bool ok = !c->closed;
	if (ok)
		put(c, v);
	pthread_mutex_unlock(&c->m);
	return ok;
}

bool chan_try_send(chan *c, void *v)
{
	pthread_mutex_lock(&c->m);
	bool ok = !c->closed && c->n < c->cap;
	if (ok)
		put(c, v);
	pthread_mutex_unlock(&c->m);
	return ok;
}

bool chan_recv(chan *c, void **v)
{
	pthread_mutex_lock(&c->m);
	while (c->n == 0 && !c->closed)
		pthread_cond_wait(&c->can_recv, &c->m);
	bool ok = c->n > 0;
	if (ok)
		*v = take(c);
	pthread_mutex_unlock(&c->m);
	return ok;
}

int chan_recv_ns(chan *c, void **v, int64_t ns)
{
	int64_t until = mono_ns() + ns;
	pthread_mutex_lock(&c->m);
	while (c->n == 0 && !c->closed) {
		int64_t left = until - mono_ns();
		if (left <= 0)
			break;
		cond_wait_ns(&c->can_recv, &c->m, left);
	}
	int r = c->n > 0 ? 1 : (c->closed ? -1 : 0);
	if (r == 1)
		*v = take(c);
	pthread_mutex_unlock(&c->m);
	return r;
}

bool chan_try_recv(chan *c, void **v)
{
	pthread_mutex_lock(&c->m);
	bool ok = c->n > 0;
	if (ok)
		*v = take(c);
	pthread_mutex_unlock(&c->m);
	return ok;
}

void chan_close(chan *c)
{
	pthread_mutex_lock(&c->m);
	c->closed = true;
	pthread_cond_broadcast(&c->can_send);
	pthread_cond_broadcast(&c->can_recv);
	pthread_mutex_unlock(&c->m);
}

size_t chan_len(chan *c)
{
	pthread_mutex_lock(&c->m);
	size_t n = c->n;
	pthread_mutex_unlock(&c->m);
	return n;
}

void chan_free(chan *c)
{
	if (c == NULL)
		return;
	pthread_mutex_destroy(&c->m);
	pthread_cond_destroy(&c->can_send);
	pthread_cond_destroy(&c->can_recv);
	free(c->buf);
	free(c);
}

/* --- u64map ------------------------------------------------------------ */

void u64map_init(u64map *m) { memset(m, 0, sizeof *m); }

static size_t slot(const u64map *m, uint64_t key, bool *found)
{
	size_t mask = m->cap - 1, i = (size_t)hash_u64(key) & mask, tomb = SIZE_MAX;
	for (;;) {
		if (m->used[i] == 0) {
			*found = false;
			return tomb != SIZE_MAX ? tomb : i;
		}
		if (m->used[i] == 2) {
			if (tomb == SIZE_MAX)
				tomb = i;
		} else if (m->keys[i] == key) {
			*found = true;
			return i;
		}
		i = (i + 1) & mask;
	}
}

static void rehash(u64map *m, size_t cap)
{
	u64map old = *m;
	m->cap = cap;
	m->n = 0;
	m->dead = 0;
	m->keys = xcalloc(cap, sizeof *m->keys);
	m->vals = xcalloc(cap, sizeof *m->vals);
	m->used = xcalloc(cap, 1);
	for (size_t i = 0; i < old.cap; i++)
		if (old.used[i] == 1)
			u64map_put(m, old.keys[i], old.vals[i]);
	free(old.keys);
	free(old.vals);
	free(old.used);
}

void *u64map_get(const u64map *m, uint64_t key, bool *found)
{
	bool f = false;
	void *v = NULL;
	if (m->cap) {
		size_t i = slot(m, key, &f);
		if (f)
			v = m->vals[i];
	}
	if (found)
		*found = f;
	return v;
}

void u64map_put(u64map *m, uint64_t key, void *val)
{
	/* Deleted slots count against the load too: with none left empty, a
	 * lookup of a missing key would never stop. Rebuild (doubling only when
	 * the live entries need it) before that. */
	if ((m->n + m->dead + 1) * 4 >= m->cap * 3)
		rehash(m, m->cap == 0 ? 16 : (m->n + 1) * 2 >= m->cap ? m->cap * 2 : m->cap);
	bool f;
	size_t i = slot(m, key, &f);
	if (!f) {
		if (m->used[i] == 2)
			m->dead--;
		m->keys[i] = key;
		m->used[i] = 1;
		m->n++;
	}
	m->vals[i] = val;
}

bool u64map_del(u64map *m, uint64_t key)
{
	if (!m->cap)
		return false;
	bool f;
	size_t i = slot(m, key, &f);
	if (f) {
		m->used[i] = 2;
		m->n--;
		m->dead++;
	}
	return f;
}

void u64map_free(u64map *m)
{
	free(m->keys);
	free(m->vals);
	free(m->used);
	memset(m, 0, sizeof *m);
}

uint64_t hash_bytes(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint64_t h = 0xcbf29ce484222325ULL;
	for (size_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 0x100000001b3ULL;
	}
	return h;
}

/* --- paths ------------------------------------------------------------- */

bool path_is_abs(const char *p) { return p[0] == '/'; }

/* Go's filepath.Clean (Unix). */
char *path_clean(const char *p)
{
	if (p[0] == 0)
		return xstrdup(".");
	bool rooted = p[0] == '/';
	size_t n = strlen(p);
	char *out = xmalloc(n + 2);
	size_t w = 0, r = 0, dotdot = 0;
	if (rooted) {
		out[w++] = '/';
		r = 1;
		dotdot = 1;
	}
	while (r < n) {
		if (p[r] == '/') {
			r++;
		} else if (p[r] == '.' && (r + 1 == n || p[r + 1] == '/')) {
			r++;
		} else if (p[r] == '.' && p[r + 1] == '.' && (r + 2 == n || p[r + 2] == '/')) {
			r += 2;
			if (w > dotdot) {
				w--;
				while (w > dotdot && out[w] != '/')
					w--;
			} else if (!rooted) {
				if (w > 0)
					out[w++] = '/';
				out[w++] = '.';
				out[w++] = '.';
				dotdot = w;
			}
		} else {
			if ((rooted && w != 1) || (!rooted && w != 0))
				out[w++] = '/';
			for (; r < n && p[r] != '/'; r++)
				out[w++] = p[r];
		}
	}
	if (w == 0)
		out[w++] = '.';
	out[w] = 0;
	return out;
}

char *path_join(const char *a, const char *b)
{
	if (a[0] == 0 && b[0] == 0)
		return xstrdup("");
	if (a[0] == 0)
		return path_clean(b);
	if (b[0] == 0)
		return path_clean(a);
	char *j = xasprintf("%s/%s", a, b);
	char *c = path_clean(j);
	free(j);
	return c;
}

char *path_base(const char *p)
{
	if (p[0] == 0)
		return xstrdup(".");
	size_t n = strlen(p);
	while (n > 0 && p[n - 1] == '/')
		n--;
	if (n == 0)
		return xstrdup("/");
	size_t s = n;
	while (s > 0 && p[s - 1] != '/')
		s--;
	return xstrndup(p + s, n - s);
}

char *path_dir(const char *p)
{
	size_t n = strlen(p), s = n;
	while (s > 0 && p[s - 1] != '/')
		s--;
	char *d = xstrndup(p, s);
	char *c = path_clean(d);
	free(d);
	return c;
}

char *path_abs(const char *p, qerr *err)
{
	if (path_is_abs(p))
		return path_clean(p);
	char cwd[4096];
	if (getcwd(cwd, sizeof cwd) == NULL) {
		qerr_sys(err, errno, "getwd", ".");
		return NULL;
	}
	return path_join(cwd, p);
}

/* --- I/O --------------------------------------------------------------- */

int write_all(int fd, const void *p, size_t n)
{
	const char *c = p;
	while (n > 0) {
		ssize_t w = write(fd, c, n);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		c += w;
		n -= (size_t)w;
	}
	return 0;
}

int dprintf_all(int fd, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char *s = xvasprintf(fmt, ap);
	va_end(ap);
	int r = write_all(fd, s, strlen(s));
	free(s);
	return r;
}

ssize_t pread_full(int fd, void *p, size_t n, off_t off)
{
	size_t got = 0;
	while (got < n) {
		ssize_t r = pread(fd, (char *)p + got, n - got, off + (off_t)got);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			break;
		got += (size_t)r;
	}
	return (ssize_t)got;
}

/* --- the open-files limit ------------------------------------------------ */

int fd_limit(void)
{
	struct rlimit lim;
	if (getrlimit(RLIMIT_NOFILE, &lim) != 0)
		return 256;
	if (lim.rlim_cur == RLIM_INFINITY || lim.rlim_cur > (rlim_t)INT_MAX)
		return INT_MAX;
	return (int)lim.rlim_cur;
}

int fd_limit_raise(void)
{
	struct rlimit lim;
	if (getrlimit(RLIMIT_NOFILE, &lim) != 0)
		return fd_limit();
	rlim_t want = lim.rlim_max;
#ifdef __APPLE__
	/* macOS refuses RLIM_INFINITY and anything above kern.maxfilesperproc. */
	int per = 0;
	size_t n = sizeof per;
	if (sysctlbyname("kern.maxfilesperproc", &per, &n, NULL, 0) == 0 && per > 0 && (rlim_t)per < want)
		want = (rlim_t)per;
	if (want == RLIM_INFINITY)
		want = (rlim_t)OPEN_MAX;
#endif
	if (want > lim.rlim_cur) {
		lim.rlim_cur = want;
		if (setrlimit(RLIMIT_NOFILE, &lim) != 0) {
		}
	}
	return fd_limit();
}
