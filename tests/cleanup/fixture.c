/* fixture.c: see fixture.h (Go's fixture_test.go, and the constants and
 * helpers of platform_darwin_test.go and platform_linux_test.go). */
#include "fixture.h"

#include "tag/tag.h"
#include "ui/ui.h"
#include "xattr/xattr.h"

#include "blake3.h"

#include <dirent.h>
#include <fcntl.h>
#include <regex.h>
#include <unistd.h>

const char *const record_names[NREC] = {"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"};

#if defined(__APPLE__)
const bool link_records = true, finder_tags = true, immutable_ok = true;
const uint32_t uf_immutable = 0x2; /* UF_IMMUTABLE, what chflags uchg sets */
const char *const platform_name = "macOS";
#else
const bool link_records = false, finder_tags = false, immutable_ok = false;
const uint32_t uf_immutable = 0;
const char *const platform_name = "Linux";
#endif

int name_slot(const char *s)
{
	for (int i = 0; i < NREC; i++)
		if (strcmp(s, record_names[i]) == 0)
			return i;
	return strcmp(s, OTHER_NAMES) == 0 ? NREC : -1;
}

void set_attr(const char *path, const char *name, const char *value)
{
	qerr err = {0};
	if (xattr_set(path, name, value, strlen(value), &err) != 0) {
		if (xattr_not_supported(&err))
			SKIP("the temporary folder's file system has no extended attributes");
		char *b = path_base(path);
		REQUIRE(false, "setting %s on %s: %s", name, b, err.msg);
	}
}

void write_record(const char *path, ...)
{
	va_list ap;
	va_start(ap, path);
	const char *n = va_arg(ap, const char *);
	if (n == NULL) {
		for (int i = 0; i < NREC; i++) {
			char *name = P("%s%s", CLEANUP_PREFIX, record_names[i]);
			char *v = P("v62-%s", record_names[i]);
			set_attr(path, name, v);
			free(name);
			free(v);
		}
	}
	for (; n != NULL; n = va_arg(ap, const char *)) {
		char *name = P("%s%s", CLEANUP_PREFIX, n);
		char *v = P("v62-%s", n);
		set_attr(path, name, v);
		free(name);
		free(v);
	}
	va_end(ap);
}

void write_file(const char *path, const void *data, size_t n) { t_write_file(path, data, n); }

const char *const fixture_names[] = {"alpha.txt",    "bravo.bin",    "empty-file",  "folder-rec",  "charlie.txt",
                                     "deeper-folder", "delta.txt",   "hardlink-one", "hardlink-two", "link-rec",
                                     "locked.txt",   "outside-link", "partial.txt", "tagged.txt",  "target-outside"};
const size_t n_fixture_names = QC_LEN(fixture_names);

void lock(const char *path)
{
#if defined(__APPLE__)
	struct stat st;
	REQUIRE(lstat(path, &st) == 0, "lstat: %s", strerror(errno));
	REQUIRE(chflags(path, st.st_flags | UF_IMMUTABLE) == 0, "chflags uchg: %s", strerror(errno));
#else
	(void)path;
	REQUIRE(false, "no uchg on Linux");
#endif
}

