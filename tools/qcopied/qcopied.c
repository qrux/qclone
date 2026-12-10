/* qcopied: has a failing drive's contents been copied off?
 *
 * A fast, metadata-only check. It walks the backup folders (DEST...) once and
 * indexes every regular file and symlink by name, size and modification time.
 * Then it walks SOURCE once, listing each folder and matching each entry
 * against the index. No file's contents are ever read; each folder is listed
 * once (getattrlistbulk on macOS: names, types, sizes and times in bulk).
 *
 * Matching is by name and size anywhere under DEST, with a DEST mtime the same
 * as or newer than SOURCE's (older by at most --mtime-slop): the path plays no
 * part. It is a fast check, not a proof: a file with the same name, size and
 * mtime but different bytes counts as copied.
 *
 * Safe-marking follows qclone 9.1 (D3 to D6): a folder is safe once every
 * entry in it is found or safe, all the way down. An empty folder is safe.
 * Anything qclone can't vouch for (a missing file, a FIFO or other special
 * file, a folder it couldn't list, a listing that stalled) makes its folder
 * unsafe, and every folder above it. A stopped run still writes its reports,
 * marked partial; a folder it didn't finish isn't safe.
 *
 * A failing drive can stall a read for minutes. Each folder is listed by a
 * worker thread; a watchdog gives up on a listing that takes longer than
 * --timeout, marks that folder as stalled (unsafe), and starts a new worker in
 * its place. The stalled thread is left behind; if it ever returns, its
 * results are thrown away.
 *
 * Output: the logged stream (stdout) gets counts only, never a path. Progress
 * goes to /dev/tty. Paths go only to the report files in OUTDIR, which must
 * not be inside SOURCE or any DEST.
 */
#define _DARWIN_C_SOURCE 1
#define _GNU_SOURCE 1
#define _FILE_OFFSET_BITS 64

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/attr.h>
#include <sys/vnode.h>
#else
#include <dirent.h>
#endif

#define QCOPIED_VERSION "1"

enum {
	EXIT_COMPLETE = 0, /* the walk finished; the reports are whole */
	EXIT_USAGE = 2,
	EXIT_PARTIAL = 3, /* stopped (signal, or too many stalled reads); reports partial */
	EXIT_FATAL = 4,
};

/* ---------------------------------------------------------------- basics */

static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("qcopied: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(EXIT_FATAL);
}

static void *xmalloc(size_t n)
{
	void *p = malloc(n ? n : 1);
	if (p == NULL)
		die("out of memory");
	return p;
}

static void *xrealloc(void *p, size_t n)
{
	p = realloc(p, n ? n : 1);
	if (p == NULL)
		die("out of memory");
	return p;
}

static char *xstrdup(const char *s)
{
	size_t n = strlen(s) + 1;
	char *d = xmalloc(n);
	memcpy(d, s, n);
	return d;
}

static int64_t mono_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static char *join(const char *dir, const char *name)
{
	size_t a = strlen(dir), b = strlen(name);
	bool slash = a > 0 && dir[a - 1] != '/';
	char *p = xmalloc(a + slash + b + 1);
	memcpy(p, dir, a);
	if (slash)
		p[a] = '/';
	memcpy(p + a + slash, name, b + 1);
	return p;
}

/* hash64 is FNV-1a over the name and the size, finished with splitmix64's
 * mixer. Never 0: 0 marks an empty slot. */
static uint64_t hash64(const char *name, size_t len, uint64_t size)
{
	uint64_t h = 1469598103934665603ULL;
	for (size_t i = 0; i < len; i++) {
		h ^= (unsigned char)name[i];
		h *= 1099511628211ULL;
	}
	for (int i = 0; i < 8; i++) {
		h ^= (size >> (8 * i)) & 0xff;
		h *= 1099511628211ULL;
	}
	h ^= h >> 30;
	h *= 0xbf58476d1ce4e5b9ULL;
	h ^= h >> 27;
	h *= 0x94d049bb133111ebULL;
	h ^= h >> 31;
	return h ? h : 1;
}

/* ---------------------------------------------------------------- index */

/* The backup index: open addressing, one slot per DEST entry (duplicates
 * kept), keyed by hash64(name, size), holding the mtime in seconds. */
typedef struct {
	uint64_t h;
	int64_t mtime;
} slot;

static slot *idx;
static size_t idx_cap, idx_n;

