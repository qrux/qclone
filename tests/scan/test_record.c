/* test_record.c: --record-hashes (spec qclone-9.1 W2), the scan's
 * SCAN_RECORD: a record on every regular file, right for its bytes; nothing
 * else changed; fresh records skipped; stale, foreign, damaged and
 * malformed ones replaced; no record for a file it can't stand behind, and
 * an old one left alone; read-only volumes refused. */
#include "helpers.h"

#include "hashrec/hashrec.h"
#include "xattr/xattr.h"

#include <sys/time.h>
#include <unistd.h>

static const uint8_t file_key[32] = {7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
                                     7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7};

static int64_t mtime_ns(const struct stat *st);

static scan_options rec_opts(const char *out, const char *root)
{
	scan_options o = opts(NULL, out, root, NULL);
	o.mode = SCAN_RECORD;
	return o;
}

static run_out record(const char *out, const char *root) { return run_scan_key(rec_opts(out, root), NULL, file_key); }

static hashrec_keys keys(void)
{
	hashrec_keys k;
	hashrec_derive(file_key, &k);
	return k;
}

/* tag_of is a file's content tag, computed here from its bytes. */
static void tag_of(const char *path, uint8_t tag[32])
{
	hashrec_keys k = keys();
	size_t n = 0;
	uint8_t *b = read_all(path, &n);
	hashrec_hmac(k.content, 32, b, n, tag);
	free(b);
}

/* rec_of reads path's record: the check's result, and the record. */
static hashrec_check rec_of(const char *path, hashrec *r, bool *there)
{
	hashrec_keys k = keys();
	size_t n = 0;
	qerr err = {0};
	uint8_t *v = xattr_get(path, HASHREC_ATTR, &n, &err);
	*there = v != NULL;
	if (v == NULL)
		return HASHREC_MALFORMED;
	hashrec_check c = hashrec_decode(&k, v, n, r);
	free(v);
	return c;
}

/* good: path has a record under the key, right for its bytes, size and
 * time, and fresh. */
static void check_good(const char *path)
{
	hashrec r;
	bool there;
	hashrec_check c = rec_of(path, &r, &there);
	REQUIRE(there, "%s has no record", path_base(path));
	REQUIRE(c == HASHREC_OK, "%s's record is %s", path_base(path), hashrec_check_word(c));
	struct stat st;
	REQUIRE(lstat(path, &st) == 0, "lstat");
	uint8_t want[32];
	tag_of(path, want);
	CHECK(memcmp(r.content, want, 32) == 0, "%s: the tag isn't HMAC(content key, its bytes)", path_base(path));
	CHECK(r.size == st.st_size, "%s: size %lld, want %lld", path_base(path), (long long)r.size, (long long)st.st_size);
	int64_t mt = mtime_ns(&st);
	CHECK(r.mtime == mt, "%s: mtime differs", path_base(path));
	CHECK(hashrec_fresh(&r, st.st_size, mt), "%s: not fresh", path_base(path));
}

static int64_t mtime_ns(const struct stat *st)
{
#if defined(__APPLE__)
	return (int64_t)st->st_mtimespec.tv_sec * NS_S + st->st_mtimespec.tv_nsec;
#else
	return (int64_t)st->st_mtim.tv_sec * NS_S + st->st_mtim.tv_nsec;
#endif
}

static uint8_t *raw_of(const char *path, size_t *n) { return xattr_get(path, HASHREC_ATTR, n, NULL); }

/* A small tree: files of a few sizes, an empty one, a hard link, a symlink
 * and a nested folder. */
static char *tree(void)
{
	const char *base = t_tmpdir();
	char *root = P("%s/tree", base);
	mkdir(root, 0755);
	char *sub = P("%s/sub", root);
	mkdir(sub, 0755);
	write_gen(P("%s/a.bin", root), 1, 3 << 20);
	write_gen(P("%s/b.txt", root), 2, 1000);
	write_gen(P("%s/same.txt", sub), 2, 1000); /* b.txt's bytes */
	write_bytes(P("%s/empty", root), "", 0);
	link(P("%s/b.txt", root), P("%s/b-link.txt", sub));
	symlink("a.bin", P("%s/to-a", root));
	return root;
}

static const char *const tree_files[] = {"a.bin", "b.txt", "sub/same.txt", "empty", "sub/b-link.txt"};