fixture *build_fixture(bool with_locked)
{
	char *tmpl = P("%s/case-XXXXXX", t_tmpdir());
	REQUIRE(mkdtemp(tmpl) != NULL, "mkdtemp: %s", strerror(errno));
	fixture *f = xcalloc(1, sizeof *f);
	f->base = tmpl;
	f->root = P("%s/fx", f->base);
	f->outside = P("%s/outside", f->base);
	f->target = P("%s/target-outside.txt", f->outside);
	const char *r = f->root;
	write_file(f->target, "outside\n", 8);
	write_record(f->target, NULL);

	write_file(P("%s/alpha.txt", r), "alpha\n", 6);
	sbuf bravo = {0};
	for (int i = 0; i < 4096; i++)
		sb_add(&bravo, "bravo-0123456789");
	write_file(P("%s/bravo.bin", r), bravo.s, bravo.n);
	sb_free(&bravo);
	write_file(P("%s/empty-file", r), "", 0);
	write_file(P("%s/folder-rec/charlie.txt", r), "charlie\n", 8);
	write_file(P("%s/folder-rec/deeper-folder/delta.txt", r), "delta\n", 6);
	write_file(P("%s/hardlink-one", r), "hard link\n", 10);
	write_file(P("%s/partial.txt", r), "partial\n", 8);
	write_file(P("%s/tagged.txt", r), "tagged\n", 7);
	const char *with[] = {"", "alpha.txt", "bravo.bin", "folder-rec", "folder-rec/charlie.txt", "hardlink-one"};
	for (size_t i = 0; i < QC_LEN(with); i++) {
		char *p = with[i][0] ? P("%s/%s", r, with[i]) : xstrdup(r);
		write_record(p, NULL);
		free(p);
	}
	REQUIRE(link(P("%s/hardlink-one", r), P("%s/folder-rec/hardlink-two", r)) == 0, "link: %s", strerror(errno));
	REQUIRE(symlink("alpha.txt", P("%s/link-rec", r)) == 0, "symlink: %s", strerror(errno));
	if (link_records)
		write_record(P("%s/link-rec", r), NULL); /* the link's own: xattr_set doesn't follow */
	REQUIRE(symlink("../outside/target-outside.txt", P("%s/outside-link", r)) == 0, "symlink: %s", strerror(errno));
	char *p = P("%s/partial.txt", r);
	write_record(p, "v", "sha256", NULL);
	set_attr(p, CLEANUP_PREFIX "extra-name", "x"); /* ours, but not one of the eight */
	set_attr(p, "user.qrux.revfsx", "not ours");   /* no dot after revfs */
	set_attr(p, "user.qrux.revfs", "not ours");    /* the prefix needs its final dot */
	set_attr(p, "user.QRUX.revfs.v", "not ours");  /* the match is case-sensitive */
	set_attr(P("%s/tagged.txt", r), "user.other.note", "keep me");
	if (finder_tags) {
		char *red[] = {"Red\n6"};
		size_t n;
		uint8_t *v = tag_encode(red, 1, &n);
		qerr err = {0};
		REQUIRE(xattr_set(P("%s/tagged.txt", r), TAG_ATTR, v, n, &err) == 0, "tag: %s", err.msg);
		free(v);
	}
	if (with_locked && immutable_ok) {
		f->locked = P("%s/locked.txt", r);
		write_file(f->locked, "locked\n", 7);
		write_record(f->locked, NULL);
		lock(f->locked);
	}
	return f;
}

/* --- walking a tree, as Go's filepath.WalkDir ------------------------------ */

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* read_names is a folder's names, sorted byte by byte. */
static strvec read_names(const char *dir)
{
	strvec out = {0};
	DIR *d = opendir(dir);
	REQUIRE(d != NULL, "opendir: %s", strerror(errno));
	struct dirent *de;
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") != 0 && strcmp(de->d_name, "..") != 0)
			strvec_push(&out, de->d_name);
	closedir(d);
	if (out.n > 1)
		qsort(out.v, out.n, sizeof *out.v, by_name);
	return out;
}

typedef void (*walk_fn)(const char *top, const char *path, const struct stat *st, void *ctx);

/* walk_tree calls fn on path and then, for a folder, on everything under it,
 * lexically, never following a link. */
static void walk_tree(const char *top, const char *path, walk_fn fn, void *ctx)
{
	struct stat st;
	REQUIRE(lstat(path, &st) == 0, "lstat: %s", strerror(errno));
	fn(top, path, &st, ctx);
	if (!S_ISDIR(st.st_mode))
		return;
	strvec names = read_names(path);
	for (size_t i = 0; i < names.n; i++) {
		char *c = P("%s/%s", path, names.v[i]);
		walk_tree(top, c, fn, ctx);
		free(c);
	}
	strvec_free(&names);
}

static char *rel_of(const char *top, const char *path)
{
	if (strcmp(top, path) == 0)
		return xstrdup(".");
	return xstrdup(path + strlen(top) + 1);
}

/* --- the snapshot ------------------------------------------------------------ */