static void idx_put_nogrow(uint64_t h, int64_t mtime)
{
	size_t m = idx_cap - 1, i = h & m;
	while (idx[i].h != 0)
		i = (i + 1) & m;
	idx[i].h = h;
	idx[i].mtime = mtime;
}

static void idx_put(uint64_t h, int64_t mtime)
{
	if ((idx_n + 1) * 10 > idx_cap * 7) {
		slot *old = idx;
		size_t oldcap = idx_cap;
		idx_cap = idx_cap ? idx_cap * 2 : 1 << 16;
		idx = calloc(idx_cap, sizeof *idx);
		if (idx == NULL)
			die("out of memory");
		for (size_t i = 0; i < oldcap; i++)
			if (old[i].h != 0)
				idx_put_nogrow(old[i].h, old[i].mtime);
		free(old);
	}
	idx_put_nogrow(h, mtime);
	idx_n++;
}

static bool opt_no_mtime;
static int64_t opt_slop = 2;

static bool idx_has(uint64_t h, int64_t mtime)
{
	if (idx_cap == 0)
		return false;
	size_t m = idx_cap - 1, i = h & m;
	for (; idx[i].h != 0; i = (i + 1) & m) {
		if (idx[i].h != h)
			continue;
		if (opt_no_mtime)
			return true;
		/* a copy may be newer than its original (Q: "so long as the DEST
		 * mtime is newer, that's ok"); older only by the slop */
		if (idx[i].mtime >= mtime - opt_slop)
			return true;
	}
	return false;
}

/* ---------------------------------------------------------------- listing */

enum { K_FILE, K_LINK, K_DIR, K_OTHER, K_ERROR };

typedef struct {
	char *name;
	int kind;
	uint64_t size;
	int64_t mtime; /* seconds */
	int err;       /* K_ERROR: the entry's own error */
} entry;

typedef struct {
	entry *v;
	size_t n, cap;
	char *names; /* all names, packed */
	size_t names_n, names_cap;
} listing;

static void listing_reset(listing *l)
{
	l->n = 0;
	l->names_n = 0;
}

static void listing_add(listing *l, const char *name, size_t len, int kind, uint64_t size, int64_t mtime, int err)
{
	if (l->n == l->cap) {
		l->cap = l->cap ? l->cap * 2 : 256;
		l->v = xrealloc(l->v, l->cap * sizeof *l->v);
	}
	if (l->names_n + len + 1 > l->names_cap) {
		while (l->names_n + len + 1 > l->names_cap)
			l->names_cap = l->names_cap ? l->names_cap * 2 : 16384;
		/* names are stored as offsets until the listing is done */
		l->names = xrealloc(l->names, l->names_cap);
	}
	memcpy(l->names + l->names_n, name, len);
	l->names[l->names_n + len] = '\0';
	entry *e = &l->v[l->n++];
	e->name = (char *)(uintptr_t)l->names_n;
	e->kind = kind;
	e->size = size;
	e->mtime = mtime;
	e->err = err;
	l->names_n += len + 1;
}

static void listing_fix_names(listing *l)
{
	for (size_t i = 0; i < l->n; i++)
		l->v[i].name = l->names + (uintptr_t)l->v[i].name;
}

/* A test hook: a folder with this name stalls its listing forever, so the
 * watchdog and Ctrl-C can be tested without a failing drive. */
static const char *test_stall_name;

static void maybe_stall(const char *path)
{
	if (test_stall_name == NULL)
		return;
	const char *base = strrchr(path, '/');
	base = base ? base + 1 : path;
	if (strcmp(base, test_stall_name) == 0)
		for (;;)
			pause();
}

#if defined(__APPLE__)
/* list_dir lists one folder with getattrlistbulk. Returns 0, or an errno for
 * the folder as a whole (entries read before the error are kept, but the
 * folder is unsafe). */