/* sanitize drops what writing a record must change: each change time, the
 * record itself, and ls's "@" for an entry with attributes. */
static char *sanitize(const char *snap)
{
	sbuf b = {0};
	for (const char *p = snap; *p;) {
		if (str_has_prefix(p, " ctime=")) {
			p += 7;
			while (*p == '-' || (*p >= '0' && *p <= '9'))
				p++;
			continue;
		}
		if (str_has_prefix(p, " xattr " HASHREC_ATTR "=")) {
			p += strlen(" xattr " HASHREC_ATTR "=");
			while (*p != 0 && *p != ' ' && *p != '\n')
				p++;
			continue;
		}
		if (*p == '@' && p > snap + 10 && (p[-10] == '-' || p[-10] == 'd' || p[-10] == 'l') &&
		    (p - 10 == snap || p[-11] == '\n')) {
			p++;
			continue;
		}
		sb_addc(&b, *p++);
	}
	return sb_take(&b);
}

/* Every regular file gets a record, right for its bytes; hard links share
 * one; the symlink gets none; and nothing else in the tree changes. */
TEST(record_writes_every_file)
{
	char *root = tree();
	const char *out = t_tmpdir();
	char *before = snapshot(root);
	run_out r = record(out, root);
	REQUIRE(r.s != NULL, "refused: %s", r.ref ? exit_refusal_error(r.ref) : "?");
	CHECK(r.code == EXIT_OK, "exit %d; terminal:\n%s", r.code, r.term);
	for (size_t i = 0; i < QC_LEN(tree_files); i++)
		check_good(P("%s/%s", root, tree_files[i]));
	size_t n = 0;
	uint8_t *a = raw_of(P("%s/b.txt", root), &n), *b = raw_of(P("%s/sub/b-link.txt", root), &n);
	CHECK(a && b && memcmp(a, b, HASHREC_LEN) == 0, "a hard link's names share one record");
	hashrec x, y;
	bool t1, t2;
	rec_of(P("%s/b.txt", root), &x, &t1);
	rec_of(P("%s/sub/same.txt", root), &y, &t2);
	CHECK(memcmp(x.content, y.content, 32) == 0, "the same bytes, the same tag, in two files");
	qerr err = {0};
	CHECK(xattr_get(P("%s/to-a", root), HASHREC_ATTR, &n, &err) == NULL, "the symlink got a record");
	char *after = snapshot(root);
	char *sb = sanitize(before), *sa = sanitize(after);
	char *d = diff_lines(sb, sa);
	CHECK(d[0] == 0, "more changed than the records:\n%s", d);
	CHECK(has_text(r.term, "records: 4 written (4 new, 0 replacing an old one); 0 already fresh"),
	      "terminal:\n%s", r.term);
	run_free(&r);
}

/* D11: a second run reads nothing, and leaves every record as it was. */
TEST(record_fresh_skipped)
{
	char *root = tree();
	run_out r = record(t_tmpdir(), root);
	REQUIRE(r.code == EXIT_OK, "first run: exit %d", r.code);
	run_free(&r);
	size_t n;
	uint8_t *first = raw_of(P("%s/a.bin", root), &n);
	r = record(P("%s", t_tmpdir()), root);
	CHECK(r.code == EXIT_OK, "second run: exit %d", r.code);
	CHECK(has_text(r.term, "records: 0 written (0 new, 0 replacing an old one); 4 already fresh, not read"),
	      "terminal:\n%s", r.term);
	CHECK(has_text(r.term, "0 B read"), "it read something:\n%s", r.term);
	uint8_t *second = raw_of(P("%s/a.bin", root), &n);
	CHECK(first && second && memcmp(first, second, HASHREC_LEN) == 0, "a fresh record was rewritten");
	run_free(&r);
}

static void set_mtime_ns(const char *path, int64_t ns)
{
	struct timeval tv[2];
	tv[0].tv_sec = tv[1].tv_sec = ns / NS_S;
	tv[0].tv_usec = tv[1].tv_usec = (ns % NS_S) / 1000;
	REQUIRE(utimes(path, tv) == 0, "utimes");
}

