/* test_duplog.c: Go's duplog_test.go (10.12): the dup log's format, the
 * shipped jq queries on it (queries/duplog), the table check (5.16.6), a
 * name that isn't UTF-8, and a partial log. */
#include "helpers.h"

#include <dirent.h>
#include <regex.h>
#include <unistd.h>

/* jq_path is jq's, or NULL (the queries then aren't checked). */
static const char *jq_path(void)
{
	static const char *const tries[] = {"/opt/homebrew/bin/jq", "/usr/local/bin/jq", "/usr/bin/jq"};
	for (size_t i = 0; i < QC_LEN(tries); i++)
		if (access(tries[i], X_OK) == 0)
			return tries[i];
	const char *path = getenv("PATH");
	if (path == NULL)
		return NULL;
	static char found[4096];
	char *copy = xstrdup(path);
	for (char *save = NULL, *d = strtok_r(copy, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
		snprintf(found, sizeof found, "%s/jq", d);
		if (access(found, X_OK) == 0) {
			free(copy);
			return found;
		}
	}
	free(copy);
	return NULL;
}

/* jq runs a query; its stdout (and stderr after it, on failure) in *out.
 * The exit status. Skips when jq isn't installed. */
static int jq(char **out, const char *a1, const char *a2, const char *a3, const char *a4, const char *a5)
{
	const char *j = jq_path();
	if (j == NULL)
		SKIP("jq isn't installed; the queries aren't checked");
	char *argv[] = {(char *)j, (char *)a1, (char *)a2, (char *)a3, (char *)a4, (char *)a5, NULL};
	char *o = NULL, *e = NULL;
	int rc = t_run(argv, NULL, &o, &e);
	if (rc != 0) {
		char *both = P("%s%s", o, e);
		free(o);
		o = both;
	}
	free(e);
	*out = o;
	return rc;
}

static char *query(const char *name) { return P("%s/queries/duplog/%s", t_repo(), name); }

/* table_check is 5.16.6's: tables.jq's rebuild of the whole-file columns
 * equals the footer's. */
static void table_check(const char *log)
{
	char *a, *b;
	char *t = query("tables.jq"), *ft = query("footer-tables.jq");
	REQUIRE(jq(&a, "-n", "-c", "-f", t, log) == 0, "tables.jq: %s", a);
	REQUIRE(jq(&b, "-c", "-f", ft, log, NULL) == 0, "footer-tables.jq: %s", b);
	CHECK(strcmp(a, b) == 0, "the table check doesn't match:\n%s\n%s", a, b);
	free(a);
	free(b);
	free(t);
	free(ft);
}

static char *b64_decode(const char *s)
{
	sbuf b = {0};
	uint32_t acc = 0;
	int bits = 0;
	for (; *s && *s != '='; s++) {
		const char *tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		const char *at = strchr(tab, *s);
		if (at == NULL)
			continue;
		acc = acc << 6 | (uint32_t)(at - tab);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			sb_addc(&b, (char)(acc >> bits & 0xFF));
		}
	}
	sb_add(&b, "");
	return sb_take(&b);
}

/* path_of_value is a path value's bytes: a string, or {"b64": ...}. */
static char *path_of_value(const jv *v)
{
	if (v == NULL)
		return xstrdup("");
	if (v->t == J_STR)
		return xstrdup(v->s);
	if (v->t == J_OBJ && jstr(v, "b64"))
		return b64_decode(jstr(v, "b64"));
	return xstrdup("");
}

static void collect_regular(const char *p, const char *skip, strvec *out)
{
	struct stat st;
	if (lstat(p, &st) != 0)
		return;
	if (S_ISREG(st.st_mode)) {
		if (strcmp(p, skip) != 0)
			strvec_push(out, p);
		return;
	}
	if (!S_ISDIR(st.st_mode))
		return;
	strvec names = {0};
	DIR *d = opendir(p);
	if (d == NULL)
		return;
	struct dirent *de;
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
			strvec_push(&names, de->d_name);
	closedir(d);
	for (size_t i = 0; i < names.n; i++) {
		char *c = P("%s/%s", p, names.v[i]);
		collect_regular(c, skip, out);
		free(c);
	}
	strvec_free(&names);
}