static int list_dir(const char *path, listing *l, char *buf, size_t bufsz)
{
	listing_reset(l);
	maybe_stall(path);
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return errno;
	struct attrlist al;
	memset(&al, 0, sizeof al);
	al.bitmapcount = ATTR_BIT_MAP_COUNT;
	al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_ERROR | ATTR_CMN_OBJTYPE | ATTR_CMN_MODTIME;
	al.fileattr = ATTR_FILE_DATALENGTH;
	int rc = 0;
	for (;;) {
		int n = getattrlistbulk(fd, &al, buf, bufsz, 0);
		if (n < 0) {
			rc = errno ? errno : EIO;
			break;
		}
		if (n == 0)
			break;
		char *p = buf;
		for (int k = 0; k < n; k++) {
			char *f = p;
			uint32_t len;
			memcpy(&len, f, 4);
			f += 4;
			attribute_set_t ret;
			memcpy(&ret, f, sizeof ret);
			f += sizeof ret;
			uint32_t err = 0;
			if (ret.commonattr & ATTR_CMN_ERROR) {
				memcpy(&err, f, 4);
				f += 4;
			}
			const char *name = NULL;
			size_t nlen = 0;
			if (ret.commonattr & ATTR_CMN_NAME) {
				attrreference_t ar;
				memcpy(&ar, f, sizeof ar);
				name = f + ar.attr_dataoffset;
				nlen = ar.attr_length ? ar.attr_length - 1 : 0; /* attr_length counts the NUL */
				nlen = strnlen(name, nlen);
				f += sizeof ar;
			}
			uint32_t type = VNON;
			if (ret.commonattr & ATTR_CMN_OBJTYPE) {
				memcpy(&type, f, sizeof(uint32_t));
				f += sizeof(uint32_t);
			}
			struct timespec mt = {0, 0};
			if (ret.commonattr & ATTR_CMN_MODTIME) {
				memcpy(&mt, f, sizeof mt);
				f += sizeof mt;
			}
			uint64_t size = 0;
			bool have_size = false;
			if (ret.fileattr & ATTR_FILE_DATALENGTH) {
				off_t dl;
				memcpy(&dl, f, sizeof dl);
				f += sizeof dl;
				size = (uint64_t)dl;
				have_size = true;
			}
			if (name == NULL) {
				/* no name: nothing to report it by, but the folder can't be vouched for */
				listing_add(l, "?", 1, K_ERROR, 0, 0, err ? (int)err : EIO);
			} else if (err != 0) {
				listing_add(l, name, nlen, K_ERROR, 0, 0, (int)err);
			} else {
				int kind = type == VDIR ? K_DIR : type == VREG ? K_FILE : type == VLNK ? K_LINK : K_OTHER;
				if ((kind == K_FILE || kind == K_LINK) && !have_size)
					listing_add(l, name, nlen, K_ERROR, 0, 0, EIO);
				else
					listing_add(l, name, nlen, kind, size, (int64_t)mt.tv_sec, 0);
			}
			p += len;
		}
	}
	close(fd);
	listing_fix_names(l);
	return rc;
}
#else
static int list_dir(const char *path, listing *l, char *buf, size_t bufsz)
{
	(void)buf;
	(void)bufsz;
	listing_reset(l);
	maybe_stall(path);
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return errno;
	DIR *d = fdopendir(fd);
	if (d == NULL) {
		int e = errno;
		close(fd);
		return e;
	}
	int rc = 0;
	for (;;) {
		errno = 0;
		struct dirent *de = readdir(d);
		if (de == NULL) {
			rc = errno;
			break;
		}
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		struct stat st;
		size_t nlen = strlen(de->d_name);
		if (fstatat(dirfd(d), de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
			listing_add(l, de->d_name, nlen, K_ERROR, 0, 0, errno);
			continue;
		}
		int kind = S_ISDIR(st.st_mode) ? K_DIR : S_ISREG(st.st_mode) ? K_FILE : S_ISLNK(st.st_mode) ? K_LINK : K_OTHER;
		listing_add(l, de->d_name, nlen, kind, (uint64_t)st.st_size, (int64_t)st.st_mtime, 0);
	}
	closedir(d);
	listing_fix_names(l);
	return rc;
}
#endif

/* Names nobody copies on purpose: Finder's .DS_Store, AppleDouble ._ files
 * (a non-Mac disk's stand-in for extended attributes), and, at the top of
 * SOURCE, the volume's own housekeeping folders. --no-ignore counts them. */
static bool opt_no_ignore;

static bool ignored(const char *name, bool at_top)
{
	if (opt_no_ignore)
		return false;
	if (strcmp(name, ".DS_Store") == 0 || strncmp(name, "._", 2) == 0)
		return true;
	if (!at_top)
		return false;
	static const char *const top[] = {
		".Spotlight-V100", ".fseventsd", ".Trashes", ".TemporaryItems",
		".DocumentRevisions-V100", ".VolumeIcon.icns", ".apdisk", NULL,
	};
	for (int i = 0; top[i]; i++)
		if (strcmp(name, top[i]) == 0)
			return true;
	return false;
}

/* ---------------------------------------------------------------- the walk */

enum { N_PENDING, N_OK, N_BAD };

typedef struct {
	uint32_t parent; /* NO_PARENT for a root */
	uint8_t state;
	char *name;      /* a root's is its whole path */
} node;

#define NO_PARENT UINT32_MAX

typedef struct {
	uint32_t node;
	char *path;
} item;

typedef struct worker {
	pthread_t th;
	bool busy, abandoned;
	int64_t started;
	item cur;
} worker;

typedef struct {
	uint64_t dirs, files, links, found, missing, other, ignored, errors, stalls, unlisted;
} counts;

static struct {
	pthread_mutex_t mu;
	pthread_cond_t cv;
	bool source; /* false: indexing DEST; true: checking SOURCE */
	item *q;
	size_t qn, qcap;
	size_t outstanding; /* queued + being listed */
	bool stop;
	int live;           /* workers not abandoned and not exited */
	worker **workers;
	size_t nworkers;
	node *nodes;
	size_t nn, ncap;
	counts c;
	FILE *notcopied, *errors;
	const char *side;
} W = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER};