static void stat_fields(const struct stat *st, entry *e)
{
#if defined(__APPLE__)
	e->mtime = st->st_mtimespec.tv_sec * NS_S + st->st_mtimespec.tv_nsec;
	e->ctime = st->st_ctimespec.tv_sec * NS_S + st->st_ctimespec.tv_nsec;
	e->atime = st->st_atimespec.tv_sec * NS_S + st->st_atimespec.tv_nsec;
	e->birth = st->st_birthtimespec.tv_sec * NS_S + st->st_birthtimespec.tv_nsec;
	e->flags = st->st_flags;
#else
	e->mtime = st->st_mtim.tv_sec * NS_S + st->st_mtim.tv_nsec;
	e->ctime = st->st_ctim.tv_sec * NS_S + st->st_ctim.tv_nsec;
	e->atime = st->st_atim.tv_sec * NS_S + st->st_atim.tv_nsec;
	e->birth = 0;
	e->flags = 0;
#endif
}

static void snap_one(const char *top, const char *p, const struct stat *st, void *ctx)
{
	snapshot *s = ctx;
	entry e = {0};
	stat_fields(st, &e);
	e.mode = (uint32_t)st->st_mode;
	e.uid = st->st_uid;
	e.gid = st->st_gid;
	e.size = st->st_size;
	e.ino = (uint64_t)st->st_ino;
	e.nlink = (uint64_t)st->st_nlink;
	e.target = xstrdup("");
	if (S_ISDIR(st->st_mode)) {
		e.typ = "dir";
		e.names = read_names(p);
	} else if (S_ISREG(st->st_mode)) {
		e.typ = "file";
		int fd = open(p, O_RDONLY);
		REQUIRE(fd >= 0, "open: %s", strerror(errno));
		blake3_hasher h;
		blake3_hasher_init(&h);
		char buf[65536];
		ssize_t n;
		while ((n = read(fd, buf, sizeof buf)) > 0)
			blake3_hasher_update(&h, buf, (size_t)n);
		REQUIRE(n == 0, "read: %s", strerror(errno));
		close(fd);
		uint8_t sum[32];
		blake3_hasher_finalize(&h, sum, 32);
		for (int i = 0; i < 32; i++)
			snprintf(e.sum + 2 * i, 3, "%02x", sum[i]);
	} else if (S_ISLNK(st->st_mode)) {
		e.typ = "link";
		char buf[4096];
		ssize_t n = readlink(p, buf, sizeof buf - 1);
		REQUIRE(n >= 0, "readlink: %s", strerror(errno));
		buf[n] = 0;
		free(e.target);
		e.target = xstrdup(buf);
	} else {
		e.typ = "other";
	}
	strvec names = {0};
	qerr err = {0};
	if (xattr_list(p, &names, &err) != 0)
		REQUIRE(xattr_not_supported(&err), "listing attributes: %s", err.msg);
	for (size_t i = 0; i < names.n; i++) {
		size_t n;
		uint8_t *v = xattr_get(p, names.v[i], &n, &err);
		REQUIRE(v != NULL, "%s: %s", names.v[i], err.msg);
		sbuf hex = {0};
		for (size_t k = 0; k < n; k++)
			sb_printf(&hex, "%02x", v[k]);
		xpair x = {xstrdup(names.v[i]), xstrdup(sb_str(&hex))};
		vec_push(&e.xattrs, x);
		sb_free(&hex);
		free(v);
	}
	strvec_free(&names);
	e.rel = rel_of(top, p);
	vec_push(s, e);
}

static int by_rel(const void *a, const void *b) { return strcmp(((const entry *)a)->rel, ((const entry *)b)->rel); }

snapshot take_snapshot(const char *top)
{
	snapshot s = {0};
	walk_tree(top, top, snap_one, &s);
	if (s.n > 1)
		qsort(s.v, s.n, sizeof *s.v, by_rel);
	return s;
}

snapshot without_records(const snapshot *s, const char *keep)
{
	snapshot out = {0};
	for (size_t i = 0; i < s->n; i++) {
		entry e = s->v[i]; /* shares its strings with s: tests let both go together */
		e.xattrs.v = NULL;
		e.xattrs.n = e.xattrs.cap = 0;
		for (size_t k = 0; k < s->v[i].xattrs.n; k++) {
			xpair x = s->v[i].xattrs.v[k];
			if (!str_has_prefix(x.name, CLEANUP_PREFIX) || (keep != NULL && strcmp(keep, e.rel) == 0))
				vec_push(&e.xattrs, x);
		}
		vec_push(&out, e);
	}
	return out;
}

