/* test_records.c: Go's records_test.go: attributes, records, tags and
 * --verify. */
#include "helpers.h"

#include <dirent.h>
#include <glob.h>
#include <unistd.h>

static int64_t ctime_ns(const struct stat *st)
{
#if defined(__APPLE__)
	return (int64_t)st->st_ctimespec.tv_sec * NS_S + st->st_ctimespec.tv_nsec;
#else
	return (int64_t)st->st_ctim.tv_sec * NS_S + st->st_ctim.tv_nsec;
#endif
}

static void snap_walk(const char *p, sbuf *out)
{
	struct stat st;
	if (lstat(p, &st) != 0) {
		t_fail(__FILE__, __LINE__, "lstat %s: %s", p, strerror(errno));
		return;
	}
	sb_printf(out, "%s %o %lld %llu %lld ctime=%lld", p, (unsigned)st.st_mode, (long long)st.st_size,
	          (unsigned long long)st.st_ino, (long long)mtime_of(p), (long long)ctime_ns(&st));
	strvec names = {0};
	xattr_list(p, &names, NULL);
	for (size_t i = 0; i < names.n; i++) {
		size_t n;
		uint8_t *v = xattr_get(p, names.v[i], &n, NULL);
		sb_printf(out, " %s=", names.v[i]);
		for (size_t k = 0; v && k < n; k++)
			sb_printf(out, "%02x", v[k]);
		free(v);
	}
	strvec_free(&names);
	if (S_ISREG(st.st_mode)) {
		size_t n;
		char *data = read_all(p, &n);
		sb_printf(out, " sum=%016llx", (unsigned long long)hash_bytes(data, n));
		free(data);
	}
	sb_addc(out, '\n');
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(p);
		strvec subs = {0};
		struct dirent *de;
		while (d && (de = readdir(d)) != NULL)
			if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0)
				strvec_push(&subs, de->d_name);
		if (d)
			closedir(d);
		for (size_t i = 0; i < subs.n; i++) {
			char *c = jn(p, subs.v[i]);
			snap_walk(c, out);
			free(c);
		}
		strvec_free(&subs);
	}
}

/* attr_snapshot is every entry's type, mode, size, times (but access),
 * attribute names and values, and data under root, for comparing before and
 * after. */
static char *attr_snapshot(const char *root)
{
	sbuf b = {0};
	snap_walk(root, &b);
	return sb_take(&b);
}

/* A source carrying v6.2 records, a Finder tag and an unrelated attribute:
 * the copy gets the tag and the attribute, never a record, and the source is
 * left exactly as it was, records included (spec qclone-v7.3 6.1-6.3,
 * 10.15). */
TEST(no_records_written_or_copied)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"a.bin", (3 << 20) + 7, 0}, {"sub/b.txt", 100, 0}, {"empty", 0, 0});
	const char *ps[] = {"a.bin", "sub/b.txt", "empty", "sub"};
	for (size_t i = 0; i < QC_LEN(ps); i++)
		write_record(jn(src, ps[i]));
	char *red_tag[] = {"Red\n6"};
	size_t red_n;
	uint8_t *red = tag_encode(red_tag, 1, &red_n);
	if (tag_enabled) {
		qerr err = {0};
		REQUIRE(xattr_set(jn(src, "a.bin"), TAG_ATTR, red, red_n, &err) == 0, "%s", err.msg);
	}
	xattr_set(jn(src, "a.bin"), "user.ai.treeflow.test.other", "kept", 4, NULL);
	char *before = attr_snapshot(src);
	copier_options o = opts(jn(base, "e.txt"));
	o.chunk = 64 << 10;
	status_snapshot s = {0};
	RUN(o, &s, slash(src), dst);
	REQUIRE(s.errors == 0 && s.files_done == 3, "done %lld, errors %lld (%s)", (long long)s.files_done,
	        (long long)s.errors, status_str(s.last_error));
	const char *dps[] = {"a.bin", "sub/b.txt", "empty", "sub", "."};
	for (size_t i = 0; i < QC_LEN(dps); i++)
		no_record(jn(dst, dps[i]));
	size_t n;
	uint8_t *v = xattr_get(jn(dst, "a.bin"), "user.ai.treeflow.test.other", &n, NULL);
	CHECK(v != NULL && n == 4 && memcmp(v, "kept", 4) == 0, "the unrelated attribute wasn't copied");
	if (tag_enabled) {
		v = xattr_get(jn(dst, "a.bin"), TAG_ATTR, &n, NULL);
		CHECK(v != NULL && n == red_n && memcmp(v, red, n) == 0, "the Finder tag wasn't copied");
	}
	char *after = attr_snapshot(src);
	CHECK(strcmp(before, after) == 0, "the source changed:\nbefore\n%s\nafter\n%s", before, after);
	same_tree(src, dst);
	glob_t g;
	char *pat = jn(base, "*mismatch*");
	if (glob(pat, 0, NULL, &g) == 0) {
		CHECK(g.gl_pathc == 0, "a mismatch file was made: %s", g.gl_pathv[0]);
		globfree(&g);
	}
	if (glob("*-qclone-mismatch.txt", 0, NULL, &g) == 0) {
		CHECK(g.gl_pathc == 0, "a mismatch file was made here: %s", g.gl_pathv[0]);
		globfree(&g);
	}
}

