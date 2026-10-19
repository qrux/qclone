/* test_plan.c: plan_resolve, its refusals, plan_under and plan_walk (Go's
 * plan_test.go, then checks of the C port's own: the exact refusal texts,
 * Under through links, Go's EvalSymlinks, the --order error's quoting). */
#include "t.h"

#include "plan/internal.h"

#include <sys/stat.h>
#include <unistd.h>

static char *j(const char *base, const char *rel) { return xasprintf("%s/%s", base, rel); }

static void mkfile(const char *base, const char *rel)
{
	char *p = j(base, rel);
	t_write_file(p, rel, strlen(rel));
	free(p);
}

/* tree: source/a.txt, source/sub/b.txt, other/c.txt, lone.txt, and link ->
 * source, in the test's temporary folder. */
static const char *tree(void)
{
	const char *base = t_tmpdir();
	static const char *files[] = {"source/a.txt", "source/sub/b.txt", "other/c.txt", "lone.txt"};
	for (size_t i = 0; i < QC_LEN(files); i++)
		mkfile(base, files[i]);
	char *l = j(base, "link");
	REQUIRE(symlink("source", l) == 0, "symlink: %s", strerror(errno));
	free(l);
	return base;
}

/* rel is path relative to base (they test with filepath.Rel). */
static const char *rel_to(const char *base, const char *path)
{
	size_t n = strlen(base);
	if (strncmp(path, base, n) == 0 && path[n] == '/')
		return path + n + 1;
	if (strcmp(path, base) == 0)
		return ".";
	return path;
}

static plan *resolve2(const char *a, const char *b, plan_error **err)
{
	const char *args[] = {a, b};
	return plan_resolve(args, 2, err);
}

TEST(directory_versus_contents)
{
	const char *base = tree();
	char *dst = j(base, "dst");
	static const struct {
		const char *arg, *want_dst;
		bool contents;
		const char *label;
	} cases[] = {
	    {"source", "dst/source", false, "source"},
	    {"source/", "dst", true, ""},
	    {"source/.", "dst", true, ""},
	    {"lone.txt", "dst/lone.txt", false, "lone.txt"},
	    {"link", "dst/link", false, "link"},
	    {"link/", "dst", true, ""},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		char *arg = j(base, cases[i].arg);
		plan_error *e = NULL;
		plan *p = resolve2(arg, dst, &e);
		REQUIRE(p != NULL, "%s: %s", cases[i].arg, e ? e->msg : "?");
		const plan_root *r = &p->roots.v[0];
		const char *got = rel_to(base, r->dst);
		if (strcmp(got, cases[i].want_dst) != 0 || r->contents != cases[i].contents ||
		    strcmp(r->label, cases[i].label) != 0)
			t_fail(__FILE__, __LINE__, "%s -> dst %s contents %d label \"%s\"; want %s %d \"%s\"", cases[i].arg,
			       got, r->contents, r->label, cases[i].want_dst, cases[i].contents, cases[i].label);
		CHECK_STR(r->arg, arg);
		plan_free(p);
		free(arg);
	}
	char *link = j(base, "link");
	plan *p = resolve2(link, dst, NULL);
	REQUIRE(p != NULL);
	CHECK(p->roots.v[0].kind == PLAN_SYMLINK, "a link without a trailing slash should be copied as a link");
	plan_free(p);
	free(link);
	free(dst);
}

TEST(current_directory_is_contents)
{
	const char *base = tree();
	char *src = j(base, "source"), *dst = j(base, "dst");
	REQUIRE(chdir(src) == 0);
	plan_error *e = NULL;
	plan *p = resolve2(".", dst, &e);
	REQUIRE(p != NULL, "%s", e ? e->msg : "?");
	CHECK(p->roots.v[0].contents, "\".\" should copy contents");
	plan_free(p);
	free(src);
	free(dst);
}

/* The arguments of each refusal case, with base put in front of each
 * relative one; NULL ends a case. */
typedef struct {
	const char *args[4];
	plan_err_kind kind;
	const char *msg;
	const char *named; /* what the refusal names, "|"-joined */
} refusal_case;

