/* plan.c: qclone's arguments turned into copy roots (plan_resolve, with its
 * refusals), plan_under, and the copy walk. See plan.h. */
#include "plan/internal.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

/* --- the plan ------------------------------------------------------------ */

plan *plan_new(const char *dst)
{
	plan *p = xcalloc(1, sizeof *p);
	p->dst = xstrdup(dst);
	return p;
}

void plan_add_root(plan *p, const char *arg, const char *src, const char *dst, bool contents,
                   plan_kind kind, const char *label)
{
	plan_root r = {xstrdup(arg), xstrdup(src), xstrdup(dst), contents, kind, xstrdup(label ? label : "")};
	vec_push(&p->roots, r);
}

static void root_clear(plan_root *r)
{
	free(r->arg);
	free(r->src);
	free(r->dst);
	free(r->label);
	memset(r, 0, sizeof *r);
}

void plan_free(plan *p)
{
	if (p == NULL)
		return;
	for (size_t i = 0; i < p->roots.n; i++)
		root_clear(&p->roots.v[i]);
	vec_free(&p->roots);
	free(p->dst);
	free(p);
}

/* --- refusals ------------------------------------------------------------- */

const char *plan_err_kind_text(plan_err_kind k)
{
	switch (k) {
	case PLAN_ERR_USAGE:
		return "bad arguments";
	case PLAN_ERR_SOURCE:
		return "a source doesn't exist, or isn't a file, folder or link";
	case PLAN_ERR_NOT_DIR:
		return "the destination exists and isn't a folder";
	case PLAN_ERR_NESTED:
		return "copying into itself";
	case PLAN_ERR_COLLIDE:
		return "two sources would be copied to the same place";
	}
	return "";
}

void plan_error_free(plan_error *e)
{
	if (e == NULL)
		return;
	free(e->msg);
	for (size_t i = 0; i < e->n_named; i++) {
		free(e->named[i].what);
		free(e->named[i].path);
	}
	free(e);
}

static plan_error *refuse(plan_err_kind kind, const char *fmt, ...) QC_PRINTF(2, 3);

static plan_error *refuse(plan_err_kind kind, const char *fmt, ...)
{
	plan_error *e = xcalloc(1, sizeof *e);
	e->kind = kind;
	va_list ap;
	va_start(ap, fmt);
	e->msg = xvasprintf(fmt, ap);
	va_end(ap);
	return e;
}

static void name_arg(plan_error *e, const char *what, const char *path)
{
	if (e->n_named == QC_LEN(e->named))
		qc_fatal("plan: a refusal names more than %zu arguments", QC_LEN(e->named));
	e->named[e->n_named].what = xstrdup(what);
	e->named[e->n_named].path = xstrdup(path);
	e->n_named++;
}

static plan_error *src_arg(plan_error *e, int n, const char *path)
{
	char what[32];
	snprintf(what, sizeof what, "source %d", n);
	name_arg(e, what, path);
	return e;
}

/* stat(2) and lstat(2) as Go's os.Stat and os.Lstat: retried on EINTR;
 * 0, or the errno. */
static int go_stat(const char *path, struct stat *st)
{
	while (stat(path, st) != 0) {
		if (errno != EINTR)
			return errno ? errno : EIO;
	}
	return 0;
}

static int go_lstat(const char *path, struct stat *st)
{
	while (lstat(path, st) != 0) {
		if (errno != EINTR)
			return errno ? errno : EIO;
	}
	return 0;
}

static bool same_file(const struct stat *a, const struct stat *b)
{
	return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

const char *plan_errno_text(int code, char out[128])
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
	/* Go's mkerrors: lower-case the first letter unless the second is upper case */
	if (out[0] >= 'A' && out[0] <= 'Z' && out[1] >= 'a' && out[1] <= 'z')
		out[0] = (char)(out[0] + ('a' - 'A'));
	return out;
}

