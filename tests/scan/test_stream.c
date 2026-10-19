/* test_stream.c: v8's own checks, with no Go counterpart: chunks named
 * inline as their bytes pass, through reader.h (the interface another
 * reader delivers through), in and out of order; every way a file can end
 * through it; a fresh key per scan; QCLONE_CHUNKER=toeplitz. */
#include "helpers.h"

#include "scan/reader.h"

/* prepared is a scan made ready but not run, with its files found by the
 * walk alone (nothing read), for driving reader.h by hand. */
typedef struct {
	scan *s;
	VEC(scan_file *) files;
} prepared;

static void collect(scan *s, scan_file *f, void *arg)
{
	prepared *p = arg;
	if (!scan_found(s, f, false)) /* an empty file is done at once */
		return;
	vec_push(&p->files, f);
}

static prepared prepare_walked(const char *root, scan_mode mode)
{
	prepared p = {0};
	scan_options o = opts(NULL, temp_dir(), root, NULL);
	o.mode = mode;
	o.medium_src = "ssd";
	o.ignore_noatime = true; /* the test machine's temporary folder isn't noatime */
	static scan_hooks h;
	h = hooks_key();
	o.hooks = &h;
	exit_refusal *ref = NULL;
	p.s = scan_prepare(&o, &ref);
	REQUIRE(p.s != NULL, "refused: %s", ref ? ref->lines.v[0] : "");
	scan_walk_group(p.s, p.s->groups.v[0], collect, NULL, &p);
	return p;
}

/* cuts_of is what qachunk itself says about data: the cuts and each chunk's
 * name. */
static scan_chunks cuts_of(const uint8_t *data, size_t n)
{
	qac_key *k = test_qac_key();
	qac_params p = qac_params_default();
	size_t cap = n / 1000 + 16;
	uint64_t *ends = xmalloc(cap * sizeof *ends);
	size_t nc = qac_cuts(k, &p, data, n, ends, cap);
	REQUIRE(nc <= cap);
	scan_chunks out = {0};
	uint64_t prev = 0;
	for (size_t i = 0; i < nc; i++) {
		scan_chunk c = {.off = (int64_t)prev, .n = (uint32_t)(ends[i] - prev)};
		qac_name(data + prev, ends[i] - prev, c.name);
		vec_push(&out, c);
		prev = ends[i];
	}
	free(ends);
	qac_key_free(k);
	return out;
}

/* reader_feeds_in_and_out_of_order: files read through reader.h, their
 * pieces fed in order, backward, and shuffled, of odd sizes, chunk and name
 * exactly as qachunk does on the whole file; the content id, the index and
 * the counts come out right; the hold empties; the display lets go. */