static bool hex_run(const char *raw)
{
	regex_t re;
	REQUIRE(regcomp(&re, "[0-9a-fA-F]{32,}", REG_EXTENDED | REG_NOSUB) == 0);
	bool m = regexec(&re, raw, 0, NULL, 0) == 0;
	regfree(&re);
	return m;
}

static void to_hex(const uint8_t *b, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		snprintf(out + 2 * i, 3, "%02x", b[i]);
}

static void to_b64(const uint8_t *b, size_t n, char *out)
{
	static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t o = 0;
	for (size_t i = 0; i < n; i += 3) {
		uint32_t v = (uint32_t)b[i] << 16 | (i + 1 < n ? (uint32_t)b[i + 1] << 8 : 0) | (i + 2 < n ? b[i + 2] : 0);
		out[o++] = tab[v >> 18 & 63];
		out[o++] = tab[v >> 12 & 63];
		out[o++] = i + 1 < n ? tab[v >> 6 & 63] : '=';
		out[o++] = i + 2 < n ? tab[v & 63] : '=';
	}
	out[o] = 0;
}

typedef struct {
	const char *raw;
	int found;
} name_check;

static void check_name(const scan_entry *e, void *arg)
{
	name_check *c = arg;
	char hex[40], b64[40];
	to_hex(e->name, 16, hex);
	to_b64(e->name, 16, b64);
	if (strstr(c->raw, hex) || strstr(c->raw, b64))
		c->found++;
}

/* dup_log: JSON Lines, header first and footer last, every regular file's
 * path exactly once, links marked, copies the number of paths, < and &
 * unescaped, the order as specified, no hash anywhere, mode 0600; the
 * queries run on it and the table check matches. */
