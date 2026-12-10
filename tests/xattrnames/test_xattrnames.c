/* test_xattrnames.c: xattrnames_test.go. */
#include "t.h"

#include "xattr/xattr.h"
#include "xattrnames/xattrnames.h"

#include <dirent.h>
#include <unistd.h>

TEST(lists_names_not_following_links)
{
	const char *dir = t_tmpdir();
	char *f = path_join(dir, "f"), *link = path_join(dir, "link");
	t_write_file(f, "x", 1);
	qerr err;
	if (xattr_set(f, "user.ai.treeflow.test.b", "1", 1, &err) != 0)
		SKIP("no extended attributes here: %s", err.msg);
	xattr_set(f, "user.ai.treeflow.test.a", "2", 1, NULL);
	strvec names = {0};
	REQUIRE(xattrnames_list(f, &names, &err) == 0, "%s", err.msg);
	sbuf ours = {0};
	for (size_t i = 0; i < names.n; i++) {
		if (str_has_prefix(names.v[i], "user.ai.treeflow.test.")) {
			if (ours.n)
				sb_addc(&ours, ',');
			sb_add(&ours, names.v[i]);
		}
	}
	CHECK_STR(sb_str(&ours), "user.ai.treeflow.test.a,user.ai.treeflow.test.b");
	sb_free(&ours);
	REQUIRE(symlink(f, link) == 0, "%s", strerror(errno));
	REQUIRE(xattrnames_list(link, &names, &err) == 0, "%s", err.msg);
	for (size_t i = 0; i < names.n; i++)
		REQUIRE(!str_has_prefix(names.v[i], "user.ai.treeflow.test."), "a symlink's names include its target's %s",
		        names.v[i]);
	strvec_free(&names);
	free(f);
	free(link);
}

/* The module only lists: no get, set or remove, in its C. (Go parsed its
 * imports with go/parser; here each #include line must be on a short list,
 * and xattr's own header, the C counterpart of importing
 * qclone/internal/xattr, is not on it.) */
TEST(only_lists)
{
	char *src = path_join(t_repo(), "src/xattrnames");
	DIR *d = opendir(src);
	REQUIRE(d != NULL, "%s: %s", src, strerror(errno));
	static const char *const bad[] = {"getxattr", "setxattr", "removexattr", "SYS_lgetxattr", "SYS_lsetxattr",
	                                  "SYS_lremovexattr", "SYS_getxattr", "SYS_setxattr", "SYS_removexattr",
	                                  "Getxattr", "Setxattr", "Removexattr", "xattr/xattr.h"};
	static const char *const allowed[] = {"<errno.h>", "<stdlib.h>", "<string.h>", "<sys/xattr.h>",
	                                      "\"base/base.h\"", "\"xattrnames/xattrnames.h\"",
	                                      "\"xattrnames/internal.h\""};
	int files = 0;
	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		if (!str_has_suffix(e->d_name, ".c") && !str_has_suffix(e->d_name, ".h"))
			continue;
		files++;
		char *p = path_join(src, e->d_name);
		char *text = t_read_file(p, NULL);
		REQUIRE(text != NULL, "%s", p);
		for (size_t i = 0; i < QC_LEN(bad); i++)
			CHECK(strstr(text, bad[i]) == NULL, "%s mentions %s", e->d_name, bad[i]);
		for (char *line = text; line != NULL && *line;) {
			char *nl = strchr(line, '\n');
			if (nl)
				*nl = 0;
			if (str_has_prefix(line, "#include")) {
				char *what = line + strlen("#include");
				while (*what == ' ' || *what == '\t')
					what++;
				bool ok = false;
				for (size_t i = 0; i < QC_LEN(allowed); i++)
					ok = ok || strcmp(what, allowed[i]) == 0;
				CHECK(ok, "%s includes %s", e->d_name, what);
			}
			line = nl ? nl + 1 : NULL;
		}
		free(text);
		free(p);
	}
	closedir(d);
	CHECK(files >= 4, "found %d source files", files);
	free(src);
}
