/* helpers.c: see helpers.h. */
#include "helpers.h"

#include "extent/extent.h"
#include "tag/tag.h"
#include "ui/ui.h"
#include "xattr/xattr.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "blake3.h"

char *temp_dir(void)
{
	char *tmpl = P("%s/t-XXXXXX", t_tmpdir());
	if (mkdtemp(tmpl) == NULL) {
		t_fail(__FILE__, __LINE__, "mkdtemp: %s", strerror(errno));
		t_stop();
	}
	return tmpl;
}

uint8_t *gen(uint64_t seed, size_t n)
{
	uint8_t *out = xmalloc(n + 8);
	uint64_t x = seed;
	for (size_t i = 0; i < n; i += 8) {
		x += 0x9E3779B97F4A7C15ULL;
		uint64_t z = x;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		z ^= z >> 31;
		for (int k = 0; k < 8; k++)
			out[i + k] = (uint8_t)(z >> (8 * k));
	}
	return out;
}

void write_bytes(const char *path, const void *b, size_t n) { t_write_file(path, b, n); }

void write_gen(const char *path, uint64_t seed, size_t n)
{
	uint8_t *b = gen(seed, n);
	t_write_file(path, b, n);
	free(b);
}

uint8_t *read_all(const char *path, size_t *n) { return (uint8_t *)t_read_file(path, n); }

static int run_quiet(char *const argv[])
{
	char *out = NULL, *err = NULL;
	int rc = t_run(argv, NULL, &out, &err);
	free(out);
	free(err);
	return rc;
}

bool clone_file(const char *src, const char *dst)
{
#if defined(__APPLE__)
	char *argv[] = {"/bin/cp", "-c", (char *)src, (char *)dst, NULL};
#elif defined(__linux__)
	char *argv[] = {"cp", "--reflink=always", (char *)src, (char *)dst, NULL};
#else
	return false;
#endif
	if (run_quiet(argv) != 0) {
		unlink(dst);
		return false;
	}
	return true;
}

static const char *const record_names[] = {"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"};

void write_record(const char *path)
{
	for (size_t i = 0; i < QC_LEN(record_names); i++) {
		char *name = P("%s%s", SCAN_RECORD_PREFIX, record_names[i]);
		char *val = P("record %s", record_names[i]);
		qerr err = {0};
		if (xattr_set(path, name, val, strlen(val), &err) != 0) {
			t_fail(__FILE__, __LINE__, "setting a record: %s", err.msg);
			t_stop();
		}
		free(name);
		free(val);
	}
}

const uint8_t test_key[QAC_KEY_BYTES] = {0x71, 0x63, 0x6c, 0x6f, 0x6e, 0x65, 0x20, 0x73, 0x63, 0x61, 0x6e,
                                         0x20, 0x74, 0x65, 0x73, 0x74, 0x20, 0x6b, 0x65, 0x79, 0x2c, 0x20,
                                         0x6e, 0x6f, 0x74, 0x20, 0x73, 0x65, 0x63, 0x72, 0x65, 0x74};

qac_key *test_qac_key(void)
{
	qac_key *k = qac_key_new(QAC_GOLDILOCKS, test_key, QAC_KERNEL_AUTO);
	REQUIRE(k != NULL);
	return k;
}

scan_hooks hooks_key(void) { return (scan_hooks){.key = test_key}; }

/* --- the fixture ------------------------------------------------------------- */

static char *J(const fixture *fx, const char *rel) { return P("%s/%s", fx->root, rel); }

static void wgen(const fixture *fx, const char *rel, uint64_t seed, size_t n)
{
	char *p = J(fx, rel);
	write_gen(p, seed, n);
	free(p);
}

static void wbytes(const fixture *fx, const char *rel, const uint8_t *b, size_t n)
{
	char *p = J(fx, rel);
	write_bytes(p, b, n);
	free(p);
}