TEST(reader_feeds_in_and_out_of_order)
{
	char *root = P("%s/tree", temp_dir());
	size_t sizes[] = {1, 4095, 16384, 16385, 49152, 300000, 1 << 20, 3 * (1 << 20) + 17};
	for (size_t i = 0; i < QC_LEN(sizes); i++) {
		char *p = P("%s/f%zu.bin", root, i);
		write_gen(p, 7000 + i, sizes[i]);
		free(p);
	}
	char *dup = P("%s/g-copy.bin", root); /* a copy of f6: its chunks all duplicates */
	write_gen(dup, 7006, 1 << 20);
	prepared p = prepare_walked(root, SCAN_FULL);
	scan *s = p.s;
	REQUIRE(p.files.n == QC_LEN(sizes) + 1, "%zu files found", p.files.n);
	int64_t want_chunks = 0;
	for (size_t i = 0; i < p.files.n; i++) {
		scan_file *f = p.files.v[i];
		size_t size = (size_t)f->m.size;
		char *path = scan_file_path(s, f);
		size_t n;
		uint8_t *data = read_all(path, &n);
		REQUIRE(data != NULL && n == size);
		scan_chunks want = cuts_of(data, n);
		want_chunks += (int64_t)want.n;
		scan_reading *r = scan_reading_begin(s, f);
		qerr err = {0};
		REQUIRE(scan_reading_open(r, NULL, &err) >= 0, "open: %s", err.msg);
		/* Pieces of a prime size; the order depends on the file. */
		size_t piece = 40009;
		size_t np = (size + piece - 1) / piece;
		size_t *order = xmalloc((np + 1) * sizeof *order);
		for (size_t k = 0; k < np; k++) /* (k*7+3) mod np is a permutation when 7 doesn't divide np */
			order[k] = i % 3 == 0 ? k : i % 3 == 1 ? np - 1 - k : np % 7 ? (k * 7 + 3) % np : k;
		uint8_t *buf = xmalloc(piece);
		for (size_t k = 0; k < np; k++) {
			size_t off = order[k] * piece, len = QC_MIN(piece, size - off);
			ssize_t got = scan_reading_read_at(r, buf, len, (int64_t)off, &err);
			REQUIRE(got == (ssize_t)len, "read: %s", err.msg);
			scan_reading_count(r, got);
			CHECK(scan_reading_feed(r, (int64_t)off, buf, len), "the stream was dropped");
			memset(buf, 0xAB, piece); /* the buffer is the reader's again */
		}
		CHECK(scan_reading_cursor(r) == (int64_t)size, "cursor %lld of %zu", (long long)scan_reading_cursor(r), size);
		CHECK(atomic_load(&s->held) == 0, "%lld bytes held after the gaps filled", (long long)atomic_load(&s->held));
		/* Before finish, the stream's chunks are what qachunk cut. */
		REQUIRE(stream_end(r->st), "the stream didn't end complete");
		scan_chunks *got = &r->st->cuts[0].chunks;
		CHECK(got->n == want.n, "file %zu: %zu chunks, want %zu", i, got->n, want.n);
		for (size_t c = 0; c < got->n && c < want.n; c++)
			CHECK(got->v[c].off == want.v[c].off && got->v[c].n == want.v[c].n &&
			          memcmp(got->v[c].name, want.v[c].name, 32) == 0,
			      "file %zu chunk %zu differs from qachunk's", i, c);
		/* stream_end already cut the last chunk; finish's after-read check
		 * then ends it again, which adds nothing. */
		scan_reading_finish(r, SCAN_END_COMPLETE, NULL);
		CHECK(atomic_load(&f->state) == ST_DONE, "file %zu isn't done", i);
		uint8_t cid[16];
		scan_content_id(f->m.size, &want, cid);
		CHECK(memcmp(cid, f->cid, 16) == 0, "file %zu's content id differs", i);
		vec_free(&want);
		free(order);
		free(buf);
		free(data);
		free(path);
	}
	CHECK(atomic_load(&s->c.chunks) == want_chunks, "%lld chunks counted, want %lld",
	      (long long)atomic_load(&s->c.chunks), (long long)want_chunks);
	CHECK(atomic_load(&s->c.files_read) == (int64_t)p.files.n, "%lld files read",
	      (long long)atomic_load(&s->c.files_read));
	CHECK(s->active.n == 0, "%zu files still on the display", s->active.n);
	scan_file *copy = p.files.v[p.files.n - 1], *orig = p.files.v[6];
	CHECK(atomic_load(&copy->dup_bytes) == copy->m.size && atomic_load(&orig->dup_bytes) == 0,
	      "the copy's duplicate bytes %lld, the original's %lld", (long long)atomic_load(&copy->dup_bytes),
	      (long long)atomic_load(&orig->dup_bytes));
	vec_free(&p.files);
	scan_free(s);
}

/* reader_endings: every way a file read through reader.h can end: a read
 * that failed (one error, unreadable), another file found at open (changed,
 * an "open" error), a short read (changed, a "read" error), given up (not
 * reached, nothing logged), and a file that changed after its last read (the
 * after-read check). What a dropped file held goes back to the hold. */
