/* test_platform_linux.c: Go's platform_linux_test.go's test (its constants
 * are in fixture.c). Linux only. */
#if defined(__linux__)
#include "fixture.h"

#include "xattr/xattr.h"

#include <unistd.h>

/* linux_xattr_on_symlink_acts_on_link: on Linux src/xattr uses the l calls,
 * so it acts on a symlink itself: listing a link to a file with records gets
 * none of the target's, and a removal through the link leaves the target's
 * alone (spec qclone-v7.3 7.4, 10.17). */
TEST(linux_xattr_on_symlink_acts_on_link)
{
	const char *base = t_tmpdir();
	char *target = P("%s/target-outside.txt", base);
	write_file(target, "target\n", 7);
	write_record(target, NULL);
	char *link_path = P("%s/the-link", base);
	REQUIRE(symlink(target, link_path) == 0, "symlink: %s", strerror(errno));
	strvec names = {0};
	qerr err = {0};
	if (xattr_list(link_path, &names, &err) != 0)
		REQUIRE(xattr_not_supported(&err), "listing the link: %s", err.msg);
	for (size_t i = 0; i < names.n; i++)
		CHECK(!str_has_prefix(names.v[i], CLEANUP_PREFIX),
		      "listing the link got the target's %s: the list call follows the link", names.v[i]);
	xattr_remove(link_path, CLEANUP_PREFIX "v", NULL); /* fails (EPERM) or does nothing; it must not reach the target */
	size_t n = 0;
	uint8_t *v = xattr_get(target, CLEANUP_PREFIX "v", &n, &err);
	CHECK(v != NULL && n > 0, "a removal through the link took the target's record: %s", err.msg);
	free(v);

	/* And a run over a folder holding only the link leaves the target as it was. */
	char *root = P("%s/fx", base);
	mkdir(root, 0755);
	REQUIRE(symlink(target, P("%s/outside-link", root)) == 0);
	char *roots[] = {root};
	cleanup_options opt = {.roots = roots, .nroots = 1, .apply = true, .errors = P("%s/errs.txt", base),
	                       .started = wall_ns()};
	exit_refusal *ref = NULL;
	cleanup *r = cleanup_prepare(&opt, &ref);
	REQUIRE(r != NULL, "prepare refused");
	int code = cleanup_do(r);
	cleanup_free(r);
	CHECK(code == 0, "exit %d, want 0", code);
	for (int i = 0; i < NREC; i++) {
		char *name = P("%s%s", CLEANUP_PREFIX, record_names[i]);
		uint8_t *got = xattr_get(target, name, &n, &err);
		CHECK(got != NULL, "the target lost %s: %s", record_names[i], err.msg);
		free(got);
		free(name);
	}
}
#else
typedef int test_platform_linux_empty; /* an empty file is not ISO C */
#endif