/* --- plan_resolve ------------------------------------------------------------ */

static bool contents_arg(const char *arg)
{
	if (str_has_suffix(arg, "/") || str_has_suffix(arg, "/."))
		return true;
	char *b = path_base(arg);
	bool c = strcmp(b, ".") == 0 || strcmp(b, "..") == 0;
	free(b);
	return c;
}

/* The refusal for a source that can't be stat'ed: missing, or why. */
static plan_error *missing(int code, int n, const char *arg)
{
	if (code == ENOENT)
		return src_arg(refuse(PLAN_ERR_SOURCE, "source %d doesn't exist", n), n, arg);
	char why[128];
	return src_arg(refuse(PLAN_ERR_SOURCE, "source %d can't be looked at: %s", n, plan_errno_text(code, why)), n,
	               arg);
}

/* resolve_one resolves source n (1-based) of the arguments into r. */
static plan_error *resolve_one(const char *arg, const char *dst, int n, plan_root *r)
{
	if (arg[0] == 0)
		return refuse(PLAN_ERR_USAGE, "source %d is empty", n);
	memset(r, 0, sizeof *r);
	char *src = path_clean(arg);
	struct stat st;
	int code;
	if (contents_arg(arg)) {
		if ((code = go_stat(src, &st)) != 0) {
			free(src);
			return missing(code, n, arg);
		}
		if (!S_ISDIR(st.st_mode)) {
			free(src);
			return src_arg(refuse(PLAN_ERR_SOURCE, "source %d ends in / but isn't a folder", n), n, arg);
		}
		*r = (plan_root){xstrdup(arg), src, xstrdup(dst), true, PLAN_DIR, xstrdup("")};
		return NULL;
	}
	if ((code = go_lstat(src, &st)) != 0) {
		free(src);
		return missing(code, n, arg);
	}
	plan_kind kind;
	if (S_ISDIR(st.st_mode))
		kind = PLAN_DIR;
	else if (S_ISREG(st.st_mode))
		kind = PLAN_FILE;
	else if (S_ISLNK(st.st_mode))
		kind = PLAN_SYMLINK;
	else {
		free(src);
		return src_arg(refuse(PLAN_ERR_SOURCE, "source %d isn't a file, folder or link", n), n, arg);
	}
	char *label = path_base(src);
	*r = (plan_root){xstrdup(arg), src, plan_join(dst, label), false, kind, label};
	return NULL;
}

/* check_inside refuses any root whose source and destination overlap: the
 * destination inside the source (the copy would copy itself, forever), or the
 * source inside its destination (the copy would overwrite what it is reading).
 * It compares by file identity, not by name, so letter case, Unicode forms,
 * firmlinks and symlinks can't get past it. */
static plan_error *check_inside(const plan *p)
{
	char why[128];
	for (size_t i = 0; i < p->roots.n; i++) {
		const plan_root *r = &p->roots.v[i];
		int n = (int)i + 1, code;
		struct stat src, dst;
		if ((code = go_stat(r->src, &src)) != 0)
			return src_arg(refuse(PLAN_ERR_SOURCE, "source %d can't be looked at: %s", n,
			                      plan_errno_text(code, why)),
			               n, r->arg);
		if (plan_under(r->dst, &src)) {
			if (r->kind == PLAN_DIR)
				return src_arg(refuse(PLAN_ERR_NESTED, "the destination is inside source %d", n), n, r->arg);
			return src_arg(refuse(PLAN_ERR_NESTED, "source %d would be copied onto itself", n), n, r->arg);
		}
		if (r->kind != PLAN_DIR)
			continue;
		if (go_stat(r->dst, &dst) == 0 && plan_under(r->src, &dst))
			return src_arg(refuse(PLAN_ERR_NESTED, "source %d is inside the destination", n), n, r->arg);
	}
	return NULL;
}

