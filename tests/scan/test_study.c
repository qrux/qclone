/* test_study.c: Go's study_test.go (10.18): the mask study's block, its
 * numbers against a slow reimplementation, a stopped study, and the winner
 * rule.
 *
 * v8: the candidates are Chk-PHTE's (study.c), so the grammar's chunker line
 * and candidate names are the new ones; the reimplementation cuts with
 * qac_cuts under the test's key (Go's cdc.Cuts) and tells chunks apart by
 * their bytes (Go used SHA-256); low-nc2, the scan's own configuration
 * (Go's spread-nc2 was), must count what a full scan counts. */
#include "counts.h"

#include <ctype.h>
#include <dirent.h>
#include <regex.h>

/* study_grammar is 5.21.7, line by line, for a block with one root
 * (POSIX extended regular expressions). */
static const char *const study_grammar[] = {
    "--- qclone mask study 3 ---",
    "version qclone test",
    "status (complete|partial interrupted|partial memory)",
    "chunker chk-phte goldilocks min 16384 max 262144 normal nc2 49152 nc1 32768",
    "roots 1",
    "root 1 fs [a-z0-9]+ profile (ssd|hdd) atime (noatime|read-only|ignored)",
    "files [0-9]+",
    "bytes [0-9]+",
    "not_read dataless [0-9]+ unreadable [0-9]+ changed [0-9]+",
    ("sizes 0 [0-9]+ 1B-4KiB [0-9]+ 4KiB-64KiB [0-9]+ 64KiB-1MiB [0-9]+ 1MiB-16MiB [0-9]+ 16MiB-256MiB [0-9]+ "
     "256MiB-4GiB [0-9]+ 4GiB\\+ [0-9]+"),
    "wholefile distinct_bytes [0-9]+",
};

static strvec cand_lines(void)
{
	strvec out = {0};
	const scan_candidate *c = scan_candidates();
	for (int i = 0; i < SCAN_CANDIDATES; i++) {
		char *l = P("candidate %s mask_s 0x%016llx mask_l 0x%016llx chunks [0-9]+ distinct [0-9]+ distinct_bytes [0-9]+ "
		            "dup_bytes [0-9]+ object_bytes [0-9]+ mean [0-9]+ sd [0-9]+",
		            c[i].name, (unsigned long long)c[i].p.mask_s, (unsigned long long)c[i].p.mask_l);
		vec_push(&out, l);
		l = P("lengths %s tail [0-9]+ 16K-32K [0-9]+ 32K-64K [0-9]+ 64K-128K [0-9]+ 128K-256K [0-9]+ 256K [0-9]+",
		      c[i].name);
		vec_push(&out, l);
	}
	for (int i = 1; i <= 6; i++)
		vec_push(&out, P("rank %d [a-z0-9-]+ object_bytes [0-9]+ vs_default -?[0-9]+", i));
	strvec_push(&out, "verdict (default stays|switch to [a-z0-9-]+|none partial)");
	strvec_push(&out, "time seconds [0-9]+ bound (cpu|disk)");
	strvec_push(&out, "--- end 32 lines ---");
	return out;
}

static strvec split(const char *block)
{
	strvec out = {0};
	char *copy = xstrdup(block);
	size_t n = strlen(copy);
	if (n > 0 && copy[n - 1] == '\n')
		copy[n - 1] = 0;
	char *p = copy;
	for (;;) {
		char *nl = strchr(p, '\n');
		if (nl)
			*nl = 0;
		strvec_push(&out, p);
		if (!nl)
			break;
		p = nl + 1;
	}
	free(copy);
	return out;
}

static strvec check_grammar(const char *block)
{
	strvec ls = split(block);
	strvec want = {0};
	for (size_t i = 0; i < QC_LEN(study_grammar); i++)
		strvec_push(&want, study_grammar[i]);
	strvec c = cand_lines();
	for (size_t i = 0; i < c.n; i++)
		strvec_push(&want, c.v[i]);
	strvec_free(&c);
	REQUIRE(ls.n == want.n, "%zu lines, want %zu:\n%s", ls.n, want.n, block);
	for (size_t i = 0; i < ls.n; i++) {
		char *pat = P("^%s$", want.v[i]);
		regex_t re;
		REQUIRE(regcomp(&re, pat, REG_EXTENDED | REG_NOSUB) == 0, "bad pattern %s", pat);
		CHECK(regexec(&re, ls.v[i], 0, NULL, 0) == 0, "line %zu \"%s\" doesn't fit \"%s\"", i + 1, ls.v[i],
		      want.v[i]);
		regfree(&re);
		free(pat);
	}
	strvec_free(&want);
	return ls;
}