const entry *snapshot_find(const snapshot *s, const char *rel)
{
	for (size_t i = 0; i < s->n; i++)
		if (strcmp(s->v[i].rel, rel) == 0)
			return &s->v[i];
	return NULL;
}

char *entry_line(const entry *e, bool ignore_ctime)
{
	sbuf b = {0};
	sb_printf(&b, "%s mode=%o uid=%u gid=%u size=%lld ino=%llu nlink=%llu mtime=%lld ctime=", e->typ, e->mode, e->uid,
	          e->gid, (long long)e->size, (unsigned long long)e->ino, (unsigned long long)e->nlink,
	          (long long)e->mtime);
	if (ignore_ctime)
		sb_add(&b, "-");
	else
		sb_printf(&b, "%lld", (long long)e->ctime);
	sb_printf(&b, " birth=%lld flags=%#x target=\"%s\" names=[", (long long)e->birth, e->flags, e->target);
	for (size_t i = 0; i < e->names.n; i++)
		sb_printf(&b, "%s\"%s\"", i ? " " : "", e->names.v[i]);
	sb_add(&b, "] xattrs=[");
	for (size_t i = 0; i < e->xattrs.n; i++)
		sb_printf(&b, "%s%s=%s", i ? " " : "", e->xattrs.v[i].name, e->xattrs.v[i].hex);
	sb_printf(&b, "] sum=%s", e->sum);
	return sb_take(&b);
}

void same_snapshot(const char *what, const snapshot *want, const snapshot *got, bool ignore_ctime)
{
	/* Both are sorted by rel: merge them. */
	size_t i = 0, j = 0;
	while (i < want->n || j < got->n) {
		int c = i == want->n ? 1 : j == got->n ? -1 : strcmp(want->v[i].rel, got->v[j].rel);
		if (c < 0) {
			CHECK(false, "%s: %s is gone", what, want->v[i].rel);
			i++;
		} else if (c > 0) {
			CHECK(false, "%s: %s is new", what, got->v[j].rel);
			j++;
		} else {
			char *w = entry_line(&want->v[i], ignore_ctime), *g = entry_line(&got->v[j], ignore_ctime);
			CHECK(strcmp(w, g) == 0, "%s: %s changed:\n  was %s\n  now %s", what, want->v[i].rel, w, g);
			free(w);
			free(g);
			i++;
			j++;
		}
	}
}

static void list_one(const char *top, const char *p, const struct stat *st, void *ctx) { strvec_push(ctx, p); }

strvec listing(const char *dir)
{
	strvec out = {0};
	walk_tree(dir, dir, list_one, &out);
	return out;
}

void same_listing(const char *what, const strvec *before, const strvec *after)
{
	char *b = strvec_join(before, "\n"), *a = strvec_join(after, "\n");
	CHECK(strcmp(b, a) == 0, "%s: the listing changed:\n  before %s\n  after  %s", what, b, a);
	free(b);
	free(a);
}

/* --- the slow count ------------------------------------------------------------ */

typedef struct {
	counts *c;
	VEC(uint64_t) seen; /* dev, ino pairs */
} count_state;

static void count_one(const char *top, const char *p, const struct stat *st, void *ctx)
{
	count_state *cs = ctx;
	counts *c = cs->c;
	int kind = 0;
	if (S_ISDIR(st->st_mode)) {
		kind = 2;
	} else if (S_ISREG(st->st_mode)) {
		kind = 1;
		for (size_t i = 0; i < cs->seen.n; i += 2)
			if (cs->seen.v[i] == (uint64_t)st->st_dev && cs->seen.v[i + 1] == (uint64_t)st->st_ino)
				return;
		vec_push(&cs->seen, (uint64_t)st->st_dev);
		vec_push(&cs->seen, (uint64_t)st->st_ino);
	} else if (S_ISLNK(st->st_mode)) {
		kind = 3;
	} else {
		return;
	}
	char *rel = rel_of(top, p);
	c->entries++;
	strvec_push(&c->order, rel);
	free(rel);
	strvec names = {0};
	xattr_list(p, &names, NULL);
	int n = 0;
	for (size_t i = 0; i < names.n; i++) {
		if (!str_has_prefix(names.v[i], CLEANUP_PREFIX))
			continue;
		n++;
		int slot = name_slot(names.v[i] + strlen(CLEANUP_PREFIX));
		c->by_name[slot >= 0 && slot < NREC ? slot : NREC]++;
	}
	strvec_free(&names);
	vec_push(&c->records, n);
	if (n > 0) {
		c->attrs += n;
		c->with_records++;
		switch (kind) {
		case 1:
			c->files++;
			break;
		case 2:
			c->dirs++;
			break;
		case 3:
			c->links++;
			break;
		}
	}
}