static void link_in(const fixture *fx, const char *a, const char *b)
{
	char *pa = J(fx, a), *pb = J(fx, b);
	if (link(pa, pb) != 0)
		t_fail(__FILE__, __LINE__, "link: %s", strerror(errno));
	free(pa);
	free(pb);
}

static void symlink_in(const fixture *fx, const char *target, const char *rel)
{
	char *p = J(fx, rel);
	if (symlink(target, p) != 0) {
	}
	free(p);
}

fixture *make_fixture(bool lock, void (*extra)(const char *root))
{
	fixture *fx = xcalloc(1, sizeof *fx);
	fx->base = temp_dir();
	fx->root = P("%s/tree", fx->base);
	fx->outside = P("%s/outside", fx->base);
	fx->watched = P("%s/watched", fx->base);
	/* Nested folders three deep; identical files: two, three and five
	 * copies. */
	uint8_t *one = gen(1, 200000);
	wbytes(fx, "a/two1.bin", one, 200000);
	wbytes(fx, "b/c/two2.bin", one, 200000);
	free(one);
	uint8_t *three = gen(2, 70000);
	wbytes(fx, "a/b/c/three1.dat", three, 70000);
	wbytes(fx, "a/three2.dat", three, 70000);
	wbytes(fx, "three3.dat", three, 70000);
	free(three);
	uint8_t *five = gen(3, 1000);
	for (int i = 0; i < 5; i++) {
		char *rel = P("five/f%d.txt", i);
		wbytes(fx, rel, five, 1000);
		free(rel);
	}
	free(five);
	/* Files differing in one byte. */
	uint8_t *d = gen(4, 50000);
	wbytes(fx, "diff/one.bin", d, 50000);
	d[25000] ^= 1;
	wbytes(fx, "diff/two.bin", d, 50000);
	free(d);
	/* A 3 MiB file with a 1 MiB stretch repeated inside it and in another
	 * file: chunk-level duplication whole files miss. */
	size_t mib = 1 << 20;
	uint8_t *stretch = gen(5, mib), *mid = gen(6, mib), *pre = gen(7, 300000);
	uint8_t *big = xmalloc(3 * mib);
	memcpy(big, stretch, mib);
	memcpy(big + mib, mid, mib);
	memcpy(big + 2 * mib, stretch, mib);
	wbytes(fx, "chunky/big.bin", big, 3 * mib);
	uint8_t *other = xmalloc(300000 + mib);
	memcpy(other, pre, 300000);
	memcpy(other + 300000, stretch, mib);
	wbytes(fx, "chunky/other.bin", other, 300000 + mib);
	free(stretch);
	free(mid);
	free(pre);
	free(big);
	free(other);
	/* Empty files, and one under 16 KiB. */
	wbytes(fx, "empty1", NULL, 0);
	wbytes(fx, "a/empty2", NULL, 0);
	wgen(fx, "small.cfg", 8, 9000);
	/* A hard link pair, and a hard-linked file that also has a separate
	 * identical copy (copies 3, inodes 2). */
	wgen(fx, "links/a.bin", 9, 40000);
	link_in(fx, "links/a.bin", "links/b.bin");
	wgen(fx, "links/c.bin", 10, 30000);
	link_in(fx, "links/c.bin", "links/d.bin");
	wgen(fx, "links/e.bin", 10, 30000);
	/* Symlinks: to a file and a folder outside, whose targets are in a
	 * sibling folder the recorder watches; a loop; a dangling one. */
	char *target = P("%s/target.bin", fx->watched);
	write_gen(target, 11, 5000);
	char *inner = P("%s/dir/inner.bin", fx->watched);
	write_gen(inner, 12, 5000);
	free(inner);
	char *sym = J(fx, "sym");
	mkdir(sym, 0755);
	free(sym);
	symlink_in(fx, target, "sym/tofile");
	free(target);
	char *wdir = P("%s/dir", fx->watched);
	symlink_in(fx, wdir, "sym/todir");
	free(wdir);
	symlink_in(fx, "loop2", "sym/loop1");
	symlink_in(fx, "loop1", "sym/loop2");
	symlink_in(fx, "nothing-here", "sym/dangling");
	/* Clones: a full clone pair; an edited clone of a 1 MiB file whose first
	 * 4 KiB were then rewritten; a plain copy of the same 1 MiB file. */
	wgen(fx, "clones/orig.bin", 13, mib);
	wgen(fx, "clones/full-src.bin", 14, 300000);
	char *fs = J(fx, "clones/full-src.bin"), *fc = J(fx, "clones/full-clone.bin");
	char *o = J(fx, "clones/orig.bin"), *e = J(fx, "clones/edited.bin");
	fx->cloned = clone_file(fs, fc) && clone_file(o, e);
	if (fx->cloned) {
		int fd = open(e, O_WRONLY);
		REQUIRE(fd >= 0, "open: %s", strerror(errno));
		uint8_t *g = gen(15, 4096);
		REQUIRE(pwrite(fd, g, 4096, 0) == 4096);
		free(g);
		close(fd);
	}
	free(fs);
	free(fc);
	free(o);
	free(e);
	wgen(fx, "clones/plain-copy.bin", 13, mib);
	/* A FIFO: never opened. */
	fx->fifo = J(fx, "pipe");
	REQUIRE(mkfifo(fx->fifo, 0644) == 0, "mkfifo: %s", strerror(errno));
	/* Records as v6.2 wrote them: two files of different content with the
	 * same record, a folder, and on macOS a symlink's own. */
	wgen(fx, "rec/r1.bin", 16, 20000);
	wgen(fx, "rec/r2.bin", 17, 20000);
	char *r1 = J(fx, "rec/r1.bin"), *r2 = J(fx, "rec/r2.bin"), *rd = J(fx, "rec");
	write_record(r1);
	write_record(r2);
	write_record(rd);
	free(r1);
	free(r2);
	free(rd);
#if defined(__APPLE__)
	symlink_in(fx, "r1.bin", "rec/link");
	char *rl = J(fx, "rec/link");
	write_record(rl);
	free(rl);
#endif
	/* A Finder tag of another color (macOS), and an unrelated user.
	 * attribute. */
	wgen(fx, "tags/red.bin", 18, 1000);
	char *red = J(fx, "tags/red.bin");
	if (tag_enabled) {
		char *tags[] = {"Red\n6"};
		size_t n;
		uint8_t *v = tag_encode(tags, 1, &n);
		xattr_set(red, TAG_ATTR, v, n, NULL);
		free(v);
	}
	xattr_set(red, "user.ai.treeflow.test.other", "left alone", 10, NULL);
	free(red);
	/* A sparse file with a hole. */
	char *sp = J(fx, "sparse.img");
	int fd = open(sp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	REQUIRE(fd >= 0);
	REQUIRE(pwrite(fd, "start", 5, 0) == 5);
	REQUIRE(pwrite(fd, "end", 3, 8 << 20) == 3);
	close(fd);
	free(sp);
	/* A read-only folder, and an unreadable file (one error, no attempt to
	 * change its mode). */
	wgen(fx, "ro/inside.bin", 19, 2000);
	char *ro = J(fx, "ro");
	chmod(ro, 0555);
	free(ro);
	fx->unreadable = J(fx, "secret.bin");
	write_gen(fx->unreadable, 20, 3000);
	chmod(fx->unreadable, 0);
	/* Names: a space, a newline, a tab, an escape, < and &, NFC and NFD,
	 * .CR2, .tar.gz, a dotfile, a 20-character "extension". */
	const char *odd[] = {"with space.txt", "new\nline.txt",   "tab\there.txt",  "esc\x1b[31m.txt",
	                     "lt<amp&.txt",    "caf\xc3\xa9.txt", "cafe\xcc\x81.txt", "IMG_4400.CR2",
	                     "archive.tar.gz", ".bashrc",         "name.abcdefghijklmnopqrst"};
	for (size_t i = 0; i < QC_LEN(odd); i++) {
		char *rel = P("names/%s", odd[i]);
		wgen(fx, rel, 30 + i, 100 + i);
		free(rel);
		strvec_push(&fx->names, odd[i]);
	}
#if defined(__linux__)
	wgen(fx, "names/bad\xfe\xff.bin", 50, 77);
#endif
	char *keep = P("%s/keep", fx->outside);
	write_bytes(keep, "x", 1);
	free(keep);
	if (extra != NULL)
		extra(fx->root);
	if (lock)
		lock_tree(fx->root);
	return fx;
}

/* lock_tree makes everything under root immutable; the test runner undoes
 * it when it removes the temporary folder. */
void lock_tree(const char *root)
{
#if defined(__APPLE__)
	char *argv[] = {"chflags", "-R", "uchg", (char *)root, NULL};
	REQUIRE(run_quiet(argv) == 0, "chflags failed");
#else
	char *argv[] = {"chmod", "-R", "a-w", (char *)root, NULL};
	run_quiet(argv);
#endif
}

/* --- snapshots --------------------------------------------------------------- */

static void quote_into(sbuf *b, const char *s)
{
	sb_addc(b, '"');
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p < 0x20 || *p == '"' || *p == '\\' || *p >= 0x7f)
			sb_printf(b, "\\x%02x", *p);
		else
			sb_addc(b, (char)*p);
	}
	sb_addc(b, '"');
}