static const refusal_case refusals[] = {
    {{"source"}, PLAN_ERR_USAGE, "need at least one source and a destination", ""}, /* no destination */
    {{"missing", "dst"}, PLAN_ERR_SOURCE, "source 1 doesn't exist", "source 1"},      /* no such source */
    {{"lone.txt/", "dst"}, PLAN_ERR_SOURCE, "source 1 ends in / but isn't a folder",
     "source 1"},                                                                      /* trailing slash on a file */
    {{"source", "source/inside"}, PLAN_ERR_NESTED, "the destination is inside source 1", "source 1"}, /* into itself */
    {{"source/", "source"}, PLAN_ERR_NESTED, "the destination is inside source 1",
     "source 1"}, /* contents into itself */
    {{"link/", "source/x"}, PLAN_ERR_NESTED, "the destination is inside source 1",
     "source 1"}, /* into itself through a link */
    {{"source", "lone.txt"}, PLAN_ERR_NOT_DIR, "the destination exists and isn't a folder",
     "the destination"}, /* destination is a file */
    {{"lone.txt", "other/../lone.txt", "dst"}, PLAN_ERR_COLLIDE,
     "sources 1 and 2 would both be copied to the same place", "source 1|source 2"}, /* two files, same name */
    {{"source", "SOURCE/backup"}, PLAN_ERR_NESTED, "the destination is inside source 1",
     "source 1"}, /* into itself, other case (APFS ignores case) */
    {{"source/sub/", "source"}, PLAN_ERR_NESTED, "source 1 is inside the destination",
     "source 1"},                                                                       /* contents source inside its destination */
    {{"lone.txt", ""}, PLAN_ERR_NESTED, "source 1 would be copied onto itself", "source 1"}, /* a file onto itself ("" is base) */
};

static size_t build_args(const char *base, const refusal_case *c, char **args)
{
	size_t n = 0;
	for (; n < QC_LEN(c->args) && c->args[n]; n++)
		args[n] = c->args[n][0] ? j(base, c->args[n]) : xstrdup(base);
	return n;
}

TEST(refusals)
{
	const char *base = tree();
	for (size_t i = 0; i < QC_LEN(refusals); i++) {
		char *args[4];
		size_t n = build_args(base, &refusals[i], args);
		plan *p = plan_resolve((const char *const *)args, n, NULL);
		CHECK(p == NULL, "case %zu (%s ...) succeeded; want an error", i, refusals[i].args[0]);
		plan_free(p);
		for (size_t k = 0; k < n; k++)
			free(args[k]);
	}
}

/* Not in the Go test: each refusal's kind, message and named arguments, as
 * plan.go words them (they go to stderr, and the kind picks the exit). */
TEST(refusal_texts)
{
	const char *base = tree();
	for (size_t i = 0; i < QC_LEN(refusals); i++) {
		const refusal_case *c = &refusals[i];
		char *args[4];
		size_t n = build_args(base, c, args);
		plan_error *e = NULL;
		plan *p = plan_resolve((const char *const *)args, n, &e);
		REQUIRE(p == NULL && e != NULL, "case %zu", i);
		CHECK_INT(e->kind, c->kind);
		CHECK_STR(e->msg, c->msg);
		strvec w = {0};
		for (size_t k = 0; k < e->n_named; k++)
			strvec_push(&w, e->named[k].what);
		char *named = strvec_join(&w, "|");
		CHECK_STR(named, c->named);
		/* a source is named by its path as typed; the destination, cleaned */
		for (size_t k = 0; k < e->n_named; k++) {
			int sn = 0;
			if (sscanf(e->named[k].what, "source %d", &sn) == 1)
				CHECK_STR(e->named[k].path, args[sn - 1]);
			else
				CHECK_STR(e->named[k].path, args[n - 1]);
		}
		free(named);
		strvec_free(&w);
		plan_error_free(e);
		for (size_t k = 0; k < n; k++)
			free(args[k]);
	}
	/* an empty source is a usage error, named by position only */
	char *dst = j(base, "dst");
	const char *args[] = {"", dst};
	plan_error *e = NULL;
	CHECK(plan_resolve(args, 2, &e) == NULL);
	REQUIRE(e != NULL);
	CHECK_INT(e->kind, PLAN_ERR_USAGE);
	CHECK_STR(e->msg, "source 1 is empty");
	CHECK_INT(e->n_named, 0);
	CHECK_STR(plan_err_kind_text(e->kind), "bad arguments");
	plan_error_free(e);
	/* a dangling link is a source that can't be looked at (checkInside stats it) */
	char *dangle = j(base, "dangle");
	REQUIRE(symlink("nowhere", dangle) == 0);
	const char *args2[] = {dangle, dst};
	CHECK(plan_resolve(args2, 2, &e) == NULL);
	REQUIRE(e != NULL);
	CHECK_INT(e->kind, PLAN_ERR_SOURCE);
	CHECK_STR(e->msg, "source 1 can't be looked at: no such file or directory");
	plan_error_free(e);
	free(dangle);
	free(dst);
}