/* A file edited since its record: read again, and its record replaced. */
TEST(record_stale_replaced)
{
	char *root = tree();
	run_out r = record(t_tmpdir(), root);
	run_free(&r);
	char *b = P("%s/b.txt", root);
	write_gen(b, 99, 2000);
	r = record(t_tmpdir(), root);
	CHECK(r.code == EXIT_OK, "exit %d", r.code);
	check_good(b);
	CHECK(has_text(r.term, "records: 1 written (0 new, 1 replacing an old one); 3 already fresh"), "terminal:\n%s",
	      r.term);
	run_free(&r);
	/* The same size and a restored modification time: "a feel good check"
	 * (D11) can't see it, and the record stays (user error). */
	struct stat st;
	lstat(b, &st);
	int64_t mt = mtime_ns(&st);
	size_t n;
	uint8_t *was = raw_of(b, &n);
	write_gen(b, 100, 2000);
	set_mtime_ns(b, mt / 1000 * 1000);
	r = record(t_tmpdir(), root);
	uint8_t *now = raw_of(b, &n);
	if (mt % 1000 == 0)
		CHECK(was && now && memcmp(was, now, HASHREC_LEN) == 0, "a restored time was noticed");
	run_free(&r);
}

/* Records made under another key, damaged, or malformed: ignored, the file
 * read, and the record replaced. */
TEST(record_foreign_replaced)
{
	char *root = tree();
	run_out r = record(t_tmpdir(), root);
	run_free(&r);
	char *a = P("%s/a.bin", root), *b = P("%s/b.txt", root), *e = P("%s/empty", root);
	/* another key */
	uint8_t other[32];
	memset(other, 9, sizeof other);
	hashrec_keys ko;
	hashrec_derive(other, &ko);
	hashrec h = {.size = 1, .mtime = 1, .hashed = 2};
	uint8_t v[HASHREC_LEN];
	hashrec_encode(&ko, &h, v);
	REQUIRE(xattr_set(a, HASHREC_ATTR, v, sizeof v, NULL) == 0, "set");
	/* damaged: the key's record with a byte changed */
	size_t n;
	uint8_t *bv = raw_of(b, &n);
	bv[20] ^= 1;
	REQUIRE(xattr_set(b, HASHREC_ATTR, bv, n, NULL) == 0, "set");
	/* malformed */
	REQUIRE(xattr_set(e, HASHREC_ATTR, "nope", 4, NULL) == 0, "set");
	r = record(t_tmpdir(), root);
	CHECK(r.code == EXIT_OK, "exit %d", r.code);
	check_good(a);
	check_good(b);
	check_good(e);
	CHECK(has_text(r.term, "records: 3 written (0 new, 3 replacing an old one); 1 already fresh"), "terminal:\n%s",
	      r.term);
	run_free(&r);
}

/* A modification time in the future gets no record (call 6), and an old
 * record is left as it was, with a note. */
TEST(record_future_mtime)
{
	char *root = tree();
	char *b = P("%s/b.txt", root);
	REQUIRE(xattr_set(b, HASHREC_ATTR, "old", 3, NULL) == 0, "set");
	set_mtime_ns(b, wall_ns() + 3600 * NS_S);
	const char *out = t_tmpdir();
	run_out r = record(out, root);
	CHECK(r.code == EXIT_ERRORS, "exit %d", r.code);
	size_t n = 0;
	uint8_t *v = raw_of(b, &n);
	CHECK(v != NULL && n == 3 && memcmp(v, "old", 3) == 0, "the old record changed");
	char *errs = (char *)read_all(P("%s/errors.txt", out), &n);
	CHECK(has_text(errs, "modification time is in the future"), "errors:\n%s", errs);
	CHECK(has_text(errs, "the one it had (malformed) is left as it was"), "errors:\n%s", errs);
	CHECK(has_text(r.term, "1 modified in the future"), "terminal:\n%s", r.term);
	run_free(&r);
}

/* A file that can't be read: no record, the old one left alone. */
TEST(record_unreadable)
{
	if (geteuid() == 0)
		SKIP("root reads anything");
	char *root = tree();
	char *a = P("%s/a.bin", root);
	REQUIRE(xattr_set(a, HASHREC_ATTR, "old", 3, NULL) == 0, "set");
	REQUIRE(chmod(a, 0) == 0, "chmod");
	const char *out = t_tmpdir();
	run_out r = record(out, root);
	CHECK(r.code == EXIT_ERRORS, "exit %d", r.code);
	chmod(a, 0644);
	size_t n = 0;
	uint8_t *v = raw_of(a, &n);
	CHECK(v != NULL && n == 3 && memcmp(v, "old", 3) == 0, "the old record changed");
	CHECK(has_text(r.term, "no record: 1 unreadable"), "terminal:\n%s", r.term);
	run_free(&r);
}

