/* test_xattr.c: xattr_test.go. */
#include "t.h"

#include "xattr/xattr.h"

#include <unistd.h>

/* ours keeps the names that start with prefix, joined by commas. */
static char *ours(const strvec *names, const char *prefix)
{
	sbuf b = {0};
	for (size_t i = 0; i < names->n; i++) {
		if (!str_has_prefix(names->v[i], prefix))
			continue;
		if (b.n)
			sb_addc(&b, ',');
		sb_add(&b, names->v[i]);
	}
	return sb_take(&b);
}

static bool not_small(const char *name, void *ctx)
{
	(void)ctx;
	return strcmp(name, "user.ai.treeflow.test.small") != 0;
}

TEST(set_get_list_remove_copy)
{
	const char *dir = t_tmpdir();
	char *a = path_join(dir, "a"), *b = path_join(dir, "b");
	t_write_file(a, "x", 1);
	t_write_file(b, "y", 1);
	size_t bign = 10000; /* past xattr_get's first buffer */
	char *big = xmalloc(bign);
	for (size_t i = 0; i < bign; i++)
		big[i] = (char)('0' + i % 10);
	qerr err;
	REQUIRE(xattr_set(a, "user.ai.treeflow.test.big", big, bign, &err) == 0, "%s", err.msg);
	REQUIRE(xattr_set(a, "user.ai.treeflow.test.small", "hi", 2, &err) == 0, "%s", err.msg);
	size_t n = 0;
	uint8_t *v = xattr_get(a, "user.ai.treeflow.test.big", &n, &err);
	REQUIRE(v != NULL && n == bign && memcmp(v, big, n) == 0, "big: %zu bytes, %s", n, v ? "" : err.msg);
	free(v);
	v = xattr_get(a, "user.ai.treeflow.test.none", &n, &err);
	REQUIRE(v == NULL && xattr_is_missing(&err), "missing: %s", v ? "found" : err.msg);
	strvec names = {0};
	REQUIRE(xattr_list(a, &names, &err) == 0, "%s", err.msg);
	char *got = ours(&names, "user.ai.treeflow.test.");
	CHECK_STR(got, "user.ai.treeflow.test.big,user.ai.treeflow.test.small");
	free(got);
	strvec_free(&names);
	REQUIRE(xattr_copy(a, b, not_small, NULL, &err) == 0, "%s", err.msg);
	v = xattr_get(b, "user.ai.treeflow.test.big", &n, &err);
	CHECK(v != NULL && n == bign && memcmp(v, big, n) == 0, "big not copied");
	free(v);
	v = xattr_get(b, "user.ai.treeflow.test.small", &n, &err);
	CHECK(v == NULL && xattr_is_missing(&err), "small copied though left out");
	free(v);
	REQUIRE(xattr_remove(a, "user.ai.treeflow.test.small", &err) == 0, "%s", err.msg);
	REQUIRE(xattr_remove(a, "user.ai.treeflow.test.small", &err) == 0, "removing twice: %s", err.msg);
	/* Directories carry them too. */
	REQUIRE(xattr_set(dir, "user.ai.treeflow.test.dir", "d", 1, &err) == 0, "%s", err.msg);
	free(big);
	free(a);
	free(b);
}

/* A symlink's own attributes, never its target's: on Linux through the l
 * calls, on macOS through XATTR_NOFOLLOW (spec qclone-v7.3 7.4, 10.17). */
TEST(symlink_not_followed)
{
	const char *dir = t_tmpdir();
	char *f = path_join(dir, "target"), *link = path_join(dir, "link");
	t_write_file(f, "x", 1);
	qerr err;
	if (xattr_set(f, "user.qrux.revfs.v", "1", 1, &err) != 0)
		SKIP("no extended attributes here: %s", err.msg);
	REQUIRE(symlink(f, link) == 0, "%s", strerror(errno));
	strvec names = {0};
	if (xattr_list(link, &names, &err) != 0)
		REQUIRE(xattr_not_supported(&err), "%s", err.msg);
	for (size_t i = 0; i < names.n; i++)
		REQUIRE(strcmp(names.v[i], "user.qrux.revfs.v") != 0, "listing the link listed its target's attributes");
	strvec_free(&names);
	size_t n;
	uint8_t *v = xattr_get(link, "user.qrux.revfs.v", &n, &err);
	REQUIRE(v == NULL, "reading the link read its target's attribute");
	xattr_remove(link, "user.qrux.revfs.v", NULL);
	v = xattr_get(f, "user.qrux.revfs.v", &n, &err);
	REQUIRE(v != NULL && n == 1 && v[0] == '1', "removing from the link removed the target's attribute");
	free(v);
	free(f);
	free(link);
}