TEST(reader_endings)
{
	char *root = P("%s/tree", temp_dir());
	const char *names[] = {"a-fail", "b-other", "c-short", "d-given-up", "e-touched"};
	for (size_t i = 0; i < QC_LEN(names); i++) {
		char *p = P("%s/%s", root, names[i]);
		write_gen(p, 7100 + i, 200000);
		free(p);
	}
	prepared p = prepare_walked(root, SCAN_FULL);
	scan *s = p.s;
	REQUIRE(p.files.n == 5);
	uint8_t *buf = xmalloc(200000);
	qerr err = {0};
	/* a: a failed read, after bytes past a gap were held. */
	scan_reading *r = scan_reading_begin(s, p.files.v[0]);
	REQUIRE(scan_reading_open(r, NULL, &err) >= 0);
	REQUIRE(scan_reading_read_at(r, buf, 100000, 100000, &err) == 100000);
	scan_reading_feed(r, 100000, buf, 100000);
	CHECK(atomic_load(&s->held) == 100000, "%lld held", (long long)atomic_load(&s->held));
	qerr eio = {0};
	qerr_set(&eio, EIO, "input/output error");
	scan_reading_finish(r, SCAN_END_UNREADABLE, &eio);
	CHECK(atomic_load(&s->held) == 0, "a dropped file kept %lld bytes in the hold", (long long)atomic_load(&s->held));
	/* b: another file is there at open. */
	char *bp = P("%s/b-other", root), *bn = P("%s/b-other.new", root);
	write_gen(bn, 1, 10);
	REQUIRE(rename(bn, bp) == 0);
	r = scan_reading_begin(s, p.files.v[1]);
	bool changed = false;
	CHECK(scan_reading_open(r, &changed, &err) < 0 && changed, "the open didn't find another file");
	scan_reading_finish(r, SCAN_END_CHANGED, &err);
	/* c: a short read. */
	r = scan_reading_begin(s, p.files.v[2]);
	REQUIRE(scan_reading_open(r, NULL, &err) >= 0);
	scan_reading_finish(r, SCAN_END_CHANGED, NULL);
	/* d: given up part way. */
	r = scan_reading_begin(s, p.files.v[3]);
	REQUIRE(scan_reading_open(r, NULL, &err) >= 0);
	REQUIRE(scan_reading_read_at(r, buf, 1000, 0, &err) == 1000);
	scan_reading_feed(r, 0, buf, 1000);
	scan_reading_finish(r, SCAN_END_GIVEN_UP, NULL);
	/* e: read whole, then its modification time moves before the end. */
	r = scan_reading_begin(s, p.files.v[4]);
	REQUIRE(scan_reading_open(r, NULL, &err) >= 0);
	REQUIRE(scan_reading_read_at(r, buf, 200000, 0, &err) == 200000);
	scan_reading_feed(r, 0, buf, 200000);
	char *ep = P("%s/e-touched", root);
	struct timespec ts[2] = {{0, UTIME_OMIT}, {12345, 0}};
	REQUIRE(utimensat(AT_FDCWD, ep, ts, 0) == 0);
	scan_reading_finish(r, SCAN_END_COMPLETE, NULL);
	uint32_t want[] = {ST_UNREADABLE, ST_CHANGED, ST_CHANGED, ST_FOUND, ST_CHANGED};
	for (size_t i = 0; i < 5; i++)
		CHECK(atomic_load(&p.files.v[i]->state) == want[i], "%s: state %u, want %u", names[i],
		      atomic_load(&p.files.v[i]->state), want[i]);
	CHECK(atomic_load(&s->c.unreadable) == 1 && atomic_load(&s->c.changed) == 3, "%lld unreadable, %lld changed",
	      (long long)atomic_load(&s->c.unreadable), (long long)atomic_load(&s->c.changed));
	CHECK(errlog_count(s->errs) == 4, "%lld errors, want 4 (none for the one given up)",
	      (long long)errlog_count(s->errs));
	CHECK(s->active.n == 0 && atomic_load(&s->held) == 0, "%zu on the display, %lld held", s->active.n,
	      (long long)atomic_load(&s->held));
	free(buf);
	vec_free(&p.files);
	scan_free(s);
}

typedef struct {
	uint8_t (*names)[16];
	size_t n;
} name_set;