/* A copy never starts qclone-sign, beside the binary or on PATH (nor
 * smartctl, for a solid-state source). */
TEST(no_signing_helper)
{
	const char *base = t_tmpdir();
	char *bin = jn(base, "bin");
	mkdir(bin, 0755);
	char *marker = jn(base, "started");
	char *fake = xasprintf("#!/bin/sh\ntouch %s\n", marker);
	const char *names[] = {"qclone-sign", "smartctl"};
	for (size_t i = 0; i < QC_LEN(names); i++) {
		char *p = jn(bin, names[i]);
		t_write_file(p, fake, strlen(fake));
		chmod(p, 0755);
	}
	const char *path = getenv("PATH");
	char *np = xasprintf("%s:%s", bin, path ? path : "");
	setenv("PATH", np, 1); /* this test's process only */
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"a.bin", 70000, 0});
	status_snapshot s = {0};
	RUN(opts(jn(base, "e.txt")), &s, slash(src), dst);
	REQUIRE(s.errors == 0 && s.files_done == 1, "done %lld, errors %lld", (long long)s.files_done, (long long)s.errors);
	REQUIRE(!exists(marker), "a helper was started");
}

/* overwrite changes a file's bytes in place, keeping its size and time. */
static void overwrite(const char *path)
{
	int64_t mt = mtime_of(path);
	size_t n;
	char *data = read_all(path, &n);
	for (size_t i = 0; i < n; i++)
		data[i] ^= (char)0xff;
	FILE *f = fopen(path, "r+");
	fwrite(data, 1, n, f);
	fclose(f);
	set_mtime(path, mt);
}

/* The skip rule is size and modification time within 1 s, as in v5,
 * whatever either side carries: a destination file with the same size and
 * time but other bytes is skipped; one of another size is copied (6.2). */
TEST(skip_by_size_and_time)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"same.bin", 5000, 0}, {"other.bin", 5000, 0});
	RUN(opts(jn(base, "e.txt")), NULL, slash(src), dst);
	char *same = jn(dst, "same.bin"), *other = jn(dst, "other.bin");
	int64_t mt = mtime_of(same);
	overwrite(same); /* other bytes, same size, same time */
	write_record(same);
	write_record(jn(src, "same.bin"));
	t_write_file(other, "shorter", 7);
	set_mtime(other, mt);
	size_t wn;
	char *want = read_all(same, &wn);
	status_snapshot s = {0};
	RUN(opts(jn(base, "e2.txt")), &s, slash(src), dst);
	REQUIRE(s.files_skipped == 1 && s.files_done == 1, "skipped %lld, copied %lld; want 1 and 1",
	        (long long)s.files_skipped, (long long)s.files_done);
	size_t gn;
	char *got = read_all(same, &gn);
	CHECK(gn == wn && memcmp(got, want, gn) == 0, "same.bin was copied though its size and time matched");
	CHECK(same_file(other, jn(src, "other.bin")), "other.bin, of another size, wasn't copied");
}

TEST(xattrs_copied)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"sub/f.txt", 10, 0});
	xattr_set(jn(src, "sub/f.txt"), "user.ai.treeflow.test.file", "on a file", 9, NULL);
	xattr_set(jn(src, "sub"), "user.ai.treeflow.test.dir", "on a directory", 14, NULL);
	status_snapshot s = {0};
	RUN(opts(jn(base, "e.txt")), &s, slash(src), dst);
	REQUIRE(s.errors == 0, "%s", status_str(s.last_error));
	size_t n;
	uint8_t *v = xattr_get(jn(dst, "sub/f.txt"), "user.ai.treeflow.test.file", &n, NULL);
	CHECK(v && n == 9 && memcmp(v, "on a file", 9) == 0, "file attribute missing");
	v = xattr_get(jn(dst, "sub"), "user.ai.treeflow.test.dir", &n, NULL);
	CHECK(v && n == 14 && memcmp(v, "on a directory", 14) == 0, "directory attribute missing");
}

static int bad_bin(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	if (str_has_suffix(show, "bad.bin"))
		return bad_drive(ctx, show, off, n, err);
	return 0;
}