static int by_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static strvec names_of(const char *dir)
{
	strvec out = {0};
	DIR *d = opendir(dir);
	if (d == NULL)
		return out;
	struct dirent *de;
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0)
			strvec_push(&out, de->d_name);
	closedir(d);
	if (out.n > 1)
		qsort(out.v, out.n, sizeof *out.v, by_str);
	return out;
}

static int64_t tsn(struct timespec t) { return (int64_t)t.tv_sec * NS_S + t.tv_nsec; }

static void snap(sbuf *b, const char *p)
{
	struct stat st;
	quote_into(b, p);
	if (lstat(p, &st) != 0) {
		sb_printf(b, " error %s\n", strerror(errno));
		return;
	}
#if defined(__APPLE__)
	sb_printf(b, " mode=%o uid=%u gid=%u size=%lld ino=%llu nlink=%u mtime=%lld ctime=%lld birth=%lld flags=%#x",
	          (unsigned)st.st_mode, (unsigned)st.st_uid, (unsigned)st.st_gid, (long long)st.st_size,
	          (unsigned long long)st.st_ino, (unsigned)st.st_nlink, (long long)tsn(st.st_mtimespec),
	          (long long)tsn(st.st_ctimespec), (long long)tsn(st.st_birthtimespec), (unsigned)st.st_flags);
#else
	sb_printf(b, " mode=%o uid=%u gid=%u size=%lld ino=%llu nlink=%u mtime=%lld ctime=%lld", (unsigned)st.st_mode,
	          (unsigned)st.st_uid, (unsigned)st.st_gid, (long long)st.st_size, (unsigned long long)st.st_ino,
	          (unsigned)st.st_nlink, (long long)tsn(st.st_mtim), (long long)tsn(st.st_ctim));
#endif
	if (S_ISLNK(st.st_mode)) {
		char target[4096];
		ssize_t n = readlink(p, target, sizeof target - 1);
		target[n > 0 ? n : 0] = 0;
		sb_add(b, " -> ");
		quote_into(b, target);
	}
	strvec names = {0};
	if (S_ISDIR(st.st_mode)) {
		names = names_of(p);
		sb_add(b, " names=[");
		for (size_t i = 0; i < names.n; i++) {
			if (i)
				sb_addc(b, ' ');
			quote_into(b, names.v[i]);
		}
		sb_addc(b, ']');
	}
	strvec xs = {0};
	if (xattr_list(p, &xs, NULL) == 0)
		for (size_t i = 0; i < xs.n; i++) {
			size_t n = 0;
			uint8_t *v = xattr_get(p, xs.v[i], &n, NULL);
			sb_printf(b, " xattr %s=", xs.v[i]);
			for (size_t k = 0; v && k < n; k++)
				sb_printf(b, "%02x", v[k]);
			free(v);
		}
	strvec_free(&xs);
	if (S_ISREG(st.st_mode) && (st.st_mode & 0400) != 0) {
		int fd = open(p, O_RDONLY | O_NOFOLLOW);
		if (fd >= 0) {
			extent_vec es = {0};
			extent_of(fd, st.st_size, &es, NULL);
			sb_add(b, " extents=");
			for (size_t i = 0; i < es.n; i++)
				sb_printf(b, "[%lld %lld %lld]", (long long)es.v[i].logical, (long long)es.v[i].physical,
				          (long long)es.v[i].length);
			vec_free(&es);
			blake3_hasher h;
			blake3_hasher_init(&h);
			uint8_t *buf = xmalloc(1 << 20);
			ssize_t n;
			off_t off = 0;
			while ((n = pread(fd, buf, 1 << 20, off)) > 0) {
				blake3_hasher_update(&h, buf, (size_t)n);
				off += n;
			}
			free(buf);
			uint8_t sum[32];
			blake3_hasher_finalize(&h, sum, 32);
			sb_add(b, " sum=");
			for (int i = 0; i < 32; i++)
				sb_printf(b, "%02x", sum[i]);
			close(fd);
		}
	}
	sb_addc(b, '\n');
	for (size_t i = 0; i < names.n; i++) {
		char *c = P("%s/%s", p, names.v[i]);
		snap(b, c);
		free(c);
	}
	strvec_free(&names);
}