static bool is_number(const char *w)
{
	const char *p = w;
	if (str_has_prefix(p, "0x")) {
		if (strlen(p) != 18)
			return false;
		for (p += 2; *p; p++)
			if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f')))
				return false;
		return true;
	}
	if (*p == '-')
		p++;
	if (*p == 0)
		return false;
	for (; *p; p++)
		if (*p < '0' || *p > '9')
			return false;
	return true;
}

/* allowed_tokens: the words a block may hold: the grammar's, the
 * candidates' names, and numbers. */
static void allowed_tokens(const strvec *ls)
{
	strvec ok = {0};
	strvec all = {0};
	for (size_t i = 0; i < QC_LEN(study_grammar); i++)
		strvec_push(&all, study_grammar[i]);
	strvec c = cand_lines();
	for (size_t i = 0; i < c.n; i++)
		strvec_push(&all, c.v[i]);
	strvec_free(&c);
	for (size_t i = 0; i < all.n; i++) {
		char *copy = xstrdup(all.v[i]);
		for (char *save = NULL, *w = strtok_r(copy, " ", &save); w; w = strtok_r(NULL, " ", &save))
			strvec_push(&ok, w);
		free(copy);
	}
	strvec_free(&all);
	const char *extra[] = {"complete", "partial", "interrupted", "memory", "ssd",  "hdd",     "noatime", "read-only",
	                       "ignored",  "default", "stays",       "switch", "to",   "none",    "cpu",     "disk",
	                       "apfs",     "hfs",     "unknown",     "qclone", "test", "4GiB+",   "tmpfs",   "ext4"};
	for (size_t i = 0; i < QC_LEN(extra); i++)
		strvec_push(&ok, extra[i]);
	const scan_candidate *cs = scan_candidates();
	for (int i = 0; i < SCAN_CANDIDATES; i++)
		strvec_push(&ok, cs[i].name);
	for (size_t i = 0; i < ls->n; i++) {
		char *copy = xstrdup(ls->v[i]);
		for (char *save = NULL, *w = strtok_r(copy, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
			bool found = is_number(w);
			for (size_t k = 0; k < ok.n && !found; k++)
				found = strcmp(ok.v[k], w) == 0;
			CHECK(found, "a token outside the grammar: \"%s\" in \"%s\"", w, ls->v[i]);
		}
		free(copy);
	}
	strvec_free(&ok);
}

/* has_word: block holds w as a whole word (Go's \bw\b). */
static bool has_word(const char *block, const char *w)
{
	size_t n = strlen(w);
	for (const char *p = block; (p = strstr(p, w)) != NULL; p++) {
		bool left = p == block || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
		bool right = !(isalnum((unsigned char)p[n]) || p[n] == '_');
		if (left && right)
			return true;
	}
	return false;
}

typedef struct {
	uint64_t dev, ino;
} inode;

/* study_ref is one candidate's numbers the slow way: every regular file
 * that reads, once per inode; the candidate's cuts; distinct chunks by
 * their bytes. */
struct ref_chunk {
	uint64_t h;
	size_t n;
	uint8_t *b;
};

typedef struct {
	int64_t chunks, distinct, dbytes, total;
	VEC(inode) seen_inodes;
	VEC(struct ref_chunk) seen;
	const qac_key *k;
	const qac_params *p;
} study_ref;

static void study_walk(study_ref *r, const char *path)
{
	struct stat st;
	if (lstat(path, &st) != 0)
		return;
	if (S_ISDIR(st.st_mode)) {
		DIR *d = opendir(path);
		if (d == NULL)
			return;
		struct dirent *de;
		strvec names = {0};
		while ((de = readdir(d)) != NULL)
			if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
				strvec_push(&names, de->d_name);
		closedir(d);
		for (size_t i = 0; i < names.n; i++) {
			char *c = P("%s/%s", path, names.v[i]);
			study_walk(r, c);
			free(c);
		}
		strvec_free(&names);
		return;
	}
	if (!S_ISREG(st.st_mode))
		return;
	for (size_t i = 0; i < r->seen_inodes.n; i++)
		if (r->seen_inodes.v[i].dev == (uint64_t)st.st_dev && r->seen_inodes.v[i].ino == (uint64_t)st.st_ino)
			return;
	vec_push(&r->seen_inodes, ((inode){(uint64_t)st.st_dev, (uint64_t)st.st_ino}));
	size_t n;
	uint8_t *data = read_all(path, &n);
	if (data == NULL)
		return;
	r->total += (int64_t)n;
	size_t cap = n / 1000 + 16;
	uint64_t *ends = xmalloc(cap * sizeof *ends);
	size_t nc = qac_cuts(r->k, r->p, data, n, ends, cap);
	REQUIRE(nc <= cap);
	size_t prev = 0;
	for (size_t c = 0; c < nc; c++) {
		size_t end = (size_t)ends[c], len = end - prev;
		uint64_t h = hash_bytes(data + prev, len);
		r->chunks++;
		bool dup = false;
		for (size_t k = 0; k < r->seen.n && !dup; k++)
			dup = r->seen.v[k].h == h && r->seen.v[k].n == len && memcmp(r->seen.v[k].b, data + prev, len) == 0;
		if (!dup) {
			uint8_t *copy = xmalloc(len);
			memcpy(copy, data + prev, len);
			vec_push(&r->seen, ((struct ref_chunk){h, len, copy}));
			r->distinct++;
			r->dbytes += (int64_t)len;
		}
		prev = end;
	}
	free(ends);
	free(data);
}

/* mask_study: its block parses by the grammar, holds none of the fixture's
 * names, no extension and nothing outside the grammar; each candidate's
 * numbers equal a slow reimplementation's; low-nc2's chunks, distinct chunks
 * and distinct bytes equal a full scan's; the file equals the terminal's
 * block. */
TEST(mask_study)
{
	fixture *fx = make_fixture(false, NULL);
	char *out = temp_dir();
	recorder *rec = rec_new(fx->root, fx->fifo, NULL);
	scan_options o = opts(rec, out, fx->root, NULL);
	o.mode = SCAN_STUDY;
	o.mask_stats = P("%s/mask.txt", out);
	scan_hooks h = hooks_key();
	o.hooks = &h;
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL, "refused");
	char *block = t_read_file(o.mask_stats, NULL);
	REQUIRE(block != NULL);
	CHECK(has_text(r.term, block), "the file isn't the block on the terminal:\n%s\n---\n%s", block, r.term);
	strvec ls = check_grammar(block);
	allowed_tokens(&ls);
	char *rootname = path_base(fx->root);
	for (size_t i = 0; i < fx->names.n; i++)
		CHECK(!has_text(block, fx->names.v[i]) && !has_text(block, rootname), "the block names a fixture name");
	free(rootname);
	const char *exts[] = {"cr2", "gz", "txt", "bin"};
	for (size_t i = 0; i < QC_LEN(exts); i++)
		CHECK(!has_word(block, exts[i]), "the block holds the extension %s", exts[i]);
	CHECK_STR(ls.v[2], "status complete");
	/* The slow reimplementation. */
	ref_counts ref = reference(fx->root, false);
	qac_key *k = test_qac_key();
	const scan_candidate *cs = scan_candidates();
	for (int c = 0; c < SCAN_CANDIDATES; c++) {
		int64_t got[7] = {0};
		bool have = false;
		for (size_t i = 0; i < ls.n; i++) {
			strvec f = {0};
			char *copy = xstrdup(ls.v[i]);
			for (char *save = NULL, *w = strtok_r(copy, " ", &save); w; w = strtok_r(NULL, " ", &save))
				strvec_push(&f, w);
			free(copy);
			if (f.n > 1 && strcmp(f.v[0], "candidate") == 0 && strcmp(f.v[1], cs[c].name) == 0) {
				for (size_t j = 7, g = 0; j < f.n && g < 7; j += 2, g++)
					got[g] = strtoll(f.v[j], NULL, 10);
				have = true;
			}
			strvec_free(&f);
		}
		REQUIRE(have, "no line for %s", cs[c].name);
		study_ref sr = {.k = k, .p = &cs[c].p};
		study_walk(&sr, fx->root);
		int64_t want[5] = {sr.chunks, sr.distinct, sr.dbytes, sr.total - sr.dbytes, sr.dbytes + 28 * sr.distinct};
		for (int i = 0; i < 5; i++)
			CHECK(got[i] == want[i], "%s: field %d is %lld, want %lld", cs[c].name, i, (long long)got[i],
			      (long long)want[i]);
		if (strcmp(cs[c].name, "low-nc2") == 0)
			CHECK(got[0] == ref.chunks && got[1] == ref.distinct && got[2] == ref.distinct_bytes,
			      "low-nc2's chunks (%lld, %lld, %lld) differ from a full scan's (%lld, %lld, %lld)", (long long)got[0],
			      (long long)got[1], (long long)got[2], (long long)ref.chunks, (long long)ref.distinct,
			      (long long)ref.distinct_bytes);
		for (size_t i = 0; i < sr.seen.n; i++)
			free(sr.seen.v[i].b);
		vec_free(&sr.seen);
		vec_free(&sr.seen_inodes);
	}
	qac_key_free(k);
	vec_free(&ref.ext);
	strvec_free(&ls);
	free(block);
	run_free(&r);
}