TEST(dup_log)
{
	fixture *fx = make_fixture(false, NULL);
	char *out = temp_dir();
	recorder *rec = rec_new(fx->root, fx->fifo, NULL);
	scan_options o = opts(rec, out, fx->root, NULL);
	o.duplog = P("%s/dup.jsonl", out);
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL, "refused");
	struct stat st;
	REQUIRE(stat(o.duplog, &st) == 0);
	CHECK((st.st_mode & 0777) == 0600, "the dup log's mode is %o", st.st_mode & 0777);
	char *raw = t_read_file(o.duplog, NULL);
	CHECK(has_text(raw, "lt<amp&.txt"), "< and & were escaped");
	jlines ls = log_lines(o.duplog);
	REQUIRE(ls.n >= 2);
	jv *h = ls.v[0], *ft = ls.v[ls.n - 1];
	CHECK(jstr(h, "t") && strcmp(jstr(h, "t"), "header") == 0 && jnum(h, "qclone_duplog") == 4 &&
	          jis_true(h, "complete") && jis_null(h, "stopped_by"),
	      "the header isn't a complete version 4 header");
	CHECK(json_get(h, "note") == NULL, "a complete log's header has a note");
	CHECK(jstr(ft, "t") && strcmp(jstr(ft, "t"), "footer") == 0 && jis_true(ft, "complete") &&
	          jis_true(ft, "walk_finished"),
	      "the footer isn't complete");
	/* Every regular file's path exactly once (but the unreadable one). */
	strvec want = {0};
	collect_regular(fx->root, fx->unreadable, &want);
	strvec seen = {0};
	double prev_c = -1, prev_s = -1;
	for (size_t i = 1; i + 1 < ls.n; i++) {
		jv *l = ls.v[i];
		REQUIRE(jstr(l, "t") && strcmp(jstr(l, "t"), "content") == 0, "a middle line isn't a content");
		jv *ps = json_get(l, "paths");
		CHECK((size_t)jnum(l, "copies") == ps->n, "copies %g with %zu paths", jnum(l, "copies"), ps->n);
		char *last = NULL;
		for (size_t k = 0; k < ps->n; k++) {
			jv *m = ps->items[k];
			char *p = path_of_value(json_get(m, "path"));
			if (last != NULL)
				CHECK(strcmp(last, p) < 0, "paths not sorted by their bytes");
			free(last);
			last = xstrdup(p);
			strvec_push(&seen, p);
			int same = 0;
			for (size_t q = 0; q < ps->n; q++)
				same += jnum(ps->items[q], "file") == jnum(m, "file");
			CHECK((same > 1) == jis_true(m, "link"), "link mark wrong on a path");
			free(p);
		}
		free(last);
		/* Order: copies, then size, both biggest first. */
		double c = jnum(l, "copies"), sz = jnum(l, "size");
		if (prev_c >= 0)
			CHECK(!(c > prev_c || (c == prev_c && sz > prev_s)), "entries out of order: (%g, %g) after (%g, %g)", c,
			      sz, prev_c, prev_s);
		prev_c = c;
		prev_s = sz;
	}
	for (size_t i = 0; i < want.n; i++) {
		int n = 0;
		for (size_t k = 0; k < seen.n; k++)
			n += strcmp(seen.v[k], want.v[i]) == 0;
		CHECK(n == 1, "a path appears %d times", n);
	}
	for (size_t k = 0; k < seen.n; k++) {
		bool in = false;
		for (size_t i = 0; i < want.n && !in; i++)
			in = strcmp(seen.v[k], want.v[i]) == 0;
		CHECK(in, "a path that isn't a regular file of the tree");
	}
	/* No hash anywhere: no run of 32 or more hex digits, and no chunk name
	 * or content id the scan computed, raw, in hex or in base64. */
	CHECK(!hex_run(raw), "a hash-like string in the log");
	size_t nf = ft_len(r.s->ft);
	for (size_t i = 0; i < nf; i++) {
		scan_file *f = ft_get(r.s->ft, (uint32_t)i);
		if (atomic_load(&f->state) != ST_DONE)
			continue;
		char hex[40], b64[40];
		to_hex(f->cid, 16, hex);
		to_b64(f->cid, 16, b64);
		CHECK(!has_text(raw, hex) && !has_text(raw, b64) && memmem(raw, strlen(raw), f->cid, 16) == NULL,
		      "a content id is in the log");
	}
	name_check nc = {raw, 0};
	index_each(r.s->idx, check_name, &nc);
	CHECK(nc.found == 0, "a chunk name is in the log");
	/* The queries. */
	const char *qs[] = {"most-copies.jq", "most-wasted.jq", "biggest.jq"};
	for (size_t i = 0; i < QC_LEN(qs); i++) {
		char *got, *q = query(qs[i]);
		REQUIRE(jq(&got, "-n", "-r", "-f", q, o.duplog) == 0, "%s: %s", qs[i], got);
		CHECK(has_text(got, "copies,") && !has_text(got, "PARTIAL"), "%s printed:\n%s", qs[i], got);
		CHECK(strchr(got, 0x1b) == NULL, "%s let an escape character through", qs[i]);
		free(got);
		free(q);
	}
	table_check(o.duplog);
	strvec_free(&want);
	strvec_free(&seen);
	jlines_free(&ls);
	free(raw);
	run_free(&r);
}

/* dup_log_base64: a name that isn't valid UTF-8 (Linux; APFS won't take
 * one) round-trips through base64. */
TEST(dup_log_base64)
{
#if !defined(__linux__)
	SKIP("this file system won't hold a name that isn't UTF-8");
#endif
	fixture *fx = make_fixture(false, NULL);
	char *out = temp_dir();
	recorder *rec = rec_new(fx->root, fx->fifo, NULL);
	scan_options o = opts(rec, out, fx->root, NULL);
	o.duplog = P("%s/dup.jsonl", out);
	run_out r = run_scan(o, rec);
	char *bad = P("%s/names/bad\xfe\xff.bin", fx->root);
	bool found = false;
	jlines ls = log_lines(o.duplog);
	for (size_t i = 1; i < ls.n; i++) {
		jv *ps = json_get(ls.v[i], "paths");
		for (size_t k = 0; ps != NULL && k < ps->n; k++) {
			char *p = path_of_value(json_get(ps->items[k], "path"));
			found = found || strcmp(p, bad) == 0;
			free(p);
		}
	}
	CHECK(found, "the non-UTF-8 name didn't round-trip");
	jlines_free(&ls);
	run_free(&r);
}