char *snapshot(const char *root)
{
	sbuf b = {0};
	snap(&b, root);
#if defined(__APPLE__)
	char *argv[] = {"/bin/ls", "-lRea", (char *)root, NULL};
	char *out = NULL;
	if (t_run(argv, NULL, &out, NULL) == 0) {
		sb_add(&b, "acl listing:\n");
		sb_add(&b, out);
	}
	free(out);
#endif
	return sb_take(&b);
}

char *listing(const char *dir)
{
	strvec n = names_of(dir);
	char *s = strvec_join(&n, "\n");
	strvec_free(&n);
	return s;
}

static strvec split_lines(const char *s)
{
	strvec out = {0};
	const char *p = s;
	for (;;) {
		const char *nl = strchr(p, '\n');
		if (nl == NULL) {
			strvec_push(&out, p);
			break;
		}
		char *l = xstrndup(p, (size_t)(nl - p));
		vec_push(&out, l);
		p = nl + 1;
	}
	return out;
}

static bool in_lines(const strvec *v, const char *l)
{
	for (size_t i = 0; i < v->n; i++)
		if (strcmp(v->v[i], l) == 0)
			return true;
	return false;
}

char *diff_lines(const char *a, const char *b)
{
	strvec al = split_lines(a), bl = split_lines(b);
	sbuf d = {0};
	for (size_t i = 0; i < bl.n; i++)
		if (!in_lines(&al, bl.v[i]))
			sb_printf(&d, "+ %s\n", bl.v[i]);
	for (size_t i = 0; i < al.n; i++)
		if (!in_lines(&bl, al.v[i]))
			sb_printf(&d, "- %s\n", al.v[i]);
	strvec_free(&al);
	strvec_free(&bl);
	return sb_take(&d);
}