static atomic_int signaled;

static uint32_t add_node(uint32_t parent, const char *name)
{
	if (W.nn == W.ncap) {
		W.ncap = W.ncap ? W.ncap * 2 : 4096;
		W.nodes = xrealloc(W.nodes, W.ncap * sizeof *W.nodes);
	}
	if (W.nn >= NO_PARENT)
		die("too many folders");
	W.nodes[W.nn] = (node){.parent = parent, .state = N_PENDING, .name = xstrdup(name)};
	return (uint32_t)W.nn++;
}

static void push(uint32_t n, char *path)
{
	if (W.qn == W.qcap) {
		W.qcap = W.qcap ? W.qcap * 2 : 1024;
		W.q = xrealloc(W.q, W.qcap * sizeof *W.q);
	}
	/* a stack: depth first keeps the queue (and memory) small */
	W.q[W.qn++] = (item){n, path};
	W.outstanding++;
}

/* esc writes a path to a report, one per line: backslash, newline and tab
 * escaped, so every line is one entry. */
static void esc(FILE *f, const char *s)
{
	for (; *s; s++) {
		if (*s == '\\')
			fputs("\\\\", f);
		else if (*s == '\n')
			fputs("\\n", f);
		else if (*s == '\t')
			fputs("\\t", f);
		else
			fputc(*s, f);
	}
}

static void report(FILE *f, const char *what, const char *dir, const char *name)
{
	fprintf(f, "%s\t", what);
	esc(f, dir);
	if (name != NULL) {
		if (dir[0] && dir[strlen(dir) - 1] != '/')
			fputc('/', f);
		esc(f, name);
	}
	fputc('\n', f);
}

static void report_err(const char *what, int err, const char *dir, const char *name)
{
	fprintf(W.errors, "%s\t%s\t%s\t", W.side, what, strerror(err));
	esc(W.errors, dir);
	if (name != NULL) {
		if (dir[0] && dir[strlen(dir) - 1] != '/')
			fputc('/', W.errors);
		esc(W.errors, name);
	}
	fputc('\n', W.errors);
}

static int64_t opt_timeout_ns = 30LL * 1000000000;

/* apply takes one folder's listing, under W.mu: queues its folders, matches
 * or indexes its files, and settles the folder's own state. */