/* within reports whether path is dir or under it. */
static bool within(const char *path, const char *dir)
{
	if (strcmp(path, dir) == 0)
		return true;
	if (strcmp(dir, "/") == 0)
		return path[0] == '/';
	size_t n = strlen(dir);
	return strncmp(path, dir, n) == 0 && path[n] == '/';
}

plan *plan_resolve(const char *const *args, size_t n, plan_error **err)
{
	plan_error *e = NULL;
	plan *p = NULL;
	if (err)
		*err = NULL;
	if (n < 2) {
		e = refuse(PLAN_ERR_USAGE, "need at least one source and a destination");
		goto fail;
	}
	char *dst = path_clean(args[n - 1]);
	struct stat st;
	int code = go_stat(dst, &st);
	if (code == 0 && !S_ISDIR(st.st_mode)) {
		e = refuse(PLAN_ERR_NOT_DIR, "the destination exists and isn't a folder");
		name_arg(e, "the destination", dst);
	} else if (code != 0 && code != ENOENT) {
		char why[128];
		e = refuse(PLAN_ERR_NOT_DIR, "the destination can't be looked at: %s", plan_errno_text(code, why));
		name_arg(e, "the destination", dst);
	}
	if (e) {
		free(dst);
		goto fail;
	}
	p = xcalloc(1, sizeof *p);
	p->dst = dst;
	for (size_t i = 0; i + 1 < n; i++) {
		plan_root r;
		if ((e = resolve_one(args[i], dst, (int)i + 1, &r)) != NULL)
			goto fail;
		vec_push(&p->roots, r);
	}
	if ((e = check_inside(p)) != NULL)
		goto fail;
	for (size_t i = 0; i < p->roots.n; i++) {
		for (size_t j = i + 1; j < p->roots.n; j++) {
			const plan_root *a = &p->roots.v[i], *b = &p->roots.v[j];
			/* Folded: on a case-insensitive disk Docs and docs are one folder. */
			char *fa = plan_to_lower(a->dst), *fb = plan_to_lower(b->dst);
			bool over = within(fa, fb) || within(fb, fa);
			free(fa);
			free(fb);
			if (!over)
				continue;
			if (a->kind != PLAN_DIR && b->kind != PLAN_DIR && strcmp(a->dst, b->dst) == 0) {
				e = refuse(PLAN_ERR_COLLIDE, "sources %zu and %zu would both be copied to the same place", i + 1,
				           j + 1);
				src_arg(e, (int)i + 1, a->arg);
				src_arg(e, (int)j + 1, b->arg);
				goto fail;
			}
			p->overlap = true;
		}
	}
	return p;
fail:
	plan_free(p);
	if (err)
		*err = e;
	else
		plan_error_free(e);
	return NULL;
}

/* --- plan_under ------------------------------------------------------------- */

/* Go's os.Getwd: $PWD when it's absolute and names the current directory
 * (so it may hold symlinks), else getcwd(3). NULL if neither works. */
static char *go_getwd(void)
{
	const char *pwd = getenv("PWD");
	struct stat dot, d;
	if (pwd && pwd[0] == '/' && go_stat(".", &dot) == 0 && go_stat(pwd, &d) == 0 && same_file(&dot, &d))
		return xstrdup(pwd);
	char buf[4096];
	if (getcwd(buf, sizeof buf) == NULL)
		return NULL;
	return xstrdup(buf);
}

/* Go's filepath.Abs. NULL if the working directory can't be found. */
static char *go_abs(const char *path)
{
	if (path_is_abs(path))
		return path_clean(path);
	char *wd = go_getwd();
	if (wd == NULL)
		return NULL;
	char *a = plan_join(wd, path);
	free(wd);
	return a;
}

static bool under(const char *abs, const struct stat *target)
{
	char *cur = xstrdup(abs);
	for (;;) {
		struct stat st;
		if (go_stat(cur, &st) == 0 && same_file(&st, target)) {
			free(cur);
			return true;
		}
		char *parent = path_dir(cur);
		bool top = strcmp(parent, cur) == 0;
		free(cur);
		cur = parent;
		if (top) {
			free(cur);
			return false;
		}
	}
}

