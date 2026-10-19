/* test_walkfs.c: plan_walkfs over a recording plan_dirfs. Go's plan package
 * has no WalkFS test of its own (the scan's and cleanup's tests cover it
 * through their seams); these check its contract here, where the seam is
 * defined. */
#include "t.h"

#include "plan/internal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

/* A plan_dirfs on the real file system that records each call, and can be
 * told to fail one path, or to open another directory in its place. */
typedef struct {
	strvec calls;
	const char *fail_open, *fail_lstat;
	const char *swap_open, *swap_with;
} recfs;

static int rec_lstat(void *ctx, const char *path, struct stat *st, qerr *err)
{
	recfs *f = ctx;
	char *c = xasprintf("lstat %s", path);
	strvec_push(&f->calls, c);
	free(c);
	if (f->fail_lstat && strcmp(path, f->fail_lstat) == 0)
		return qerr_sys(err, EACCES, "lstat", path);
	if (lstat(path, st) != 0)
		return qerr_sys(err, errno, "lstat", path);
	return 0;
}

static int rec_open_dir(void *ctx, const char *path, qerr *err)
{
	recfs *f = ctx;
	char *c = xasprintf("open %s", path);
	strvec_push(&f->calls, c);
	free(c);
	if (f->fail_open && strcmp(path, f->fail_open) == 0)
		return qerr_sys(err, EACCES, "open", path);
	if (f->swap_open && strcmp(path, f->swap_open) == 0)
		path = f->swap_with;
	int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return qerr_sys(err, errno, "open", path);
	return fd;
}

typedef struct {
	const char *root;
	strvec seen;
	const char *skip; /* relative path whose contents to skip */
} visits;

static bool record(void *arg, const char *path, const struct stat *info, const qerr *err)
{
	visits *v = arg;
	size_t n = strlen(v->root);
	const char *rel = strncmp(path, v->root, n) == 0 ? (path[n] == '/' ? path + n + 1 : path + n) : path;
	char *s = xasprintf("%s%s%s%s", rel[0] ? rel : ".", info ? "" : " (no info)", err ? ": " : "",
	                    err ? err->msg : "");
	strvec_push(&v->seen, s);
	free(s);
	return !(v->skip && strcmp(rel, v->skip) == 0);
}

static const char *fixture(void)
{
	const char *base = t_tmpdir();
	static const char *files[] = {"root/b", "root/a/2", "root/a/1", "root/D", "root/c/x", "other/o"};
	for (size_t i = 0; i < QC_LEN(files); i++) {
		char *p = xasprintf("%s/%s", base, files[i]);
		t_write_file(p, "", 0);
		free(p);
	}
	char *l = xasprintf("%s/root/l", base), *o = xasprintf("%s/other", base);
	REQUIRE(symlink(o, l) == 0);
	free(l);
	free(o);
	return base;
}

static char *joined(strvec *v)
{
	char *s = strvec_join(v, "|");
	strvec_free(v);
	return s;
}

TEST(walkfs_order_and_calls)
{
	const char *base = fixture();
	char *root = xasprintf("%s/root", base);
	recfs f = {0};
	plan_dirfs fs = {&f, rec_lstat, rec_open_dir};
	struct stat st;
	REQUIRE(stat(root, &st) == 0);
	visits v = {root, {0}, NULL};
	CHECK_INT(plan_walkfs(NULL, &fs, root, &st, record, &v, NULL), 0);
	/* byte order, files and folders interleaved; the link is not followed */
	char *got = joined(&v.seen);
	CHECK_STR(got, ".|D|a|a/1|a/2|b|c|c/x|l");
	free(got);
	/* the root is opened through "/." (it may be a link); the rest by name */
	char *calls = joined(&f.calls);
	char *want = xasprintf("open %s/.|lstat %s/D|lstat %s/a|open %s/a|lstat %s/a/1|lstat %s/a/2|lstat %s/b|"
	                       "lstat %s/c|open %s/c|lstat %s/c/x|lstat %s/l",
	                       root, root, root, root, root, root, root, root, root, root, root);
	CHECK_STR(calls, want);
	free(calls);
	free(want);
	free(root);
}

TEST(walkfs_root_through_a_link)
{
	const char *base = fixture();
	char *link = xasprintf("%s/root/l", base);
	recfs f = {0};
	plan_dirfs fs = {&f, rec_lstat, rec_open_dir};
	struct stat st;
	REQUIRE(stat(link, &st) == 0); /* the caller follows the root */
	visits v = {link, {0}, NULL};
	CHECK_INT(plan_walkfs(NULL, &fs, link, &st, record, &v, NULL), 0);
	char *got = joined(&v.seen);
	CHECK_STR(got, ".|o");
	free(got);
	strvec_free(&f.calls);
	free(link);
}

TEST(walkfs_errors_and_skips)
{
	const char *base = fixture();
	char *root = xasprintf("%s/root", base), *a = xasprintf("%s/root/a", base), *b = xasprintf("%s/root/b", base),
	     *c = xasprintf("%s/root/c", base), *other = xasprintf("%s/other", base);
	struct stat st;
	REQUIRE(stat(root, &st) == 0);
	recfs f = {.fail_open = a, .fail_lstat = b, .swap_open = c, .swap_with = other};
	plan_dirfs fs = {&f, rec_lstat, rec_open_dir};
	visits v = {root, {0}, "D"};
	CHECK_INT(plan_walkfs(NULL, &fs, root, &st, record, &v, NULL), 0);
	char *got = joined(&v.seen);
	char et[128];
	char *want = xasprintf(".|D|a|a: open %s: %s|b (no info): lstat %s: %s|c|c: %s|l", a, errno_text(EACCES, et), b,
	                       et, PLAN_ERR_CHANGED);
	CHECK_STR(got, want);
	free(got);
	free(want);
	strvec_free(&f.calls);
	/* skipping a folder's contents never opens it */
	recfs g = {0};
	plan_dirfs gs = {&g, rec_lstat, rec_open_dir};
	visits w = {root, {0}, "a"};
	plan_walkfs(NULL, &gs, root, &st, record, &w, NULL);
	strvec_free(&w.seen);
	for (size_t i = 0; i < g.calls.n; i++)
		CHECK(!(str_has_prefix(g.calls.v[i], "open ") && str_has_suffix(g.calls.v[i], "/root/a")), "opened a");
	strvec_free(&g.calls);
	free(root);
	free(a);
	free(b);
	free(c);
	free(other);
}

static bool cancel_at_a(void *arg, const char *path, const struct stat *info, const qerr *err)
{
	(void)info;
	(void)err;
	if (str_has_suffix(path, "/a"))
		stop_cancel(arg);
	return true;
}

TEST(walkfs_stops_when_cancelled)
{
	const char *base = fixture();
	char *root = xasprintf("%s/root", base);
	struct stat st;
	REQUIRE(stat(root, &st) == 0);
	recfs f = {0};
	plan_dirfs fs = {&f, rec_lstat, rec_open_dir};
	stoptok s;
	stop_init(&s);
	qerr e = {0};
	CHECK_INT(plan_walkfs(&s, &fs, root, &st, cancel_at_a, &s, &e), -1);
	CHECK_STR(e.msg, "context canceled");
	/* it stopped before going on to b */
	for (size_t i = 0; i < f.calls.n; i++)
		CHECK(!str_has_suffix(f.calls.v[i], "/root/b"), "went on: %s", f.calls.v[i]);
	strvec_free(&f.calls);
	stop_destroy(&s);
	free(root);
}