counts ref_counts(const char *root)
{
	counts c = {0};
	count_state cs = {&c, {0}};
	walk_tree(root, root, count_one, &cs);
	vec_free(&cs.seen);
	return c;
}

int records_of(const counts *c, const char *rel)
{
	for (size_t i = 0; i < c->order.n; i++)
		if (strcmp(c->order.v[i], rel) == 0)
			return c->records.v[i];
	return 0;
}

/* --- the report ------------------------------------------------------------------ */

static const char *const re_root =
    "^  root 1 (.+): ([0-9,]+) entries walked; records on ([0-9,]+) files, ([0-9,]+) folders, ([0-9,]+) links$";
static const char *const re_removed =
    "^remove-revfs-xattrs: removed ([0-9,]+) user\\.qrux\\.revfs\\.\\* attributes from ([0-9,]+) entries$";
static const char *const re_would = "^  would remove ([0-9,]+) attributes from ([0-9,]+) entries$";
static const char *const re_by_name = "^  by name: (.*)\n           (.*)$";
static const char *const re_name = "(v|salt|sha256|blake3|keyid|sig|size|mtime|other names) ([0-9,]+)";
static const char *const re_failed = "^  failed: ([0-9,]+) entr(y|ies), ([0-9,]+) attributes? kept \\(see .+\\)$";

/* match finds pattern in s from its start (REG_NEWLINE: ^ and $ at each
 * line), filling m[0..nm); false when it isn't there. notbol: s doesn't
 * start a line. */
static bool match(const char *pattern, const char *s, regmatch_t *m, size_t nm, bool notbol)
{
	regex_t re;
	int rc = regcomp(&re, pattern, REG_EXTENDED | REG_NEWLINE);
	REQUIRE(rc == 0, "regcomp %s: %d", pattern, rc);
	bool ok = regexec(&re, s, nm, m, notbol ? REG_NOTBOL : 0) == 0;
	regfree(&re);
	return ok;
}

static char *group(const char *s, const regmatch_t *m, int i)
{
	return xstrndup(s + m[i].rm_so, (size_t)(m[i].rm_eo - m[i].rm_so));
}

int num(const char *s)
{
	char digits[64];
	size_t n = 0;
	for (const char *c = s; *c && n + 1 < sizeof digits; c++)
		if (*c != ',')
			digits[n++] = *c;
	digits[n] = 0;
	char *end;
	long v = strtol(digits, &end, 10);
	REQUIRE(n > 0 && *end == 0, "not a count: \"%s\"", s);
	return (int)v;
}

static int num_group(const char *s, const regmatch_t *m, int i)
{
	char *g = group(s, m, i);
	int n = num(g);
	free(g);
	return n;
}

int removed_count(const char *out)
{
	regmatch_t m[3];
	if (!match(re_removed, out, m, 3, false))
		return -1;
	return num_group(out, m, 1);
}