static void stop_it(scan *s, void *ctx) { scan_stop(s, "interrupt"); }

/* partial_dup_log: stopped halfway, its header's second key is the note,
 * complete is false in the header and the footer, every file in an entry was
 * read to the end, the not-reached counts are right, on a file system that
 * clones every non-original's shared is null and the check is "not-run";
 * the queries print the note first, the table check matches, and an empty
 * log makes them stop with an error. */
TEST(partial_dup_log)
{
	fixture *fx = make_fixture(false, NULL);
	char *out = temp_dir();
	recorder *rec = rec_new(fx->root, fx->fifo, NULL);
	scan_options o = opts(rec, out, fx->root, NULL);
	o.duplog = P("%s/dup.jsonl", out);
	scan_hooks h = {.after_files = 12, .pause = stop_it};
	o.hooks = &h;
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL, "refused");
	CHECK(r.code == 130, "exit %d, want 130", r.code);
	char *raw = t_read_file(o.duplog, NULL);
	CHECK(str_has_prefix(raw, "{\"t\":\"header\",\"note\":\"PARTIAL: this scan was stopped before it finished (Ctrl-C)."),
	      "the header doesn't open with the note: %.120s", raw);
	jlines ls = log_lines(o.duplog);
	jv *hd = ls.v[0], *ft = ls.v[ls.n - 1];
	CHECK(jis_false(hd, "complete") && jis_false(ft, "complete") && jstr(hd, "stopped_by") &&
	          strcmp(jstr(hd, "stopped_by"), "interrupt") == 0 && jstr(ft, "stopped_by") &&
	          strcmp(jstr(ft, "stopped_by"), "interrupt") == 0,
	      "the header and the footer aren't partial by interrupt");
	jv *tot = json_get(ft, "totals");
	int in_entries = 0;
	bool clones = r.s->roots.v[0]->fs_can_clone;
	for (size_t i = 1; i + 1 < ls.n; i++) {
		in_entries += (int)jnum(ls.v[i], "inodes");
		jv *ps = json_get(ls.v[i], "paths");
		for (size_t k = 0; k < ps->n; k++) {
			jv *sh = json_get(ps->items[k], "shared");
			CHECK(!(sh != NULL && sh->t != J_NULL && clones), "a partial log on a cloning file system has shared %g",
			      sh ? sh->num : 0);
		}
	}
	int found = 0, reached = 0;
	size_t nf = ft_len(r.s->ft);
	for (size_t i = 0; i < nf; i++) {
		found++;
		reached += atomic_load(&ft_get(r.s->ft, (uint32_t)i)->state) == ST_DONE;
	}
	CHECK(in_entries == reached, "%d files in entries, %d read to the end", in_entries, reached);
	int nr = (int)jnum(tot, "not_reached");
	CHECK(nr == found - reached - (int)jnum(tot, "unreadable") - (int)jnum(tot, "changed"),
	      "not_reached %d; found %d, read %d", nr, found, reached);
	CHECK(nr > 0, "the stop came too late to leave anything unread");
	if (clones) {
		jv *root = json_get(ft, "roots")->items[0];
		CHECK(jstr(root, "clone_check") && strcmp(jstr(root, "clone_check"), "not-run") == 0,
		      "clone_check in a partial log");
	}
	const char *qs[] = {"most-copies.jq", "most-wasted.jq", "biggest.jq"};
	char *empty = P("%s/empty.jsonl", out);
	write_bytes(empty, NULL, 0);
	for (size_t i = 0; i < QC_LEN(qs); i++) {
		char *got, *q = query(qs[i]);
		REQUIRE(jq(&got, "-n", "-r", "-f", q, o.duplog) == 0, "%s: %s", qs[i], got);
		CHECK(str_has_prefix(got, "PARTIAL: this scan was stopped before it finished (Ctrl-C)."),
		      "%s doesn't print the note first:\n%s", qs[i], got);
		free(got);
		CHECK(jq(&got, "-n", "-r", "-f", q, empty) != 0, "%s on an empty log didn't stop with an error:\n%s", qs[i],
		      got);
		free(got);
		free(q);
	}
	table_check(o.duplog);
	jlines_free(&ls);
	free(raw);
	run_free(&r);
}