/* --- the recorder ------------------------------------------------------------ */

typedef struct {
	char *path;
	scan_volume v;
} path_vol;

typedef struct {
	char *path;
	uint64_t dev;
} path_dev;

struct recorder {
	scan_fs fs; /* the recorder's own, handed to the scan */
	scan_fs os;
	pthread_mutex_t mu;
	strvec calls, opened;
	strvec forbid;
	char *inside;
	VEC(path_vol) volumes;
	bool has_vol;
	scan_volume vol;
	VEC(path_dev) devs;
	strvec problems;
};

static void note(recorder *r, const char *op, const char *path)
{
	char *c = P("%s %s", op, path);
	pthread_mutex_lock(&r->mu);
	vec_push(&r->calls, c);
	pthread_mutex_unlock(&r->mu);
}

static void problem(recorder *r, char *msg)
{
	pthread_mutex_lock(&r->mu);
	vec_push(&r->problems, msg);
	pthread_mutex_unlock(&r->mu);
}

#if defined(__linux__)
#define NOATIME_FLAG 0x40000 /* O_NOATIME */
#else
#define NOATIME_FLAG 0 /* macOS has no O_NOATIME */
#endif

static void check(recorder *r, const char *op, const char *path, int flags)
{
	for (size_t i = 0; i < r->forbid.n; i++) {
		const char *f = r->forbid.v[i];
		size_t n = strlen(f);
		if (strcmp(path, f) == 0 || (strncmp(path, f, n) == 0 && path[n] == '/'))
			problem(r, P("%s opened \"%s\", which nothing may open", op, path));
	}
	if ((flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)) != 0 && str_has_prefix(path, r->inside))
		problem(r, P("%s with a write flag (%#x) inside the fixture: \"%s\"", op, flags, path));
	if (NOATIME_FLAG != 0 && (flags & NOATIME_FLAG) != 0)
		problem(r, P("%s with O_NOATIME: \"%s\"", op, path));
}