static void apply(worker *w, int rc, listing *l)
{
	uint32_t n = w->cur.node;
	const char *path = w->cur.path;
	bool top = W.nodes[n].parent == NO_PARENT;
	bool bad = false;
	W.c.dirs++;
	if (rc != 0) {
		report_err("list", rc, path, NULL);
		W.c.errors++;
		bad = true;
	}
	for (size_t i = 0; i < l->n; i++) {
		entry *e = &l->v[i];
		if (ignored(e->name, top && W.source)) {
			W.c.ignored++;
			continue;
		}
		switch (e->kind) {
		case K_DIR:
			if (!W.stop)
				push(add_node(n, e->name), join(path, e->name));
			else
				bad = true;
			break;
		case K_FILE:
		case K_LINK: {
			if (e->kind == K_FILE)
				W.c.files++;
			else
				W.c.links++;
			uint64_t h = hash64(e->name, strlen(e->name), e->kind == K_LINK ? e->size ^ 0x8000000000000000ULL : e->size);
			if (!W.source) {
				idx_put(h, e->mtime);
			} else if (idx_has(h, e->mtime)) {
				W.c.found++;
			} else {
				W.c.missing++;
				report(W.notcopied, e->kind == K_FILE ? "missing" : "missing-link", path, e->name);
				bad = true;
			}
			break;
		}
		case K_OTHER:
			W.c.other++;
			if (W.source) {
				report(W.notcopied, "special", path, e->name);
				bad = true;
			}
			break;
		default:
			W.c.errors++;
			report_err("entry", e->err, path, e->name);
			bad = true;
		}
	}
	W.nodes[n].state = bad ? N_BAD : N_OK;
}

static void *work(void *arg)
{
	worker *w = arg;
	listing l = {0};
	size_t bufsz = 256 * 1024;
	char *buf = xmalloc(bufsz);
	pthread_mutex_lock(&W.mu);
	for (;;) {
		while (W.qn == 0 && W.outstanding > 0 && !W.stop && !w->abandoned)
			pthread_cond_wait(&W.cv, &W.mu);
		if (w->abandoned || W.stop || W.qn == 0)
			break;
		w->cur = W.q[--W.qn];
		w->busy = true;
		w->started = mono_ns();
		pthread_mutex_unlock(&W.mu);

		int rc = list_dir(w->cur.path, &l, buf, bufsz);

		pthread_mutex_lock(&W.mu);
		if (w->abandoned) {
			/* the watchdog gave up on this folder and settled it */
			pthread_mutex_unlock(&W.mu);
			free(buf);
			return NULL;
		}
		apply(w, rc, &l);
		free(w->cur.path);
		w->busy = false;
		W.outstanding--;
		pthread_cond_broadcast(&W.cv);
	}
	W.live--;
	pthread_cond_broadcast(&W.cv);
	pthread_mutex_unlock(&W.mu);
	free(buf);
	free(l.v);
	free(l.names);
	return NULL;
}

static void start_worker(void)
{
	worker *w = xmalloc(sizeof *w);
	memset(w, 0, sizeof *w);
	W.workers = xrealloc(W.workers, (W.nworkers + 1) * sizeof *W.workers);
	W.workers[W.nworkers++] = w;
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
	if (pthread_create(&w->th, &a, work, w) != 0)
		die("can't start a thread");
	pthread_attr_destroy(&a);
	W.live++;
}

/* abandon gives up on a busy worker's folder, under W.mu. stalled: the
 * watchdog's timeout (reported); otherwise a stop (the folder is unlisted). */
static void abandon(worker *w, bool stalled)
{
	w->abandoned = true;
	W.live--;
	if (stalled) {
		W.c.stalls++;
		report_err("stalled", ETIMEDOUT, w->cur.path, NULL);
		W.nodes[w->cur.node].state = N_BAD;
	}
	/* w->cur.path stays: the stalled thread may still be in a call that uses it */
	W.outstanding--;
}

static int opt_jobs = 8, opt_max_stalls = 32;
static FILE *tty;
static int64_t t0;

static void progress(bool last)
{
	if (tty == NULL)
		return;
	double s = (double)(mono_ns() - t0) / 1e9;
	fprintf(tty, "\r%-6s %9llu folders %10llu files %9llu found %8llu missing %5llu errors %3llu stalled  %6.0fs%s",
	        W.side, (unsigned long long)W.c.dirs, (unsigned long long)(W.c.files + W.c.links),
	        (unsigned long long)W.c.found, (unsigned long long)W.c.missing, (unsigned long long)W.c.errors,
	        (unsigned long long)W.c.stalls, s, last ? "\n" : "");
	fflush(tty);
}