TEST(yellow_tags)
{
	if (!tag_enabled)
		SKIP("no Finder tags here");
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"a/ok.txt", 100, 0}, {"a/b/bad.bin", 64 << 10, 0}, {"c/ok.txt", 100, 0}, {"mine/y.txt", 10, 0});
	tag_add(jn(src, "mine/y.txt"), NULL); /* the source's own yellow */
	tag_add(jn(src, "mine"), NULL);
	cp_ranges bad = {0};
	vec_push(&bad, ((cp_span){8192, 4096}));
	copier *e = RUN_WITH(opts(jn(base, "e.txt")), bad_bin, &bad, slash(src), dst);
	status_snapshot s = snap(e);
	REQUIRE(s.files_done == 3 && s.files_failed == 1, "done %lld, failed %lld", (long long)s.files_done,
	        (long long)s.files_failed);
	struct {
		const char *p;
		bool want;
	} cases[] = {
	    {"a/ok.txt", false}, {"c/ok.txt", false}, {"c", false},
	    {"a", true},         {"a/b", true},       {".", true}, /* something in them isn't copied */
	    {"mine", true},      {"mine/y.txt", true},             /* their own */
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		bool got = yellow(jn(dst, cases[i].p));
		CHECK(got == cases[i].want, "%s: yellow %d, want %d", cases[i].p, got, cases[i].want);
	}
	/* With --rescue the file is installed with zeros: it stays yellow, and so
	 * do its folders. A later run that reads it whole takes the tags off. */
	copier_options o = opts(jn(base, "e2.txt"));
	o.rescue = true;
	RUN_WITH(o, bad_bin, &bad, slash(src), dst);
	CHECK(yellow(jn(dst, "a/b/bad.bin")) && yellow(jn(dst, "a/b")), "a rescued file and its folder should stay yellow");
	RUN_WITH(opts(jn(base, "e3.txt")), NULL, NULL, slash(src), dst);
	const char *whole[] = {"a/b/bad.bin", "a/b", "a", "."};
	for (size_t i = 0; i < QC_LEN(whole); i++)
		CHECK(!yellow(jn(dst, whole[i])), "%s still yellow once whole", whole[i]);
}

/* hex_run: s holds 32 or more hex digits in a row. */
static bool hex_run(const char *s, size_t n)
{
	int run = 0;
	for (size_t i = 0; i < n; i++) {
		char c = s[i];
		if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F')) {
			if (++run >= 32)
				return true;
		} else {
			run = 0;
		}
	}
	return false;
}

static void flip_c(void *ctx, const char *show, int part)
{
	(void)ctx;
	if (str_has_suffix(show, "c.bin")) {
		uint8_t b;
		pread(part, &b, 1, 1234);
		b ^= 1;
		pwrite(part, &b, 1, 1234);
	}
}

/* --verify: every file is read back and checked; one whose part changed
 * after it was written isn't installed, and the error file says why. No hash
 * shows up in an attribute, the error file or the display (6.5). */
TEST(verify)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s"), *dst = jn(base, "d");
	MAKE_TREE(src, {"a.bin", 1 << 20, 0}, {"b.bin", 10, 0}, {"c.bin", 300000, 0});
	copier_options o = opts(jn(base, "e.txt"));
	o.verify = true;
	o.chunk = 64 << 10;
	status_snapshot s = {0};
	RUN(o, &s, slash(src), dst);
	REQUIRE(s.verified == 3 && s.errors == 0, "verified %lld, errors %lld (%s)", (long long)s.verified,
	        (long long)s.errors, status_str(s.last_error));
	same_tree(src, dst);

	char *dst2 = jn(base, "d2");
	char *err_path = jn(base, "e2.txt");
	o = opts(err_path);
	o.verify = true;
	copier *e = NEW_ENGINE(o, slash(src), dst2);
	e->before_verify = flip_c;
	run_engine(e, &o, NULL);
	status_snapshot s2 = snap(e);
	REQUIRE(s2.files_done == 2 && s2.files_failed == 1, "done %lld, failed %lld", (long long)s2.files_done,
	        (long long)s2.files_failed);
	REQUIRE(!exists(jn(dst2, "c.bin")), "a part that changed after it was written was installed");
	size_t ln;
	char *log = read_all(err_path, &ln);
	REQUIRE(strstr(log, "--verify") && strstr(log, "c.bin"), "the error file doesn't say why:\n%s", log);
	CHECK(!hex_run(log, ln), "the error file holds something like a hash:\n%s", log);
	const char *ps[] = {"a.bin", "b.bin"};
	for (size_t i = 0; i < QC_LEN(ps); i++) {
		char *p = jn(dst2, ps[i]);
		strvec names = {0};
		xattr_list(p, &names, NULL);
		for (size_t k = 0; k < names.n; k++) {
			size_t n;
			uint8_t *v = xattr_get(p, names.v[k], &n, NULL);
			CHECK(!(v && (hex_run((const char *)v, n) || n == 32)), "%s: attribute %s looks like a hash", ps[i],
			      names.v[k]);
			free(v);
		}
		strvec_free(&names);
	}
}