static int r_lstat(void *ctx, const char *p, struct stat *st, qerr *err)
{
	recorder *r = ctx;
	note(r, "lstat", p);
	int rc = r->os.lstat(r->os.ctx, p, st, err);
	if (rc == 0) {
		pthread_mutex_lock(&r->mu);
		for (size_t i = 0; i < r->devs.n; i++)
			if (strcmp(r->devs.v[i].path, p) == 0)
				st->st_dev = (dev_t)r->devs.v[i].dev;
		pthread_mutex_unlock(&r->mu);
	}
	return rc;
}

static int r_stat(void *ctx, const char *p, struct stat *st, qerr *err)
{
	recorder *r = ctx;
	note(r, "stat", p);
	return r->os.stat(r->os.ctx, p, st, err);
}

static int r_open_dir(void *ctx, const char *p, qerr *err)
{
	recorder *r = ctx;
	char *trimmed = xstrdup(p);
	if (str_has_suffix(trimmed, "/."))
		trimmed[strlen(trimmed) - 2] = 0;
	check(r, "opendir", trimmed, SCAN_DIR_FLAGS);
	free(trimmed);
	note(r, "opendir", p);
	return r->os.open_dir(r->os.ctx, p, err);
}

static int r_open_file(void *ctx, const char *p, int flags, qerr *err)
{
	recorder *r = ctx;
	check(r, "open", p, flags);
	note(r, "open", p);
	pthread_mutex_lock(&r->mu);
	strvec_push(&r->opened, p);
	pthread_mutex_unlock(&r->mu);
	return r->os.open_file(r->os.ctx, p, flags, err);
}

static int r_list_xattr(void *ctx, const char *p, strvec *out, qerr *err)
{
	recorder *r = ctx;
	note(r, "listxattr", p);
	return r->os.list_xattr(r->os.ctx, p, out, err);
}

static int r_statfs(void *ctx, const char *p, scan_volume *out, qerr *err)
{
	recorder *r = ctx;
	note(r, "statfs", p);
	pthread_mutex_lock(&r->mu);
	for (size_t i = 0; i < r->volumes.n; i++) {
		const char *k = r->volumes.v[i].path;
		size_t n = strlen(k);
		if (strcmp(p, k) == 0 || (strncmp(p, k, n) == 0 && p[n] == '/')) {
			*out = r->volumes.v[i].v;
			pthread_mutex_unlock(&r->mu);
			return 0;
		}
	}
	bool has = r->has_vol;
	scan_volume v = r->vol;
	pthread_mutex_unlock(&r->mu);
	if (r->os.statfs(r->os.ctx, p, out, err) != 0)
		return -1;
	if (has)
		*out = v;
	else
		out->no_atime = true; /* the test machine's temporary folder isn't noatime */
	return 0;
}