/* walk runs one phase to its end, or to a stop. Returns false if it stopped. */
static bool walk(char **roots, int nroots, bool source)
{
	pthread_mutex_lock(&W.mu);
	W.source = source;
	W.side = source ? "source" : "dest";
	for (int i = nroots - 1; i >= 0; i--)
		push(add_node(NO_PARENT, roots[i]), xstrdup(roots[i]));
	for (int i = 0; i < opt_jobs; i++)
		start_worker();
	int64_t last = 0;
	const char *why = NULL;
	while (W.live > 0) {
		struct timespec ts;
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_nsec += 200 * 1000000;
		if (ts.tv_nsec >= 1000000000) {
			ts.tv_sec++;
			ts.tv_nsec -= 1000000000;
		}
		pthread_cond_timedwait(&W.cv, &W.mu, &ts);
		int64_t now = mono_ns();
		if (!W.stop && atomic_load(&signaled))
			why = "a signal";
		if (!W.stop && why == NULL) {
			for (size_t i = 0; i < W.nworkers; i++) {
				worker *w = W.workers[i];
				if (w->busy && !w->abandoned && now - w->started > opt_timeout_ns) {
					abandon(w, true);
					if ((int)W.c.stalls >= opt_max_stalls) {
						why = "too many stalled reads";
						break;
					}
					start_worker();
					pthread_cond_broadcast(&W.cv);
				}
			}
		}
		if (why != NULL && !W.stop) {
			W.stop = true;
			for (size_t i = 0; i < W.nworkers; i++)
				if (W.workers[i]->busy && !W.workers[i]->abandoned)
					abandon(W.workers[i], false);
			pthread_cond_broadcast(&W.cv);
			if (tty)
				fprintf(tty, "\nqcopied: stopping (%s); writing partial reports\n", why);
			printf("stopped: %s\n", why);
		}
		if (now - last > 1000000000LL) {
			progress(false);
			last = now;
		}
	}
	progress(true);
	bool stopped = W.stop;
	/* anything still queued was never listed */
	W.c.unlisted += W.qn;
	W.qn = 0;
	W.outstanding = 0;
	/* the next phase gets fresh workers; old ones are gone or abandoned */
	W.stop = false;
	pthread_mutex_unlock(&W.mu);
	return !stopped;
}

/* ---------------------------------------------------------------- reports */

static void write_path(FILE *f, uint32_t n)
{
	if (W.nodes[n].parent != NO_PARENT) {
		write_path(f, W.nodes[n].parent);
		const char *p = W.nodes[W.nodes[n].parent].name;
		if (W.nodes[W.nodes[n].parent].parent != NO_PARENT || (p[0] && p[strlen(p) - 1] != '/'))
			fputc('/', f);
	}
	esc(f, W.nodes[n].name);
}

/* safe_dirs settles every SOURCE folder bottom up (a child's node always
 * comes after its parent's) and writes the topmost safe ones. */
static uint64_t safe_dirs(FILE *f, size_t first)
{
	size_t n = W.nn - first;
	bool *ok = xmalloc(n ? n : 1);
	for (size_t i = 0; i < n; i++)
		ok[i] = W.nodes[first + i].state == N_OK;
	for (size_t i = n; i-- > 0;) {
		uint32_t p = W.nodes[first + i].parent;
		if (!ok[i] && p != NO_PARENT)
			ok[p - first] = false;
	}
	uint64_t top = 0;
	for (size_t i = 0; i < n; i++) {
		uint32_t p = W.nodes[first + i].parent;
		if (ok[i] && (p == NO_PARENT || !ok[p - first])) {
			write_path(f, (uint32_t)(first + i));
			fputc('\n', f);
			top++;
		}
	}
	free(ok);
	return top;
}

/* ---------------------------------------------------------------- main */

static void on_signal(int sig)
{
	(void)sig;
	if (atomic_exchange(&signaled, 1))
		_exit(130); /* a second signal: give up at once, no reports */
}

