/* test_clone.c: Go's clone_test.go (10.20): the clone check. v8: chunks are
 * counted with qachunk's qac_cuts under the test's key (Go's cdc.Cuts). */
#include "helpers.h"

#include <fcntl.h>
#include <unistd.h>

/* clone_tree is a 1 MiB file, a clone of it whose first 4 KiB were then
 * rewritten, a full clone of another file, and a plain copy of the
 * first. */
static char *clone_tree(bool *ok)
{
	char *root = P("%s/tree", temp_dir());
	char *a = P("%s/a-orig.bin", root), *b = P("%s/b-edited.bin", root);
	char *c = P("%s/c-full.bin", root), *d = P("%s/d-full-clone.bin", root);
	write_gen(a, 400, 1 << 20);
	write_gen(c, 401, 500000);
	*ok = clone_file(a, b) && clone_file(c, d);
	if (*ok) {
		int fd = open(b, O_WRONLY);
		uint8_t *g = gen(402, 4096);
		if (fd >= 0) {
			if (pwrite(fd, g, 4096, 0) != 4096)
				*ok = false;
			close(fd);
		}
		free(g);
	}
	free(a);
	free(b);
	free(c);
	free(d);
	return root;
}

static int64_t tot(const jv *ft, const char *k) { return (int64_t)jnum(json_get(ft, "totals"), k); }
static int64_t chunk_tot(const jv *ft, const char *k) { return (int64_t)jnum(json_get(ft, "chunks"), k); }

static size_t chunks_of(uint64_t seed, size_t n)
{
	uint8_t *b = gen(seed, n);
	qac_key *k = test_qac_key();
	qac_params p = qac_params_default();
	size_t c = qac_cuts(k, &p, b, n, NULL, 0);
	qac_key_free(k);
	free(b);
	return c;
}

typedef struct {
	jlines ls;
	jv *ft;
	char *term;
} one_run;

static one_run run1(const char *root, recorder *rec, scan_hooks *hooks)
{
	char *out = temp_dir();
	scan_options o = opts(rec, out, root, NULL);
	o.duplog = P("%s/dup.jsonl", out);
	o.hooks = hooks;
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL && r.code == 0, "exit %d\n%s", r.code, r.term);
	one_run res = {log_lines(o.duplog), NULL, xstrdup(r.term)};
	res.ft = res.ls.v[res.ls.n - 1];
	run_free(&r);
	return res;
}

static bool no_map_d(const char *p, void *ctx) { return str_has_suffix(p, "d-full-clone.bin"); }

/* clone_check: an edited clone wastes nothing at chunk level and its first
 * chunk is counted once; a full clone wastes nothing; a file whose extents
 * can't be read is unknown and counted as wasted; on a file system that
 * can't clone, nothing is looked up and shared bytes are 0, known. */
TEST(clone_check)
{
	bool ok;
	char *root = clone_tree(&ok);
	if (!ok)
		SKIP("this file system can't clone");
	scan_hooks h = hooks_key();
	one_run r = run1(root, rec_new(root, NULL), &h);
	CHECK(tot(r.ft, "clones") == 1 && tot(r.ft, "edited_clones") == 1 && tot(r.ft, "clone_unknown") == 0,
	      "clones %lld whole, %lld edited, %lld unknown; want 1, 1, 0", (long long)tot(r.ft, "clones"),
	      (long long)tot(r.ft, "edited_clones"), (long long)tot(r.ft, "clone_unknown"));
	CHECK(chunk_tot(r.ft, "wasted_chunks") == 0,
	      "wasted by shared chunks %lld; the edited clone and the full clone share their duplicate blocks, so 0",
	      (long long)chunk_tot(r.ft, "wasted_chunks"));
	CHECK(tot(r.ft, "wasted_files") == 0, "wasted by whole copies %lld; the only whole copy is a clone",
	      (long long)tot(r.ft, "wasted_files"));
	/* The edited clone's first chunk is new: a's chunks, c's, and one
	 * more. */
	int64_t want = (int64_t)(chunks_of(400, 1 << 20) + chunks_of(401, 500000) + 1);
	CHECK(chunk_tot(r.ft, "distinct") == want, "%lld distinct chunks, want %lld (the edited clone's first counted once)",
	      (long long)chunk_tot(r.ft, "distinct"), (long long)want);
	jlines_free(&r.ls);
	/* A file whose extents can't be read: unknown, counted as wasted. */
	scan_hooks nm = hooks_key();
	nm.no_map = no_map_d;
	r = run1(root, rec_new(root, NULL), &nm);
	CHECK(tot(r.ft, "clone_unknown") == 1 && tot(r.ft, "wasted_files") == 500000,
	      "unknown %lld, wasted %lld; want 1, 500000", (long long)tot(r.ft, "clone_unknown"),
	      (long long)tot(r.ft, "wasted_files"));
	CHECK(has_text(r.term, "clone status unknown: 1 file"), "the clone line doesn't say so:\n%s", r.term);
	jlines_free(&r.ls);
	/* hfs: no lookup; shared bytes 0, known; the check is skipped. */
	recorder *rec = rec_new(root, NULL);
	rec_set_vol(rec, vol("hfs", true, false, "/Volumes/Spinner"));
	r = run1(root, rec, &h);
	CHECK(tot(r.ft, "clones") == 0 && tot(r.ft, "clone_unknown") == 0 && tot(r.ft, "clone_bytes") == 0,
	      "on hfs: clones %lld, unknown %lld, shared %lld; want 0, 0, 0", (long long)tot(r.ft, "clones"),
	      (long long)tot(r.ft, "clone_unknown"), (long long)tot(r.ft, "clone_bytes"));
	const char *names[] = {"a-orig.bin", "b-edited.bin", "c-full.bin", "d-full-clone.bin"};
	for (size_t i = 0; i < QC_LEN(names); i++) {
		char *p = P("%s/%s", root, names[i]);
		int n = rec_opens(rec, p);
		CHECK(n == 1, "on hfs %s was opened %d times; once is to read it, and there must be no lookup", names[i], n);
		free(p);
	}
	jv *root0 = json_get(r.ft, "roots")->items[0];
	CHECK(jstr(root0, "clone_check") && strcmp(jstr(root0, "clone_check"), "skipped") == 0 &&
	          has_text(r.term, "skipped on root 1 (hfs can't clone)"),
	      "clone_check %s\n%s", jstr(root0, "clone_check"), r.term);
	CHECK(tot(r.ft, "wasted_files") == 500000, "on hfs the full clone's copy counts as wasted (%lld)",
	      (long long)tot(r.ft, "wasted_files"));
	jlines_free(&r.ls);
}