/* resolved is abs with the symlinks in its longest existing part resolved,
 * and the rest as written. The caller's. */
static char *resolved(const char *abs)
{
	char *rest = xstrdup(""), *cur = xstrdup(abs);
	for (;;) {
		char *r = plan_eval_symlinks(cur, NULL);
		if (r) {
			char *out = plan_join(r, rest);
			free(r);
			free(rest);
			free(cur);
			return out;
		}
		char *parent = path_dir(cur);
		if (strcmp(parent, cur) == 0) {
			free(parent);
			free(rest);
			free(cur);
			return xstrdup(abs);
		}
		char *base = path_base(cur), *nrest = plan_join(base, rest);
		free(base);
		free(rest);
		rest = nrest;
		free(cur);
		cur = parent;
	}
}

bool plan_under(const char *path, const struct stat *target)
{
	char *abs = go_abs(path);
	if (abs == NULL)
		return false;
	bool in = under(abs, target);
	if (!in) {
		char *real = resolved(abs);
		if (strcmp(real, abs) != 0)
			in = under(real, target);
		free(real);
	}
	free(abs);
	return in;
}

/* --- Go's filepath, where base differs or lacks it ----------------------------- */

char *plan_join(const char *a, const char *b)
{
	if (a[0] == 0 && b[0] == 0)
		return xstrdup("");
	return path_join(a, b);
}

/* Go's os.Readlink. NULL with errno set. */
static char *go_readlink(const char *path)
{
	for (size_t len = 128;; len *= 2) {
		char *buf = xmalloc(len);
		ssize_t n;
		while ((n = readlink(path, buf, len)) < 0 && errno == EINTR) {
		}
		if (n < 0) {
			int e = errno;
			free(buf);
			errno = e;
			return NULL;
		}
		if ((size_t)n < len) {
			buf[n] = 0;
			return buf;
		}
		free(buf);
	}
}

/* Go's path/filepath walkSymlinks, Unix (there is no volume name, so vol is
 * "/" or ""). */
char *plan_eval_symlinks(const char *in, qerr *err)
{
	char *path = xstrdup(in);
	size_t vol_len = path[0] == '/' ? 1 : 0;
	sbuf dest = {0};
	sb_addn(&dest, path, vol_len);
	int links = 0;
	size_t start = vol_len, end = vol_len;
	for (; start < strlen(path); start = end) {
		size_t plen = strlen(path);
		while (start < plen && path[start] == '/')
			start++;
		end = start;
		while (end < plen && path[end] != '/')
			end++;
		size_t clen = end - start;
		if (clen == 0)
			break; /* no more path components */
		if (clen == 1 && path[start] == '.')
			continue; /* ignore "." */
		if (clen == 2 && path[start] == '.' && path[start + 1] == '.') {
			/* Back up to the previous component if possible: r is the index
			 * of the last slash in dest, after the volume. */
			const char *d = sb_str(&dest);
			ssize_t r;
			for (r = (ssize_t)dest.n - 1; r >= (ssize_t)vol_len; r--)
				if (d[r] == '/')
					break;
			if (r < (ssize_t)vol_len || strcmp(d + r + 1, "..") == 0) {
				/* Either dest has no slashes (it's empty) or it ends in a
				 * ".." we had to keep. Either way, keep this "..". */
				if (dest.n > vol_len)
					sb_addc(&dest, '/');
				sb_add(&dest, "..");
			} else {
				/* Discard everything since the last slash. */
				dest.n = (size_t)r;
				dest.s[dest.n] = 0;
			}
			continue;
		}
		/* An ordinary component: add it to the result. */
		if (dest.n > 0 && dest.s[dest.n - 1] != '/')
			sb_addc(&dest, '/');
		sb_addn(&dest, path + start, clen);
		struct stat st;
		int code = go_lstat(sb_str(&dest), &st);
		if (code != 0) {
			qerr_sys(err, code, "lstat", sb_str(&dest));
			goto fail;
		}
		if (!S_ISLNK(st.st_mode)) {
			if (!S_ISDIR(st.st_mode) && end < plen) {
				char why[128];
				qerr_set(err, ENOTDIR, "%s", plan_errno_text(ENOTDIR, why)); /* Go: the bare errno */
				goto fail;
			}
			continue;
		}
		/* A symlink. */
		if (++links > 255) {
			qerr_set(err, 0, "EvalSymlinks: too many links");
			goto fail;
		}
		char *link = go_readlink(sb_str(&dest));
		if (link == NULL) {
			qerr_sys(err, errno, "readlink", sb_str(&dest));
			goto fail;
		}
		char *np = xasprintf("%s%s", link, path + end);
		free(path);
		path = np;
		if (link[0] == '/') {
			/* A link to an absolute path. */
			sb_reset(&dest);
			sb_addc(&dest, '/');
			end = 1;
			vol_len = 1;
		} else {
			/* A link to a relative path: replace the last component in dest. */
			ssize_t r;
			for (r = (ssize_t)dest.n - 1; r >= (ssize_t)vol_len; r--)
				if (dest.s[r] == '/')
					break;
			dest.n = r < (ssize_t)vol_len ? vol_len : (size_t)r;
			dest.s[dest.n] = 0;
			end = 0;
		}
		free(link);
	}
	char *out = path_clean(sb_str(&dest));
	sb_free(&dest);
	free(path);
	return out;
fail:
	sb_free(&dest);
	free(path);
	return NULL;
}