recorder *rec_new(const char *inside, ...)
{
	recorder *r = xcalloc(1, sizeof *r);
	r->os = scan_os();
	pthread_mutex_init(&r->mu, NULL);
	r->inside = xstrdup(inside);
	va_list ap;
	va_start(ap, inside);
	for (const char *f = va_arg(ap, const char *); f != NULL; f = va_arg(ap, const char *))
		strvec_push(&r->forbid, f);
	va_end(ap);
	r->fs = (scan_fs){
	    .ctx = r,
	    .lstat = r_lstat,
	    .stat = r_stat,
	    .open_dir = r_open_dir,
	    .open_file = r_open_file,
	    .list_xattr = r_list_xattr,
	    .statfs = r_statfs,
	};
	return r;
}

const scan_fs *rec_fs(recorder *r) { return &r->fs; }

void rec_set_vol(recorder *r, scan_volume v)
{
	r->has_vol = true;
	r->vol = v;
}

void rec_add_volume(recorder *r, const char *path, scan_volume v)
{
	path_vol pv = {xstrdup(path), v};
	vec_push(&r->volumes, pv);
}

void rec_add_dev(recorder *r, const char *path, uint64_t dev)
{
	path_dev pd = {xstrdup(path), dev};
	vec_push(&r->devs, pd);
}

int rec_opens(recorder *r, const char *path)
{
	pthread_mutex_lock(&r->mu);
	int n = 0;
	for (size_t i = 0; i < r->opened.n; i++)
		if (strcmp(r->opened.v[i], path) == 0)
			n++;
	pthread_mutex_unlock(&r->mu);
	return n;
}

strvec rec_calls(recorder *r)
{
	strvec out = {0};
	pthread_mutex_lock(&r->mu);
	for (size_t i = 0; i < r->calls.n; i++)
		strvec_push(&out, r->calls.v[i]);
	pthread_mutex_unlock(&r->mu);
	return out;
}

void rec_check(recorder *r)
{
	pthread_mutex_lock(&r->mu);
	for (size_t i = 0; i < r->problems.n; i++)
		t_fail(__FILE__, __LINE__, "%s", r->problems.v[i]);
	strvec_free(&r->problems);
	pthread_mutex_unlock(&r->mu);
}

/* --- options and runs ----------------------------------------------------------- */

scan_volume vol(const char *type, bool no_atime, bool read_only, const char *mount)
{
	scan_volume v = {.no_atime = no_atime, .read_only = read_only};
	snprintf(v.type, sizeof v.type, "%s", type);
	snprintf(v.mount_point, sizeof v.mount_point, "%s", mount ? mount : "");
	v.can_clone = strcmp(type, "apfs") == 0;
	return v;
}

scan_options opts(recorder *rec, const char *out, ...)
{
	VEC(char *) roots = {0};
	va_list ap;
	va_start(ap, out);
	for (const char *r = va_arg(ap, const char *); r != NULL; r = va_arg(ap, const char *))
		vec_push(&roots, xstrdup(r));
	va_end(ap);
	static char *args[] = {"--scan"};
	tuner_config cfg = tuner_default_config();
	cfg.max_readers = 8;
	return (scan_options){
	    .roots = roots.v,
	    .nroots = roots.n,
	    .mode = SCAN_FULL,
	    .errors = P("%s/errors.txt", out),
	    .args = args,
	    .nargs = 1,
	    .started = wall_ns(),
	    .version = "qclone test",
	    .readers = 4,
	    .slow_lane = 4,
	    .queue = 16,
	    .tuner = cfg,
	    .buffer = 4LL << 30,
	    .fs = rec ? rec_fs(rec) : NULL,
	};
}