static void many(const char *root)
{
	for (int i = 0; i < 6000; i++) {
		char *p = P("%s/many/%d/f%04d", root, i / 500, i);
		char *v = P("%d", i);
		write_bytes(p, v, strlen(v));
		free(p);
		free(v);
	}
}

static void stop_interrupt(scan *s, void *ctx) { scan_stop(s, "interrupt"); }

/* mask_study_stopped: a stopped study writes its file anyway, marked
 * partial, with no verdict. */
TEST(mask_study_stopped)
{
	const char *whys[] = {"interrupt", "memory"};
	const char *statuses[] = {"partial interrupted", "partial memory"};
	for (int c = 0; c < 2; c++) {
		bool mem = c == 1;
		fixture *fx = make_fixture(false, mem ? many : NULL); /* enough small files that the tables pass 1 MiB */
		char *out = temp_dir();
		recorder *rec = rec_new(fx->root, fx->fifo, NULL);
		scan_options o = opts(rec, out, fx->root, NULL);
		o.mode = SCAN_STUDY;
		o.mask_stats = P("%s/mask.txt", out);
		scan_hooks h = {.after_files = 6, .pause = stop_interrupt};
		sim_hdd *hdd = NULL;
		sim_drive d = {0};
		if (mem) {
			o.buffer = 1 << 20;
			hdd = sim_hdd_new(fast_spinning());
			d = sim_hdd_drive(hdd);
			o.sim = &d;
			o.nsim = 1;
		} else {
			o.hooks = &h;
		}
		run_out r = run_scan(o, rec);
		REQUIRE(r.s != NULL, "refused");
		int want = mem ? 3 : 130;
		CHECK(r.code == want, "%s: exit %d, want %d", whys[c], r.code, want);
		char *block = t_read_file(o.mask_stats, NULL);
		REQUIRE(block != NULL);
		strvec ls = check_grammar(block);
		char *st = P("status %s", statuses[c]);
		CHECK(strcmp(ls.v[2], st) == 0 && str_has_prefix(ls.v[ls.n - 3], "verdict none partial"), "%s: %s, %s",
		      whys[c], ls.v[2], ls.v[ls.n - 3]);
		free(st);
		strvec_free(&ls);
		free(block);
		run_free(&r);
		sim_hdd_free(hdd);
	}
}