/* --- orders ------------------------------------------------------------------- */

/* Go's strconv.IsPrint, near enough: ASCII graphic characters and the space,
 * and every other rune but the controls, the other spaces, the format
 * characters and private use (unassigned runes count as printable here). */
static bool go_is_print(int32_t r)
{
	if (r < 0x80)
		return r >= 0x20 && r < 0x7f;
	if (r <= 0xa0 || r == 0xad || r == 0x61c || (r >= 0x600 && r <= 0x605) || r == 0x6dd || r == 0x70f ||
	    r == 0x1680 || r == 0x180e || (r >= 0x2000 && r <= 0x200f) || (r >= 0x2028 && r <= 0x202f) ||
	    (r >= 0x205f && r <= 0x206f) || r == 0x3000 || (r >= 0xe000 && r <= 0xf8ff) || r == 0xfeff ||
	    (r >= 0xfff9 && r <= 0xfffb) || r == 0xfffe || r == 0xffff || r >= 0xf0000)
		return false;
	return true;
}

/* Go's strconv.Quote (what %q prints for a string). */
static void go_quote(sbuf *b, const char *s)
{
	static const char hex[] = "0123456789abcdef";
	size_t n = strlen(s);
	sb_addc(b, '"');
	for (size_t i = 0; i < n;) {
		size_t w;
		int32_t r = plan_decode_rune(s + i, n - i, &w);
		if (w == 1 && r == 0xfffd) {
			sb_printf(b, "\\x%c%c", hex[(unsigned char)s[i] >> 4], hex[(unsigned char)s[i] & 15]);
			i++;
			continue;
		}
		if (r == '"' || r == '\\') {
			sb_addc(b, '\\');
			sb_addc(b, (char)r);
		} else if (go_is_print(r)) {
			sb_addn(b, s + i, w);
		} else {
			switch (r) {
			case '\a': sb_add(b, "\\a"); break;
			case '\b': sb_add(b, "\\b"); break;
			case '\f': sb_add(b, "\\f"); break;
			case '\n': sb_add(b, "\\n"); break;
			case '\r': sb_add(b, "\\r"); break;
			case '\t': sb_add(b, "\\t"); break;
			case '\v': sb_add(b, "\\v"); break;
			default:
				if (r < ' ' || r == 0x7f)
					sb_printf(b, "\\x%c%c", hex[r >> 4], hex[r & 15]);
				else if (r < 0x10000)
					sb_printf(b, "\\u%04x", (unsigned)r);
				else
					sb_printf(b, "\\U%08x", (unsigned)r);
			}
		}
		i += w;
	}
	sb_addc(b, '"');
}