static void usage(FILE *f)
{
	fputs("usage: qcopied [options] -o OUTDIR SOURCE DEST [DEST...]\n"
	      "\n"
	      "Checks, by name, size and modification time only, whether every file under\n"
	      "SOURCE has a copy somewhere under the DEST folders (any path; the copy's\n"
	      "mtime the same or newer). Reads no file's contents.\n"
	      "A folder is safe once everything in it is found or safe, all the way down.\n"
	      "\n"
	      "  -o OUTDIR         where the reports go (not inside SOURCE or any DEST):\n"
	      "                      safe-dirs.txt   the topmost safe SOURCE folders\n"
	      "                      not-copied.txt  SOURCE entries with no match\n"
	      "                      errors.txt      read errors and stalled folders\n"
	      "                      summary.txt     the counts\n"
	      "  -j N              folders listed at once (default 8)\n"
	      "  --timeout SEC     give up on a folder whose listing takes longer (default 30)\n"
	      "  --max-stalls N    stop after this many stalled folders (default 32)\n"
	      "  --mtime-slop SEC  a DEST copy may be newer, or older by this much (default 2: FAT/exFAT)\n"
	      "  --no-mtime        match by name and size only\n"
	      "  --no-ignore       count .DS_Store, ._* and the volume's housekeeping folders\n"
	      "  --version, --help\n"
	      "\n"
	      "Exit: 0 complete, 2 usage, 3 stopped (reports partial), 4 fatal.\n"
	      "Ctrl-C stops and writes partial reports; a second Ctrl-C quits at once.\n",
	      f);
}

static long num(const char *opt, const char *v, long lo, long hi)
{
	char *end;
	errno = 0;
	long n = v ? strtol(v, &end, 10) : 0;
	if (v == NULL || errno || *end || n < lo || n > hi) {
		fprintf(stderr, "qcopied: %s needs a number from %ld to %ld\n", opt, lo, hi);
		exit(EXIT_USAGE);
	}
	return n;
}

/* inside: is a (a resolved path) b or under b? */
static bool inside(const char *a, const char *b)
{
	size_t n = strlen(b);
	if (n == 1 && b[0] == '/')
		return true;
	return strncmp(a, b, n) == 0 && (a[n] == '\0' || a[n] == '/');
}

static char *resolve(const char *p, bool must_dir)
{
	char buf[PATH_MAX];
	if (realpath(p, buf) == NULL) {
		fprintf(stderr, "qcopied: can't resolve a folder argument: %s\n", strerror(errno));
		exit(EXIT_USAGE);
	}
	struct stat st;
	if (must_dir && (stat(buf, &st) != 0 || !S_ISDIR(st.st_mode))) {
		fputs("qcopied: a folder argument isn't a folder\n", stderr);
		exit(EXIT_USAGE);
	}
	return xstrdup(buf);
}

static FILE *out(const char *dir, const char *name)
{
	char *p = join(dir, name);
	FILE *f = fopen(p, "w");
	if (f == NULL)
		die("can't write a report in OUTDIR: %s", strerror(errno));
	free(p);
	return f;
}