report parse_report(const char *out)
{
	report r = {0};
	regmatch_t m[6];
	REQUIRE(match(re_root, out, m, 6, false), "no root line in the report:\n%s", out);
	r.root_line = group(out, m, 1);
	r.entries = num_group(out, m, 2);
	r.files = num_group(out, m, 3);
	r.dirs = num_group(out, m, 4);
	r.links = num_group(out, m, 5);
	if (match(re_removed, out, m, 3, false)) {
		r.applied = true;
		r.attrs = num_group(out, m, 1);
		r.touched = num_group(out, m, 2);
	} else if (match(re_would, out, m, 3, false) &&
	           has_text(out, "remove-revfs-xattrs: counted only, nothing removed (add --apply to remove)\n")) {
		r.attrs = num_group(out, m, 1);
		r.touched = num_group(out, m, 2);
	} else {
		REQUIRE(false, "neither a removed line nor a would-remove line in the report:\n%s", out);
	}
	REQUIRE(match(re_by_name, out, m, 3, false), "no by name lines in the report:\n%s", out);
	char *a = group(out, m, 1), *b = group(out, m, 2), *whole = group(out, m, 0);
	char *both = P("%s  %s", a, b);
	for (int i = 0; i < NSLOT; i++)
		r.by_name[i] = -1;
	int seen = 0;
	const char *p = both;
	regmatch_t nm[3];
	while (*p && match(re_name, p, nm, 3, p != both)) {
		char *name = group(p, nm, 1);
		int slot = name_slot(name);
		if (slot >= 0 && r.by_name[slot] < 0)
			seen++;
		if (slot >= 0)
			r.by_name[slot] = num_group(p, nm, 2);
		free(name);
		p += nm[0].rm_eo;
	}
	CHECK(seen == NSLOT, "by name shows %d names, want the eight and other names: \"%s\"", seen, whole);
	for (int i = 0; i < NSLOT; i++)
		if (r.by_name[i] < 0)
			r.by_name[i] = 0;
	free(a);
	free(b);
	free(whole);
	free(both);
	regmatch_t fm[4];
	if (match(re_failed, out, fm, 4, false)) {
		r.failed_line = true;
		r.failed_entries = num_group(out, fm, 1);
		r.failed_attrs = num_group(out, fm, 3);
	}
	return r;
}

char *quote(const char *p)
{
	sbuf b = {0};
	sb_addc(&b, '\'');
	for (const char *c = p; *c; c++) {
		if (*c == '\'')
			sb_add(&b, "'\\''");
		else
			sb_addc(&b, *c);
	}
	sb_addc(&b, '\'');
	return sb_take(&b);
}

static int count_text(const char *s, const char *sub)
{
	int n = 0;
	for (const char *p = s; (p = strstr(p, sub)) != NULL; p += strlen(sub))
		n++;
	return n;
}

report check_report(const char *what, const char *out, const fixture *f, const counts *want, int attrs, int touched,
                    const int by_name[NSLOT])
{
	report r = parse_report(out);
	char *q = quote(f->root);
	CHECK(strcmp(r.root_line, q) == 0, "%s: the root line names %s, want %s", what, r.root_line, q);
	int n = count_text(out, q);
	CHECK(n == 1, "%s: the root's path appears %d times, want once", what, n);
	free(q);
	for (size_t i = 0; i < n_fixture_names; i++)
		CHECK(!has_text(out, fixture_names[i]), "%s: the report names \"%s\"; it may name only the roots (7.8)", what,
		      fixture_names[i]);
	CHECK(r.entries == want->entries && r.files == want->files && r.dirs == want->dirs && r.links == want->links,
	      "%s: walked %d, records on %d files, %d folders, %d links; want %d, %d, %d, %d", what, r.entries, r.files,
	      r.dirs, r.links, want->entries, want->files, want->dirs, want->links);
	CHECK(r.attrs == attrs && r.touched == touched, "%s: %d attributes on %d entries, want %d on %d", what, r.attrs,
	      r.touched, attrs, touched);
	for (int i = 0; i < NSLOT; i++)
		CHECK(r.by_name[i] == by_name[i], "%s: by name %s %d, want %d", what, i < NREC ? record_names[i] : OTHER_NAMES,
		      r.by_name[i], by_name[i]);
	return r;
}

/* --- runs --------------------------------------------------------------------------- */

cleanup_options options(const fixture *f, bool apply, const char *errs)
{
	char **roots = xcalloc(1, sizeof *roots);
	roots[0] = f->root;
	char **args = xcalloc(3, sizeof *args);
	size_t n = 0;
	args[n++] = "--remove-revfs-xattrs";
	if (apply)
		args[n++] = "--apply";
	args[n++] = "ROOT";
	return (cleanup_options){.roots = roots,
	                         .nroots = 1,
	                         .apply = apply,
	                         .errors = errs,
	                         .args = args,
	                         .nargs = n,
	                         .started = wall_ns()};
}