int plan_parse_order(const char *s, plan_order *out, qerr *err)
{
	if (strcmp(s, "hash") == 0)
		*out = PLAN_ORDER_HASH;
	else if (strcmp(s, "dfs") == 0)
		*out = PLAN_ORDER_DFS;
	else if (strcmp(s, "dirent") == 0)
		*out = PLAN_ORDER_DIRENT;
	else {
		sbuf q = {0};
		go_quote(&q, s);
		qerr_set(err, 0, "--order must be hash, dfs or dirent, not %s", sb_str(&q));
		sb_free(&q);
		*out = PLAN_ORDER_HASH;
		return -1;
	}
	return 0;
}

const char *plan_order_string(plan_order o)
{
	static const char *const names[] = {"hash", "dfs", "dirent"};
	if ((unsigned)o >= QC_LEN(names))
		qc_fatal("plan: order %d out of range", (int)o);
	return names[o];
}

/* --- the copy walk ------------------------------------------------------------ */

#if defined(__APPLE__)
#define OP_OPENDIR "fdopendir"
#define OP_READDIR "readdir"
#else
#define OP_OPENDIR "readdirent"
#define OP_READDIR "readdirent"
#endif

static void dents_free(plan_dent *d, size_t n)
{
	for (size_t i = 0; i < n; i++)
		free(d[i].name);
	free(d);
}

/* read_dir lists path as Go's (*os.File).ReadDir(-1) does: in the file
 * system's order, without "." and "..", skipping deleted entries (inode 0)
 * and ones that vanish before an unknown type can be looked up. 0, or -1
 * with err (and nothing listed). */
static int read_dir(const char *path, plan_dent **out, size_t *nout, qerr *err)
{
	VEC(plan_dent) ents = {0};
	int fd;
	while ((fd = open(path, O_RDONLY | O_CLOEXEC)) < 0 && errno == EINTR) {
	}
	if (fd < 0)
		return qerr_sys(err, errno, "open", path);
	DIR *d = fdopendir(fd);
	if (d == NULL) {
		int e = errno;
		close(fd);
		return qerr_sys(err, e, OP_OPENDIR, path);
	}
	for (;;) {
		errno = 0;
		struct dirent *de = readdir(d);
		if (de == NULL) {
			if (errno == EINTR)
				continue;
			if (errno != 0) {
				qerr_sys(err, errno, OP_READDIR, path);
				goto fail;
			}
			break;
		}
		if (de->d_ino == 0)
			continue; /* deleted, not yet removed from the directory */
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		plan_dent e = {0};
		switch (de->d_type) {
		case DT_DIR:
			e.is_dir = true;
			break;
		case DT_REG:
		case DT_LNK:
		case DT_BLK:
		case DT_CHR:
		case DT_FIFO:
		case DT_SOCK:
			break;
		default: {
			/* The type isn't known: look it up now, as Go does. */
			int r;
			while ((r = fstatat(dirfd(d), de->d_name, &e.info, AT_SYMLINK_NOFOLLOW)) != 0 && errno == EINTR) {
			}
			if (r != 0) {
				if (errno == ENOENT)
					continue; /* it disappeared: as if it never was */
#if defined(__APPLE__)
				if (errno == EBADF)
					continue; /* Go skips these (go.dev/issue/80143) */
#endif
				char *full = xasprintf("%s/%s", path, de->d_name);
				qerr_sys(err, errno, "fstatat", full);
				free(full);
				goto fail;
			}
			e.have_info = true;
			e.is_dir = S_ISDIR(e.info.st_mode);
		}
		}
		e.name = xstrdup(de->d_name);
		vec_push(&ents, e);
	}
	closedir(d);
	*out = ents.v;
	*nout = ents.n;
	return 0;
fail:
	closedir(d);
	dents_free(ents.v, ents.n);
	return -1;
}