/* A file whose record can't be written (immutable): it's read, and the
 * error file says why. */
TEST(record_write_fails)
{
#if !defined(__APPLE__)
	SKIP("chflags is macOS's");
#else
	char *root = tree();
	char *b = P("%s/b.txt", root);
	REQUIRE(chflags(b, UF_IMMUTABLE) == 0, "chflags");
	const char *out = t_tmpdir();
	run_out r = record(out, root);
	chflags(b, 0);
	CHECK(r.code == EXIT_ERRORS, "exit %d", r.code);
	size_t n = 0;
	CHECK(raw_of(b, &n) == NULL, "an immutable file got a record");
	char *errs = (char *)read_all(P("%s/errors.txt", out), &n);
	CHECK(has_text(errs, "its record couldn't be written"), "errors:\n%s", errs);
	CHECK(has_text(r.term, "1 couldn't be written"), "terminal:\n%s", r.term);
	run_free(&r);
#endif
}

/* A ROOT on a volume mounted read-only is refused (exit 18), before
 * anything is read. */
TEST(record_read_only_refused)
{
	char *root = tree();
	recorder *rec = rec_new(root, NULL);
	rec_set_vol(rec, vol("apfs", false, true, "/"));
	scan_options o = rec_opts(t_tmpdir(), root);
	o.fs = rec_fs(rec);
	run_out r = run_scan_key(o, rec, file_key);
	REQUIRE(r.s == NULL && r.ref != NULL, "not refused");
	CHECK(r.ref->code == EXIT_READONLY, "exit %d", r.ref->code);
	CHECK(has_text(exit_refusal_error(r.ref), "mounted read-only"), "%s", exit_refusal_error(r.ref));
	run_free(&r);
}

/* No noatime rule (call 8): a volume mounted without it is read. */
TEST(record_no_noatime_rule)
{
	char *root = tree();
	recorder *rec = rec_new(root, NULL);
	rec_set_vol(rec, vol("apfs", false, false, "/"));
	scan_options o = rec_opts(t_tmpdir(), root);
	o.fs = rec_fs(rec);
	run_out r = run_scan_key(o, rec, file_key);
	REQUIRE(r.s != NULL, "refused: %s", r.ref ? exit_refusal_error(r.ref) : "?");
	CHECK(r.code == EXIT_OK, "exit %d", r.code);
	check_good(P("%s/a.bin", root));
	run_free(&r);
}

/* A spinning disk's reader: the same records. */
TEST(record_hdd)
{
	char *root = tree();
	scan_options o = rec_opts(t_tmpdir(), root);
	o.medium_src = "hdd";
	run_out r = run_scan_key(o, NULL, file_key);
	CHECK(r.code == EXIT_OK, "exit %d; terminal:\n%s", r.code, r.term);
	for (size_t i = 0; i < QC_LEN(tree_files); i++)
		check_good(P("%s/%s", root, tree_files[i]));
	CHECK(has_text(r.term, "hdd"), "terminal:\n%s", r.term);
	run_free(&r);
}

/* Many files on the SSD reader (the healthy reader's workers), every one
 * recorded right. */
TEST(record_many)
{
	const char *base = t_tmpdir();
	char *root = P("%s/many", base);
	mkdir(root, 0755);
	for (int d = 0; d < 4; d++) {
		mkdir(P("%s/d%d", root, d), 0755);
		for (int i = 0; i < 50; i++)
			write_gen(P("%s/d%d/f%02d", root, d, i), (uint64_t)(d * 100 + i), (size_t)(i * 4099 % 300000 + 1));
	}
	run_out r = record(t_tmpdir(), root);
	CHECK(r.code == EXIT_OK, "exit %d", r.code);
	for (int d = 0; d < 4; d++)
		for (int i = 0; i < 50; i++)
			check_good(P("%s/d%d/f%02d", root, d, i));
	CHECK(has_text(r.term, "records: 200 written"), "terminal:\n%s", r.term);
	run_free(&r);
}