static void add_name(const scan_entry *e, void *arg)
{
	name_set *ns = arg;
	ns->names = xrealloc(ns->names, (ns->n + 1) * sizeof *ns->names);
	memcpy(ns->names[ns->n++], e->name, 16);
}

static int by_name16(const void *a, const void *b) { return memcmp(a, b, 16); }

/* names_of_run runs a full scan of root, with key (NULL: a fresh random
 * one), and returns its distinct chunks' names, sorted. */
static name_set names_of_run(const char *root, const uint8_t *key)
{
	scan_options o = opts(NULL, temp_dir(), root, NULL);
	o.ignore_noatime = true;
	scan_hooks h = {.key = key};
	o.hooks = key ? &h : NULL;
	exit_refusal *ref = NULL;
	scan *s = scan_prepare(&o, &ref);
	REQUIRE(s != NULL, "refused");
	REQUIRE(scan_run(s) == 0);
	name_set ns = {0};
	index_each(s->idx, add_name, &ns);
	qsort(ns.names, ns.n, 16, by_name16);
	scan_free(s);
	return ns;
}

static bool same_names(name_set a, name_set b) { return a.n == b.n && memcmp(a.names, b.names, a.n * 16) == 0; }

/* fresh_key_per_scan: each scan cuts under a fresh random key (v8
 * Behavior 8), so two scans of the same file cut it differently; under one
 * key, they cut it the same. */
TEST(fresh_key_per_scan)
{
	char *root = P("%s/tree", temp_dir());
	char *f = P("%s/big.bin", root);
	write_gen(f, 7200, 4 << 20);
	name_set a = names_of_run(root, NULL), b = names_of_run(root, NULL);
	CHECK(a.n > 10 && b.n > 10, "%zu and %zu chunks", a.n, b.n);
	CHECK(!same_names(a, b), "two scans with fresh keys cut the same chunks");
	name_set c = names_of_run(root, test_key), d = names_of_run(root, test_key);
	CHECK(same_names(c, d), "two scans under one key cut different chunks");
	free(a.names);
	free(b.names);
	free(c.names);
	free(d.names);
}

/* chunker_toeplitz: QCLONE_CHUNKER=toeplitz picks the Toeplitz hash (for
 * measurements), which the dup log's header names; the option overrides the
 * environment. */
TEST(chunker_toeplitz)
{
	char *root = P("%s/tree", temp_dir());
	char *f = P("%s/f.bin", root);
	write_gen(f, 7300, 300000);
	setenv("QCLONE_CHUNKER", "toeplitz", 1);
	char *out = temp_dir();
	scan_options o = opts(NULL, out, root, NULL);
	o.ignore_noatime = true;
	o.duplog = P("%s/dup.jsonl", out);
	run_out r = run_scan(o, NULL);
	REQUIRE(r.s != NULL && r.code == 0, "exit %d\n%s", r.code, r.term);
	CHECK(r.s->hash == QAC_TOEPLITZ, "the hash is %d", r.s->hash);
	jlines ls = log_lines(o.duplog);
	CHECK(jstr(ls.v[0], "chunker") && str_has_prefix(jstr(ls.v[0], "chunker"), "chk-phte toeplitz "),
	      "the header's chunker: %s", jstr(ls.v[0], "chunker"));
	jlines_free(&ls);
	run_free(&r);
	o = opts(NULL, temp_dir(), root, NULL);
	o.ignore_noatime = true;
	o.chunker_hash = QAC_GOLDILOCKS;
	r = run_scan(o, NULL);
	CHECK(r.s != NULL && r.s->hash == QAC_GOLDILOCKS, "the option didn't override the environment");
	run_free(&r);
	unsetenv("QCLONE_CHUNKER");
	o = opts(NULL, temp_dir(), root, NULL);
	o.ignore_noatime = true;
	r = run_scan(o, NULL);
	CHECK(r.s != NULL && r.s->hash == QAC_GOLDILOCKS, "Goldilocks isn't the default");
	run_free(&r);
}