typedef struct {
	pthread_mutex_t mu;
	sbuf b;
} term_buf;

static void term_write(void *ctx, const char *s, size_t n)
{
	term_buf *t = ctx;
	pthread_mutex_lock(&t->mu);
	sb_addn(&t->b, s, n);
	pthread_mutex_unlock(&t->mu);
}

run_out run_scan(scan_options o, recorder *rec) { return run_scan_key(o, rec, NULL); }

run_out run_scan_key(scan_options o, recorder *rec, const uint8_t *file_key)
{
	run_out out = {0};
	term_buf *t = xcalloc(1, sizeof *t);
	pthread_mutex_init(&t->mu, NULL);
	sb_add(&t->b, "");
	o.term = term_write;
	o.term_ctx = t;
	/* Every scan a test runs cuts under test_key, so runs compare. */
	scan_hooks *h = xcalloc(1, sizeof *h);
	if (o.hooks != NULL)
		*h = *o.hooks;
	if (h->key == NULL)
		h->key = test_key;
	o.hooks = h;
	out.hooks = h;
	out.s = scan_prepare(&o, &out.ref);
	if (out.s != NULL && file_key != NULL)
		scan_record_key(out.s, file_key);
	if (out.s != NULL)
		out.code = scan_run(out.s);
	pthread_mutex_lock(&t->mu);
	out.term = xstrdup(sb_str(&t->b));
	pthread_mutex_unlock(&t->mu);
	out.term_buf = t;
	if (rec != NULL)
		rec_check(rec);
	return out;
}

void run_free(run_out *r)
{
	scan_free(r->s);
	exit_refusal_free(r->ref);
	free(r->term);
	free(r->hooks);
	term_buf *t = r->term_buf;
	if (t != NULL) {
		sb_free(&t->b);
		pthread_mutex_destroy(&t->mu);
		free(t);
	}
	memset(r, 0, sizeof *r);
}

jlines log_lines(const char *path)
{
	jlines out = {0};
	size_t n = 0;
	char *b = t_read_file(path, &n);
	REQUIRE(b != NULL, "can't read the dup log");
	char *p = b;
	while (p < b + n) {
		char *nl = memchr(p, '\n', (size_t)(b + n - p));
		size_t len = nl ? (size_t)(nl - p) : (size_t)(b + n - p);
		if (len > 0) {
			char *err = NULL;
			jv *v = json_parse(p, len, &err);
			if (v == NULL) {
				t_fail(__FILE__, __LINE__, "a line that isn't JSON: %s\n%.*s", err, (int)len, p);
				t_stop();
			}
			out.v = xrealloc(out.v, (out.n + 1) * sizeof *out.v);
			out.v[out.n++] = v;
		}
		p += len + 1;
	}
	free(b);
	return out;
}

void jlines_free(jlines *l)
{
	for (size_t i = 0; i < l->n; i++)
		json_free(l->v[i]);
	free(l->v);
	memset(l, 0, sizeof *l);
}

sim_hdd_profile fast_spinning(void)
{
	sim_hdd_profile p = sim_spinning();
	p.size = 8LL << 30;
	p.scale = 0.01;
	return p;
}

int open_fds(void)
{
#if defined(__linux__)
	const char *dir = "/proc/self/fd";
#else
	const char *dir = "/dev/fd";
#endif
	DIR *d = opendir(dir);
	if (d == NULL)
		return -1;
	int n = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL)
		if (de->d_name[0] != '.')
			n++;
	closedir(d);
	return n;
}

void spin_tree(const char *root, int n)
{
	for (int i = 0; i < n; i++) {
		char *p = P("%s/d%d/f%03d.bin", root, i % 4, i);
		write_gen(p, 100 + (uint64_t)i, 150000 + (size_t)i * 1000);
		free(p);
	}
}