TEST(overlap_detected)
{
	const char *base = tree();
	char *s = j(base, "source/"), *o = j(base, "other/"), *d = j(base, "dst");
	const char *a1[] = {s, o, d};
	plan_error *e = NULL;
	plan *p = plan_resolve(a1, 3, &e);
	REQUIRE(p != NULL, "%s", e ? e->msg : "?");
	CHECK(p->overlap, "two contents copies into one destination overlap");
	plan_free(p);
	free(s);
	free(o);
	s = j(base, "source");
	o = j(base, "other");
	const char *a2[] = {s, o, d};
	p = plan_resolve(a2, 3, NULL);
	REQUIRE(p != NULL);
	CHECK(!p->overlap, "dst/source and dst/other do not overlap");
	plan_free(p);
	free(s);
	free(o);
	free(d);
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

typedef struct {
	const char *dst;
	strvec got;
} collect;

static bool collect_dst_show(void *arg, const plan_entry *e)
{
	collect *c = arg;
	if (e->err) {
		t_fail(__FILE__, __LINE__, "walk error at %s: %s", e->src, e->err->msg);
		t_stop();
	}
	char *s = xasprintf("%s (%s)", rel_to(c->dst, e->dst), e->show);
	strvec_push(&c->got, s);
	free(s);
	return true;
}

TEST(walk_multiple_roots)
{
	const char *base = tree();
	char *dst = j(base, "dst"), *s = j(base, "source"), *o = j(base, "other/"), *l = j(base, "lone.txt");
	const char *args[] = {s, o, l, dst};
	plan_error *e = NULL;
	plan *p = plan_resolve(args, 4, &e);
	REQUIRE(p != NULL, "%s", e ? e->msg : "?");
	collect c = {dst, {0}};
	CHECK_INT(plan_walk(NULL, p, PLAN_SORT_BYTES, collect_dst_show, &c, NULL), 0);
	qsort(c.got.v, c.got.n, sizeof *c.got.v, cmp_str);
	char *got = strvec_join(&c.got, "|");
	CHECK_STR(got, ". ()|c.txt (c.txt)|lone.txt (lone.txt)|source (source)|source/a.txt (source/a.txt)|"
	               "source/sub (source/sub)|source/sub/b.txt (source/sub/b.txt)");
	free(got);
	strvec_free(&c.got);
	plan_free(p);
	free(dst);
	free(s);
	free(o);
	free(l);
}

static bool count_regular(void *arg, const plan_entry *e)
{
	if (e->err == NULL && S_ISREG(e->info->st_mode))
		(*(int *)arg)++;
	return true;
}

TEST(walk_follows_link_with_slash)
{
	const char *base = tree();
	char *l = j(base, "link/"), *d = j(base, "dst");
	plan *p = resolve2(l, d, NULL);
	REQUIRE(p != NULL);
	int n = 0;
	plan_walk(NULL, p, PLAN_SORT_BYTES, count_regular, &n, NULL);
	CHECK(n == 2, "found %d files through link/, want 2", n);
	plan_free(p);
	free(l);
	free(d);
}

typedef struct {
	int errs, files;
} tally;

static bool count_errs_files(void *arg, const plan_entry *e)
{
	tally *t = arg;
	if (e->err)
		t->errs++;
	else if (S_ISREG(e->info->st_mode))
		t->files++;
	return true;
}

TEST(walk_reports_unreadable_directory)
{
	if (geteuid() == 0)
		SKIP("root reads everything");
	const char *base = tree();
	char *locked = j(base, "source/sub");
	chmod(locked, 0);
	char *s = j(base, "source"), *d = j(base, "dst");
	plan *p = resolve2(s, d, NULL);
	REQUIRE(p != NULL);
	tally t = {0, 0};
	plan_walk(NULL, p, PLAN_SORT_BYTES, count_errs_files, &t, NULL);
	chmod(locked, 0755);
	CHECK(t.errs == 1 && t.files == 1, "errors %d files %d; want 1 and 1", t.errs, t.files);
	plan_free(p);
	free(locked);
	free(s);
	free(d);
}

static bool collect_rel(void *arg, const plan_entry *e)
{
	sbuf *b = arg;
	if (e->rel[0])
		sb_add(b, e->rel);
	return true;
}

TEST(walk_orders)
{
	const char *tmp = t_tmpdir();
	const char *names[] = {"base/c", "base/a", "base/b"};
	for (size_t i = 0; i < QC_LEN(names); i++) {
		char *f = j(tmp, names[i]);
		t_write_file(f, "", 0);
		free(f);
	}
	char *src = j(tmp, "base/"), *dst = j(tmp, "other/dst");
	plan *p = resolve2(src, dst, NULL);
	REQUIRE(p != NULL);
	sbuf b = {0};
	plan_walk(NULL, p, PLAN_SORT_BYTES, collect_rel, &b, NULL);
	CHECK_STR(sb_str(&b), "abc");
	sb_reset(&b);
	plan_walk(NULL, p, PLAN_SORT_DIRENT, collect_rel, &b, NULL);
	CHECK(b.n == 3, "unsorted walk = \"%s\", want all three in any order", sb_str(&b));
	sb_free(&b);
	static const struct {
		const char *in;
		plan_order want;
	} orders[] = {{"hash", PLAN_ORDER_HASH}, {"dfs", PLAN_ORDER_DFS}, {"dirent", PLAN_ORDER_DIRENT}};
	for (size_t i = 0; i < QC_LEN(orders); i++) {
		plan_order o;
		qerr e = {0};
		int r = plan_parse_order(orders[i].in, &o, &e);
		CHECK(r == 0 && o == orders[i].want && strcmp(plan_order_string(o), orders[i].in) == 0,
		      "plan_parse_order(\"%s\") = %d, %s", orders[i].in, (int)o, e.msg);
	}
	plan_order o;
	qerr e = {0};
	CHECK(plan_parse_order("random", &o, &e) != 0, "plan_parse_order accepted an unknown order");
	CHECK_STR(e.msg, "--order must be hash, dfs or dirent, not \"random\"");
	plan_free(p);
	free(src);
	free(dst);
}

/* --- the C port's own checks ------------------------------------------------- */

/* --order's refusal quotes the value as Go's %q does; --layout's doesn't. */
TEST(order_and_layout_errors_quote_as_go)
{
	plan_order o;
	qerr e = {0};
	CHECK(plan_parse_order("a\"b\\c\n\t\x01\xff" "é\xe2\x80\x8b", &o, &e) != 0);
	CHECK_STR(e.msg, "--order must be hash, dfs or dirent, not \"a\\\"b\\\\c\\n\\t\\x01\\xffé\\u200b\"");
	plan_layout l;
	CHECK(plan_parse_layout("d\"fs", &l, &e) != 0);
	CHECK_STR(e.msg, "--layout must be finder or unix, not \"d\"fs\"");
}

TEST(errno_text_is_gos)
{
	char b[128];
	CHECK_STR(plan_errno_text(ENOENT, b), "no such file or directory");
	CHECK_STR(plan_errno_text(EACCES, b), "permission denied");
	CHECK_STR(plan_errno_text(ENOTDIR, b), "not a directory");
	CHECK_STR(plan_errno_text(ELOOP, b), "too many levels of symbolic links");
	CHECK_STR(plan_errno_text(99999, b), "errno 99999");
}

TEST(under_by_identity_and_links)
{
	const char *base = tree();
	char *src = j(base, "source");
	struct stat target;
	REQUIRE(stat(src, &target) == 0);
	char *p;
	CHECK(plan_under(p = j(base, "source/sub/b.txt"), &target), "a file inside");
	free(p);
	CHECK(plan_under(src, &target), "the folder itself");
	CHECK(plan_under(p = j(base, "source/not/yet/made"), &target), "a path not made yet");
	free(p);
	CHECK(!plan_under(p = j(base, "other/c.txt"), &target), "a sibling");
	free(p);
	CHECK(plan_under(p = j(base, "link/sub"), &target), "through a link to it");
	free(p);
	/* a link elsewhere to a folder inside target, reached from outside */
	char *out = j(base, "other/in"), *in = j(base, "source/sub");
	REQUIRE(symlink(in, out) == 0);
	CHECK(plan_under(p = j(base, "other/in/new"), &target), "a link into target, from outside");
	free(p);
	/* relative paths are made absolute from the working directory */
	REQUIRE(chdir(base) == 0);
	CHECK(plan_under("source/sub", &target), "relative");
	CHECK(!plan_under("other", &target), "relative sibling");
	free(out);
	free(in);
	free(src);
}

/* $PWD with a link in it names the current directory as written: Go's
 * filepath.Abs uses it, so plan_under walks up ancestors only that spelling
 * has. Here other/in -> source/sub, and the working directory is
 * other/in/x: as written it is under other; as the kernel has it
 * (source/sub/x), it isn't. */
TEST(under_uses_pwd_as_written)
{
	const char *base = tree();
	char *in = j(base, "other/in"), *sub = j(base, "source/sub"), *x = j(base, "source/sub/x"),
	     *wd = j(base, "other/in/x"), *other = j(base, "other");
	REQUIRE(symlink(sub, in) == 0);
	REQUIRE(mkdir(x, 0755) == 0);
	REQUIRE(chdir(wd) == 0);
	struct stat target;
	REQUIRE(stat(other, &target) == 0);
	setenv("PWD", wd, 1);
	CHECK(plan_under(".", &target), "$PWD as written is under other");
	setenv("PWD", "/nonexistent-qclone", 1);
	CHECK(!plan_under(".", &target), "getcwd's spelling isn't under other");
	free(in);
	free(sub);
	free(x);
	free(wd);
	free(other);
}

TEST(eval_symlinks_matches_go)
{
	const char *base = tree();
	REQUIRE(chdir(base) == 0);
	qerr e = {0};
	char *r;
	CHECK_STR(r = plan_eval_symlinks("link", &e), "source"); /* relative stays relative */
	free(r);
	CHECK_STR(r = plan_eval_symlinks("link/sub/../a.txt", &e), "source/a.txt");
	free(r);
	CHECK_STR(r = plan_eval_symlinks("./other//c.txt", &e), "other/c.txt");
	free(r);
	CHECK_STR(r = plan_eval_symlinks("..", &e), "..");
	free(r);
	char *abs = j(base, "link/sub");
	char *want = j(base, "source/sub");
	CHECK_STR(r = plan_eval_symlinks(abs, &e), want);
	free(r);
	free(abs);
	free(want);
	/* a chain, and a link to an absolute path */
	char *src = j(base, "source");
	REQUIRE(symlink("link", "link2") == 0);
	REQUIRE(symlink(src, "abs") == 0);
	CHECK_STR(r = plan_eval_symlinks("link2/a.txt", &e), "source/a.txt");
	free(r);
	CHECK_STR(r = plan_eval_symlinks("abs/sub", &e), want = j(base, "source/sub"));
	free(r);
	free(want);
	/* failures */
	CHECK(plan_eval_symlinks("missing/x", &e) == NULL);
	CHECK(str_has_prefix(e.msg, "lstat missing: "), "%s", e.msg);
	CHECK_INT(e.code, ENOENT);
	CHECK(plan_eval_symlinks("lone.txt/x", &e) == NULL);
	CHECK_INT(e.code, ENOTDIR);
	CHECK_STR(e.msg, "not a directory");
	REQUIRE(symlink("loop", "loop") == 0);
	CHECK(plan_eval_symlinks("loop", &e) == NULL);
	CHECK_STR(e.msg, "EvalSymlinks: too many links");
	free(src);
}

static bool stop_after_first(void *arg, const plan_entry *e)
{
	(void)e;
	stop_cancel(arg);
	return true;
}

TEST(walk_stops_when_cancelled)
{
	const char *base = tree();
	char *s = j(base, "source"), *d = j(base, "dst");
	plan *p = resolve2(s, d, NULL);
	REQUIRE(p != NULL);
	stoptok st;
	stop_init(&st);
	qerr e = {0};
	CHECK_INT(plan_walk(&st, p, PLAN_SORT_BYTES, stop_after_first, &st, &e), -1);
	CHECK_INT(e.code, ECANCELED);
	CHECK_STR(e.msg, "context canceled");
	stop_destroy(&st);
	plan_free(p);
	free(s);
	free(d);
}

typedef struct {
	strvec seen;
	bool skip_sub;
} seen_rec;

static bool record_entry(void *arg, const plan_entry *e)
{
	seen_rec *r = arg;
	char *s = xasprintf("%d:%s:%s:%s:%s", e->root, e->rel, e->show, e->info ? "i" : "-", e->err ? e->err->msg : "");
	strvec_push(&r->seen, s);
	free(s);
	return !(r->skip_sub && strcmp(e->rel, "sub") == 0);
}

/* A file root and a missing contents root, Entry's fields, and a skipped
 * folder. */
TEST(walk_entry_fields)
{
	const char *base = tree();
	char *s = j(base, "source/"), *l = j(base, "lone.txt"), *d = j(base, "dst");
	const char *args[] = {s, l, d};
	plan *p = plan_resolve(args, 3, NULL);
	REQUIRE(p != NULL);
	seen_rec r = {{0}, true};
	plan_walk(NULL, p, PLAN_SORT_BYTES, record_entry, &r, NULL);
	char *got = strvec_join(&r.seen, "|");
	CHECK_STR(got, "0:::i:|0:a.txt:a.txt:i:|0:sub:sub:i:|1::lone.txt:i:");
	free(got);
	strvec_free(&r.seen);
	/* a file root that vanished after resolving: visited with the error */
	REQUIRE(unlink(l) == 0);
	plan_walk(NULL, p, PLAN_SORT_BYTES, record_entry, &r, NULL);
	char *want = xasprintf("1::lone.txt:-:lstat %s: ", l);
	CHECK(str_has_prefix(r.seen.v[r.seen.n - 1], want), "%s", r.seen.v[r.seen.n - 1]);
	free(want);
	strvec_free(&r.seen);
	plan_free(p);
	free(s);
	free(l);
	free(d);
}

TEST(existing_finds_nearest_folder)
{
	const char *base = tree();
	char *p = j(base, "source/new/deeper"), *want = j(base, "source"), *got = plan_existing(p);
	CHECK_STR(got, want);
	free(got);
	got = plan_existing(want);
	CHECK_STR(got, want);
	free(got);
	got = plan_existing("/");
	CHECK_STR(got, "/");
	free(got);
	free(p);
	free(want);
}

TEST(to_lower_as_go)
{
	char *s;
	CHECK_STR(s = plan_to_lower("ABC/Def"), "abc/def");
	free(s);
	CHECK_STR(s = plan_to_lower("ÀÉÎ ΣΑΣ ДОК İ Ａ"), "àéî σασ док i ａ");
	free(s);
	CHECK_STR(s = plan_to_lower("A\xffZ"), "a\xef\xbf\xbdz"); /* strings.Map: invalid byte -> U+FFFD */
	free(s);
}