/* winner_rule (5.21.8), on made-up numbers. */
TEST(winner_rule)
{
	int64_t bytes[] = {1000000000LL, 4000000000LL}, small[] = {10000, 10000};
	struct {
		const char *name;
		int64_t objects[2][6];
		int want;
		bool small;
	} cases[] = {
	    {"the default is best", {{100, 200, 300, 400, 500, 600}, {100, 200, 300, 400, 500, 600}}, 0, true},
	    {"a 0.05% saving: the default stays",
	     {{900000000, 900000000, 899750000, 900000000, 900000000, 900000000},
	      {3600000000LL, 3600000000LL, 3599750000LL, 3600000000LL, 3600000000LL, 3600000000LL}},
	     0,
	     false},
	    {"a 1% saving on both: it switches",
	     {{900000000, 900000000, 890000000, 900000000, 900000000, 900000000},
	      {3600000000LL, 3600000000LL, 3560000000LL, 3600000000LL, 3600000000LL, 3600000000LL}},
	     2,
	     false},
	    {"best on the mean but worse on one data set: the default stays",
	     {{900000000, 900000000, 800000000, 900000000, 900000000, 900000000},
	      {3600000000LL, 3600000000LL, 3610000000LL, 3600000000LL, 3600000000LL, 3600000000LL}},
	     0,
	     false},
	    {"a tie goes to the earlier candidate", {{1000, 1000, 900, 900, 1000, 1000}, {1000, 1000, 900, 900, 1000, 1000}},
	     2,
	     true},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		int got = scan_winner(&cases[i].objects[0][0], 2, 6, cases[i].small ? small : bytes);
		CHECK(got == cases[i].want, "%s: winner %d, want %d", cases[i].name, got, cases[i].want);
	}
}