int main(int argc, char **argv)
{
	const char *outdir = NULL;
	char **pos = xmalloc(sizeof(char *) * (size_t)argc);
	int npos = 0;
	bool dashdash = false;
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (dashdash || a[0] != '-' || a[1] == '\0') {
			pos[npos++] = argv[i];
		} else if (strcmp(a, "--") == 0) {
			dashdash = true;
		} else if (strcmp(a, "-o") == 0) {
			outdir = i + 1 < argc ? argv[++i] : NULL;
		} else if (strcmp(a, "-j") == 0) {
			opt_jobs = (int)num(a, i + 1 < argc ? argv[++i] : NULL, 1, 256);
		} else if (strcmp(a, "--timeout") == 0) {
			opt_timeout_ns = num(a, i + 1 < argc ? argv[++i] : NULL, 1, 86400) * 1000000000LL;
		} else if (strcmp(a, "--max-stalls") == 0) {
			opt_max_stalls = (int)num(a, i + 1 < argc ? argv[++i] : NULL, 1, 100000);
		} else if (strcmp(a, "--mtime-slop") == 0) {
			opt_slop = num(a, i + 1 < argc ? argv[++i] : NULL, 0, 86400 * 366);
		} else if (strcmp(a, "--no-mtime") == 0) {
			opt_no_mtime = true;
		} else if (strcmp(a, "--no-ignore") == 0) {
			opt_no_ignore = true;
		} else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
			usage(stdout);
			return 0;
		} else if (strcmp(a, "--version") == 0) {
			puts("qcopied " QCOPIED_VERSION);
			return 0;
		} else {
			fprintf(stderr, "qcopied: unknown option %s\n", a);
			usage(stderr);
			return EXIT_USAGE;
		}
	}
	if (outdir == NULL || npos < 2) {
		usage(stderr);
		return EXIT_USAGE;
	}
	test_stall_name = getenv("QCOPIED_TEST_STALL_NAME");

	char *src = resolve(pos[0], true);
	char **dst = xmalloc(sizeof(char *) * (size_t)(npos - 1));
	for (int i = 1; i < npos; i++)
		dst[i - 1] = resolve(pos[i], true);
	int ndst = npos - 1;
	char *od = resolve(outdir, true);
	if (inside(od, src)) {
		fputs("qcopied: OUTDIR is inside SOURCE; refused\n", stderr);
		return EXIT_USAGE;
	}
	for (int i = 0; i < ndst; i++) {
		if (inside(od, dst[i])) {
			fputs("qcopied: OUTDIR is inside a DEST; refused\n", stderr);
			return EXIT_USAGE;
		}
		if (inside(src, dst[i]) || inside(dst[i], src)) {
			fputs("qcopied: SOURCE and a DEST overlap; refused\n", stderr);
			return EXIT_USAGE;
		}
	}

	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_signal;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);

	tty = fopen("/dev/tty", "w");
	W.notcopied = out(od, "not-copied.txt");
	W.errors = out(od, "errors.txt");
	t0 = mono_ns();

	printf("qcopied %s: %d DEST folder(s), -j %d, timeout %llds, %s\n", QCOPIED_VERSION, ndst, opt_jobs,
	       (long long)(opt_timeout_ns / 1000000000LL),
	       opt_no_mtime ? "match name+size" : "match name+size, DEST mtime >= SOURCE's");
	fflush(stdout);

	bool whole = walk(dst, ndst, false);
	counts dc = W.c;
	printf("dest: %llu folders, %llu files, %llu links indexed, %llu errors, %llu stalled\n",
	       (unsigned long long)dc.dirs, (unsigned long long)dc.files, (unsigned long long)dc.links,
	       (unsigned long long)dc.errors, (unsigned long long)dc.stalls);
	fflush(stdout);
	if (!whole) {
		/* An incomplete index would call copied files missing: stop here. */
		fputs("qcopied: the DEST walk was stopped; SOURCE not checked\n", stderr);
		fclose(W.notcopied);
		fclose(W.errors);
		FILE *s = out(od, "summary.txt");
		fputs("partial: the DEST walk was stopped; SOURCE was not checked\n", s);
		fclose(s);
		return EXIT_PARTIAL;
	}

	memset(&W.c, 0, sizeof W.c);
	size_t first = W.nn;
	whole = walk(&src, 1, true);

	pthread_mutex_lock(&W.mu);
	FILE *sf = out(od, "safe-dirs.txt");
	uint64_t top = safe_dirs(sf, first);
	fclose(sf);
	fflush(W.notcopied);
	fflush(W.errors);
	counts c = W.c;
	char line[1024];
	snprintf(line, sizeof line,
	         "%s\n"
	         "source: %llu folders listed, %llu unlisted, %llu files, %llu links\n"
	         "source: %llu found, %llu missing, %llu special, %llu ignored\n"
	         "source: %llu errors, %llu stalled folders\n"
	         "source: %llu topmost safe folders\n"
	         "dest:   %llu folders, %llu files+links indexed, %llu errors, %llu stalled\n"
	         "time:   %.1fs\n",
	         whole ? "complete" : "partial: stopped before the walk finished; unfinished folders are not safe",
	         (unsigned long long)c.dirs, (unsigned long long)c.unlisted, (unsigned long long)c.files,
	         (unsigned long long)c.links, (unsigned long long)c.found, (unsigned long long)c.missing,
	         (unsigned long long)c.other, (unsigned long long)c.ignored, (unsigned long long)c.errors,
	         (unsigned long long)c.stalls, (unsigned long long)top, (unsigned long long)dc.dirs,
	         (unsigned long long)(dc.files + dc.links), (unsigned long long)dc.errors,
	         (unsigned long long)dc.stalls, (double)(mono_ns() - t0) / 1e9);
	FILE *s = out(od, "summary.txt");
	fputs(line, s);
	fclose(s);
	fputs(line, stdout);
	fflush(stdout);
	if (tty)
		fprintf(tty, "qcopied: reports in %s\n", od);
	/* Don't close the report files or free anything: a stalled thread may
	 * still be in the kernel. _exit skips stdio teardown races with it. */
	fclose(W.notcopied);
	fclose(W.errors);
	pthread_mutex_unlock(&W.mu);
	_exit(whole ? EXIT_COMPLETE : EXIT_PARTIAL);
}