void term_to_sbuf(void *ctx, const char *s, size_t n) { sb_addn(ctx, s, n); }

int run(cleanup_options opt, char **term)
{
	sbuf b = {0};
	opt.term = term_to_sbuf;
	opt.term_ctx = &b;
	exit_refusal *ref = NULL;
	cleanup *r = cleanup_prepare(&opt, &ref);
	if (r == NULL) {
		char *e = exit_refusal_error(ref);
		REQUIRE(false, "prepare: %s", e);
	}
	int code = cleanup_do(r);
	cleanup_free(r);
	if (term != NULL)
		*term = xstrdup(sb_str(&b));
	sb_free(&b);
	return code;
}

int prefixed(const char *path)
{
	strvec names = {0};
	qerr err = {0};
	if (xattr_list(path, &names, &err) != 0) {
		char *b = path_base(path);
		REQUIRE(xattr_not_supported(&err), "listing %s: %s", b, err.msg);
	}
	int n = 0;
	for (size_t i = 0; i < names.n; i++)
		n += str_has_prefix(names.v[i], CLEANUP_PREFIX);
	strvec_free(&names);
	return n;
}

bool exists(const char *p)
{
	struct stat st;
	return lstat(p, &st) == 0;
}

/* --- the fake seam -------------------------------------------------------------------- */

static int ff_lstat(void *ctx, const char *path, struct stat *st, qerr *err)
{
	fake_fs *f = ctx;
	return f->os.lstat(f->os.ctx, path, st, err);
}

static int ff_stat(void *ctx, const char *path, struct stat *st, qerr *err)
{
	fake_fs *f = ctx;
	return f->os.stat(f->os.ctx, path, st, err);
}

static int ff_open_dir(void *ctx, const char *path, qerr *err)
{
	fake_fs *f = ctx;
	pthread_mutex_lock(&f->mu);
	f->dirs++;
	pthread_mutex_unlock(&f->mu);
	return f->os.open_dir(f->os.ctx, path, err);
}

static int ff_open_file(void *ctx, const char *path, int flags, qerr *err)
{
	fake_fs *f = ctx;
	pthread_mutex_lock(&f->mu);
	f->file_opens++;
	pthread_mutex_unlock(&f->mu);
	return f->os.open_file(f->os.ctx, path, flags, err);
}

static int ff_list_xattr(void *ctx, const char *path, strvec *out, qerr *err)
{
	fake_fs *f = ctx;
	return f->os.list_xattr(f->os.ctx, path, out, err);
}

static int ff_statfs(void *ctx, const char *path, scan_volume *out, qerr *err)
{
	fake_fs *f = ctx;
	pthread_mutex_lock(&f->mu);
	f->statfs++;
	*out = f->vol;
	pthread_mutex_unlock(&f->mu);
	return 0;
}

void fake_fs_init(fake_fs *f, scan_volume v)
{
	memset(f, 0, sizeof *f);
	f->os = scan_os();
	f->vol = v;
	pthread_mutex_init(&f->mu, NULL);
	f->fs = (scan_fs){.ctx = f,
	                  .lstat = ff_lstat,
	                  .stat = ff_stat,
	                  .open_dir = ff_open_dir,
	                  .open_file = ff_open_file,
	                  .list_xattr = ff_list_xattr,
	                  .statfs = ff_statfs};
}

scan_volume vol(const char *type, bool no_atime, bool read_only, const char *mount)
{
	scan_volume v = {0};
	snprintf(v.type, sizeof v.type, "%s", type);
	v.no_atime = no_atime;
	v.read_only = read_only;
	snprintf(v.mount_point, sizeof v.mount_point, "%s", mount);
	return v;
}

int in_dir(const char *dir)
{
	int fd = open(".", O_RDONLY | O_DIRECTORY);
	REQUIRE(fd >= 0, "open .: %s", strerror(errno));
	REQUIRE(chdir(dir) == 0, "chdir: %s", strerror(errno));
	return fd;
}

void back_dir(int fd)
{
	REQUIRE(fchdir(fd) == 0, "fchdir: %s", strerror(errno));
	close(fd);
}