typedef struct {
	stoptok *stop;
	plan_sort sort;
	int root;
	const char *rdst, *label;
	plan_visit_fn visit;
	void *arg;
} walker;

static bool emit(walker *w, const char *path, const char *rel, const struct stat *info, const qerr *err)
{
	char *dst = plan_join(w->rdst, rel), *show = plan_join(w->label, rel);
	plan_entry e = {w->root, path, dst, show, rel, info, err};
	bool keep = w->visit(w->arg, &e);
	free(dst);
	free(show);
	return keep;
}

static int canceled(qerr *err) { return qerr_set(err, ECANCELED, "context canceled"); }

/* walk_from visits path, then (for a directory visit kept) everything under
 * it. A directory that can't be listed is visited a second time, with the
 * error. rel is path relative to the walk's top. */
static int walk_from(walker *w, const char *path, const char *rel, const struct stat *info, qerr *err)
{
	if (w->stop && stop_done(w->stop))
		return canceled(err);
	if (!emit(w, path, rel, info, NULL) || !S_ISDIR(info->st_mode))
		return 0;
	plan_dent *ents = NULL;
	size_t n = 0;
	qerr e = {0};
	if (read_dir(path, &ents, &n, &e) != 0) {
		emit(w, path, rel, info, &e);
		return 0;
	}
	plan_sort_entries(w->sort, ents, n);
	int rc = 0;
	for (size_t i = 0; i < n && rc == 0; i++) {
		char *child = plan_join(path, ents[i].name), *crel = plan_join(rel, ents[i].name);
		struct stat st = ents[i].info;
		if (!ents[i].have_info) {
			/* Go's DirEntry.Info: an lstat of parent + "/" + name, now */
			char *full = xasprintf("%s/%s", path, ents[i].name);
			int code = go_lstat(full, &st);
			if (code != 0) {
				qerr_sys(&e, code, "lstat", full);
				emit(w, child, crel, NULL, &e);
				free(full);
				free(child);
				free(crel);
				continue;
			}
			free(full);
		}
		rc = walk_from(w, child, crel, &st, err);
		free(child);
		free(crel);
	}
	dents_free(ents, n);
	return rc;
}

int plan_walk(stoptok *stop, const plan *p, plan_sort sort, plan_visit_fn visit, void *arg, qerr *err)
{
	for (size_t i = 0; i < p->roots.n; i++) {
		const plan_root *r = &p->roots.v[i];
		if (stop && stop_done(stop))
			return canceled(err);
		walker w = {stop, sort, (int)i, r->dst, r->label, visit, arg};
		struct stat st;
		qerr e = {0};
		if (r->kind != PLAN_DIR) {
			int code = go_lstat(r->src, &st);
			if (code != 0)
				qerr_sys(&e, code, "lstat", r->src);
			plan_entry en = {(int)i, r->src, r->dst, r->label, "", code ? NULL : &st, code ? &e : NULL};
			visit(arg, &en);
			continue;
		}
		char *top = NULL;
		if (r->contents)
			top = plan_eval_symlinks(r->src, NULL); /* a trailing slash follows a link to a directory */
		if (top == NULL)
			top = xstrdup(r->src);
		int code = go_lstat(top, &st), rc = 0;
		if (code != 0) {
			qerr_sys(&e, code, "lstat", top);
			emit(&w, top, "", NULL, &e);
		} else {
			rc = walk_from(&w, top, "", &st, err);
		}
		free(top);
		if (rc != 0)
			return rc;
	}
	return 0;
}
