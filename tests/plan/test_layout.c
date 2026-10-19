/* test_layout.c: the layouts, Finder's order, file system types (Go's
 * layout_test.go). */
#include "t.h"

#include "plan/internal.h"

#include <sys/stat.h>

typedef struct {
	strvec got;
} names_rec;

static bool collect_files(void *arg, const plan_entry *e)
{
	names_rec *r = arg;
	if (e->rel[0] && !S_ISDIR(e->info->st_mode))
		strvec_push(&r->got, e->rel);
	return true;
}

/* walk_names: the files under root, relative to it, in sort's walk order,
 * joined by spaces. The caller's. */
static char *walk_names(const char *root, plan_sort s)
{
	char *src = xasprintf("%s/", root), *dst = xasprintf("%s/../dst", root);
	const char *args[] = {src, dst};
	plan_error *e = NULL;
	plan *p = plan_resolve(args, 2, &e);
	REQUIRE(p != NULL, "%s", e ? e->msg : "?");
	names_rec r = {{0}};
	plan_walk(NULL, p, s, collect_files, &r, NULL);
	char *out = strvec_join(&r.got, " ");
	strvec_free(&r.got);
	plan_free(p);
	free(src);
	free(dst);
	return out;
}

/* The spec's example (v6.2 5.9.4), and Finder's order for the same tree. */
TEST(layouts)
{
	char *root = xasprintf("%s/root", t_tmpdir());
	static const char *files[] = {".hidden", "README", "Z.txt", "b/x", "b/y", "c.txt"};
	for (size_t i = 0; i < QC_LEN(files); i++) {
		char *f = xasprintf("%s/%s", root, files[i]);
		t_write_file(f, "", 0);
		free(f);
	}
	char *got = walk_names(root, PLAN_SORT_BYTES);
	CHECK_STR(got, ".hidden README Z.txt b/x b/y c.txt");
	free(got);
	/* Finder: the folder's own files first, case ignored, then b/. */
	got = walk_names(root, PLAN_SORT_FINDER);
	CHECK_STR(got, ".hidden c.txt README Z.txt b/x b/y");
	free(got);
	free(root);
}

TEST(finder_order_numbers)
{
	const char *names[] = {"IMG_10.jpg", "img_2.jpg", "IMG_1.jpg", "IMG_100.jpg", "IMG_9.JPG"};
	size_t order[QC_LEN(names)];
	plan_finder_order(names, QC_LEN(names), order);
	strvec got = {0};
	for (size_t i = 0; i < QC_LEN(names); i++)
		strvec_push(&got, names[order[i]]);
	char *s = strvec_join(&got, " ");
	CHECK_STR(s, "IMG_1.jpg img_2.jpg IMG_9.JPG IMG_10.jpg IMG_100.jpg");
	free(s);
	strvec_free(&got);
	CHECK(plan_less_finder("IMG_2", "img_10") && !plan_less_finder("b", "A") && plan_less_finder("a", "B"),
	      "plan_less_finder");
}

/* Not in the Go test: lessFinder's tie breaks, and equal names keeping
 * their input order. */
TEST(less_finder_ties)
{
	CHECK(plan_less_finder("a", "ab"), "shorter first");
	CHECK(plan_less_finder("A", "a"), "bytes break a tie");
	CHECK(!plan_less_finder("a", "A"));
	CHECK(plan_less_finder("x01", "x1"), "same value, same rest: bytes break the tie");
	CHECK(plan_less_finder("x2y", "x02z"), "digits by value, then the rest");
	CHECK(plan_less_finder("éa", "Éb"), "non-ASCII letters fold");
	const char *same[] = {"dup", "dup", "dup"};
	size_t order[3];
	plan_finder_order(same, 3, order);
	CHECK(order[0] == 0 && order[1] == 1 && order[2] == 2, "equal names keep their order");
	plan_finder_order(NULL, 0, NULL);
}

TEST(default_layout)
{
	static const struct {
		const char *fs;
		plan_layout want;
	} cases[] = {{"apfs", PLAN_LAYOUT_FINDER}, {"hfs", PLAN_LAYOUT_FINDER}, {"ext4", PLAN_LAYOUT_UNIX},
	             {"xfs", PLAN_LAYOUT_UNIX},    {"btrfs", PLAN_LAYOUT_UNIX},   {"exfat", PLAN_LAYOUT_UNIX}};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		plan_layout got = plan_default_layout(cases[i].fs);
		CHECK(got == cases[i].want, "%s: %s, want %s", cases[i].fs, plan_layout_string(got),
		      plan_layout_string(cases[i].want));
	}
#if defined(__APPLE__)
	char fs[PLAN_FSTYPE_MAX];
	plan_fstype(t_tmpdir(), fs);
	if (strcmp(fs, "apfs") != 0)
		t_logf("temp folder is on \"%s\"", fs);
	CHECK(fs[0] != 0, "a type for the temp folder");
	plan_fstype("/nonexistent-qclone/x", fs);
	CHECK_STR(fs, "");
#endif
	static const struct {
		const char *in;
		plan_layout want;
	} parse[] = {{"finder", PLAN_LAYOUT_FINDER}, {"unix", PLAN_LAYOUT_UNIX}};
	for (size_t i = 0; i < QC_LEN(parse); i++) {
		plan_layout l;
		qerr e = {0};
		int r = plan_parse_layout(parse[i].in, &l, &e);
		CHECK(r == 0 && l == parse[i].want && strcmp(plan_layout_string(l), parse[i].in) == 0,
		      "plan_parse_layout(\"%s\") = %d, %s", parse[i].in, (int)l, e.msg);
	}
	plan_layout l;
	qerr e = {0};
	CHECK(plan_parse_layout("dfs", &l, &e) != 0, "plan_parse_layout took dfs");
	CHECK_STR(e.msg, "--layout must be finder or unix, not \"dfs\"");
	CHECK(plan_layout_sort(PLAN_LAYOUT_FINDER) == PLAN_SORT_FINDER);
	CHECK(plan_layout_sort(PLAN_LAYOUT_UNIX) == PLAN_SORT_BYTES);
}
