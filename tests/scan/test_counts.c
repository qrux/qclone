/* test_counts.c: Go's counts_test.go (10.11): every count the footer gives,
 * against a slow reimplementation's, with 1, 4 and 32 readers, and with
 * files finishing in a shuffled order.
 *
 * The reimplementation: a sorted walk, the files' bytes themselves to tell
 * contents and chunks apart (Go used SHA-256), qachunk's qac_cuts under the
 * test's key for the chunks (Go used cdc.Cuts), owners by first occurrence
 * in canonical order, and, on a file system that clones, each file's bytes
 * over the physical blocks of files before it, by brute force. */
#include "counts.h"

#include "extent/extent.h"

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>

/* ref_file is one file as the slow reimplementation sees it. */
typedef struct {
	int key;
	strvec paths;
	int64_t size;
	uint8_t *data;
	int64_t dup;
	scan_spans runs;
	int64_t shared;
	scan_spans shared_r; /* its logical ranges over earlier files' blocks */
	bool unknown;
	bool involve;
} ref_file;

typedef VEC(ref_file *) ref_files;

struct ino_entry {
	uint64_t dev, ino;
	ref_file *f;
};

typedef struct {
	ref_files files;
	VEC(struct ino_entry) inodes;
	int pos;
} walk_ref;

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* walk is Go's filepath.Walk: lexical order, links not followed. */
static void walk(walk_ref *w, const char *p)
{
	struct stat st;
	if (lstat(p, &st) != 0)
		return;
	if (S_ISREG(st.st_mode)) {
		w->pos++;
		for (size_t i = 0; i < w->inodes.n; i++)
			if (w->inodes.v[i].dev == (uint64_t)st.st_dev && w->inodes.v[i].ino == (uint64_t)st.st_ino) {
				strvec_push(&w->inodes.v[i].f->paths, p);
				return;
			}
		size_t n;
		uint8_t *data = read_all(p, &n);
		if (data == NULL)
			return; /* unreadable: in no count */
		ref_file *f = xcalloc(1, sizeof *f);
		f->key = w->pos;
		strvec_push(&f->paths, p);
		f->size = (int64_t)n;
		f->data = data;
		vec_push(&w->inodes, ((struct ino_entry){(uint64_t)st.st_dev, (uint64_t)st.st_ino, f}));
		vec_push(&w->files, f);
		return;
	}
	if (!S_ISDIR(st.st_mode))
		return;
	DIR *d = opendir(p);
	if (d == NULL)
		return;
	strvec names = {0};
	struct dirent *de;
	while ((de = readdir(d)) != NULL)
		if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
			strvec_push(&names, de->d_name);
	closedir(d);
	qsort(names.v, names.n, sizeof *names.v, by_name);
	for (size_t i = 0; i < names.n; i++) {
		char *c = P("%s/%s", p, names.v[i]);
		walk(w, c);
		free(c);
	}
	strvec_free(&names);
}

/* chunk_set finds chunks by their bytes: the first occurrence of each. */
typedef struct {
	ref_file *f;
	int64_t off, n;
} occ;

typedef struct {
	u64map m; /* hash of the bytes -> VEC of occ */
} chunk_set;

typedef VEC(occ) occ_vec;

static occ *chunk_find(chunk_set *cs, ref_file *f, int64_t off, int64_t n)
{
	uint64_t h = hash_bytes(f->data + off, (size_t)n) ^ (uint64_t)n;
	bool found;
	occ_vec *v = u64map_get(&cs->m, h, &found);
	if (v != NULL)
		for (size_t i = 0; i < v->n; i++)
			if (v->v[i].n == n && memcmp(v->v[i].f->data + v->v[i].off, f->data + off, (size_t)n) == 0)
				return &v->v[i];
	return NULL;
}

static void chunk_add(chunk_set *cs, ref_file *f, int64_t off, int64_t n)
{
	uint64_t h = hash_bytes(f->data + off, (size_t)n) ^ (uint64_t)n;
	bool found;
	occ_vec *v = u64map_get(&cs->m, h, &found);
	if (v == NULL) {
		v = xcalloc(1, sizeof *v);
		u64map_put(&cs->m, h, v);
	}
	vec_push(v, ((occ){f, off, n}));
}

static void chunk_set_free(chunk_set *cs)
{
	for (size_t i = 0; i < cs->m.cap; i++)
		if (cs->m.used[i] == 1) {
			occ_vec *v = cs->m.vals[i];
			vec_free(v);
			free(v);
		}
	u64map_free(&cs->m);
}

static int64_t span_overlap(const scan_spans *a, const scan_spans *b)
{
	int64_t n = 0;
	for (size_t i = 0, j = 0; i < a->n && j < b->n;) {
		int64_t lo = QC_MAX(a->v[i].off, b->v[j].off);
		int64_t hi = QC_MIN(a->v[i].off + a->v[i].n, b->v[j].off + b->v[j].n);
		if (hi > lo)
			n += hi - lo;
		if (a->v[i].off + a->v[i].n < b->v[j].off + b->v[j].n)
			i++;
		else
			j++;
	}
	return n;
}

static void ext_add(ref_counts *rc, const char *name, int64_t files, int64_t bytes, int64_t wf, int64_t wc)
{
	for (size_t i = 0; i < rc->ext.n; i++)
		if (strcmp(rc->ext.v[i].name, name) == 0) {
			rc->ext.v[i].files += files;
			rc->ext.v[i].bytes += bytes;
			rc->ext.v[i].wasted_files += wf;
			rc->ext.v[i].wasted_chunks += wc;
			return;
		}
	ext_row r = {.files = files, .bytes = bytes, .wasted_files = wf, .wasted_chunks = wc};
	snprintf(r.name, sizeof r.name, "%s", name);
	vec_push(&rc->ext, r);
}

static int by_ext(const void *a, const void *b) { return strcmp(((const ext_row *)a)->name, ((const ext_row *)b)->name); }

ref_counts reference(const char *root, bool can_clone)
{
	walk_ref w = {0};
	walk(&w, root);
	ref_counts rc = {0};
	qac_key *k = test_qac_key();
	qac_params p = qac_params_default();
	chunk_set cs = {0};
	u64map_init(&cs.m);
	/* Chunks: the first occurrence in canonical order (file, then offset)
	 * is the original; every other is a duplicate. */
	for (size_t i = 0; i < w.files.n; i++) {
		ref_file *f = w.files.v[i];
		size_t cap = (size_t)f->size / 1000 + 16;
		uint64_t *ends = xmalloc(cap * sizeof *ends);
		size_t nc = qac_cuts(k, &p, f->data, (size_t)f->size, ends, cap);
		REQUIRE(nc <= cap);
		int64_t prev = 0;
		for (size_t c = 0; c < nc; c++) {
			int64_t end = (int64_t)ends[c], n = end - prev;
			rc.chunks++;
			occ *orig = chunk_find(&cs, f, prev, n);
			if (orig != NULL) {
				f->dup += n;
				vec_push(&f->runs, ((scan_span){prev, n}));
				f->involve = true;
				orig->f->involve = true;
			} else {
				chunk_add(&cs, f, prev, n);
				rc.distinct++;
				rc.distinct_bytes += n;
			}
			prev = end;
		}
		free(ends);
		rc.chunk_bytes += f->size;
	}
	chunk_set_free(&cs);
	qac_key_free(k);
	/* Clones: on a cloning file system, an involved file's bytes over blocks
	 * an earlier involved file uses. */
	if (can_clone) {
		scan_spans seen = {0}; /* physical: off = start, n = end */
		for (size_t i = 0; i < w.files.n; i++) {
			ref_file *f = w.files.v[i];
			if (!f->involve)
				continue;
			int fd = open(f->paths.v[0], O_RDONLY);
			extent_vec es = {0};
			if (fd < 0 || extent_map(fd, f->size, false, &es, NULL) != 0) {
				if (fd >= 0)
					close(fd);
				f->unknown = true;
				vec_free(&es);
				continue;
			}
			close(fd);
			scan_spans sh = {0};
			for (size_t e = 0; e < es.n; e++)
				for (size_t k2 = 0; k2 < seen.n; k2++) {
					int64_t lo = QC_MAX(es.v[e].physical, seen.v[k2].off);
					int64_t hi = QC_MIN(extent_end(es.v[e]), seen.v[k2].n);
					if (hi > lo)
						vec_push(&sh, ((scan_span){es.v[e].logical + lo - es.v[e].physical, hi - lo}));
				}
			scan_merge_runs(&sh);
			f->shared_r = sh;
			for (size_t j = 0; j < sh.n; j++)
				f->shared += sh.v[j].n;
			for (size_t e = 0; e < es.n; e++)
				vec_push(&seen, ((scan_span){es.v[e].physical, extent_end(es.v[e])}));
			vec_free(&es);
		}
		vec_free(&seen);
	}
	/* Contents, in canonical order within each. */
	bool *done = xcalloc(w.files.n + 1, 1);
	for (size_t i = 0; i < w.files.n; i++) {
		if (done[i])
			continue;
		ref_files fs = {0};
		for (size_t j = i; j < w.files.n; j++) {
			ref_file *a = w.files.v[i], *b = w.files.v[j];
			if (!done[j] && a->size == b->size && memcmp(a->data, b->data, (size_t)a->size) == 0) {
				done[j] = true;
				vec_push(&fs, b);
			}
		}
		rc.contents++;
		int64_t paths = 0;
		for (size_t j = 0; j < fs.n; j++)
			paths += (int64_t)fs.v[j]->paths.n;
		if (paths > 1) {
			rc.groups++;
			rc.extra_copies += paths - 1;
		}
		for (size_t j = 0; j < fs.n; j++) {
			ref_file *f = fs.v[j];
			if (f->unknown)
				rc.clone_unknown++;
			int64_t waste = 0;
			if (j > 0) {
				waste = f->size;
				if (!f->unknown)
					waste -= f->shared;
			}
			int64_t cw = f->dup;
			if (!f->unknown) {
				scan_spans runs = {0};
				for (size_t r = 0; r < f->runs.n; r++)
					vec_push(&runs, f->runs.v[r]);
				scan_merge_runs(&runs);
				cw -= span_overlap(&f->shared_r, &runs);
				vec_free(&runs);
			}
			cw = QC_MAX(cw, (int64_t)0);
			if (f->size > 0 && !f->unknown) {
				if (f->shared == f->size)
					rc.clones++;
				else if (f->shared > 0)
					rc.edited_clones++;
				rc.clone_bytes += f->shared;
			}
			qsort(f->paths.v, f->paths.n, sizeof *f->paths.v, by_name);
			rc.inodes++;
			rc.wasted_files += waste;
			for (size_t pi = 0; pi < f->paths.n; pi++) {
				rc.paths++;
				rc.bytes += f->size;
				if (f->size == 0)
					rc.empty_paths++;
				if (pi > 0)
					rc.link_paths++;
				const char *base = strrchr(f->paths.v[pi], '/');
				char e[16];
				scan_ext_of(base ? base + 1 : f->paths.v[pi], e);
				ext_add(&rc, e, 1, f->size, pi == 0 ? waste : 0, pi == 0 ? cw : 0);
				if (pi == 0)
					rc.wasted_chunks += cw;
			}
		}
		vec_free(&fs);
	}
	free(done);
	for (size_t i = 0; i < w.files.n; i++) {
		ref_file *f = w.files.v[i];
		strvec_free(&f->paths);
		free(f->data);
		vec_free(&f->runs);
		vec_free(&f->shared_r);
		free(f);
	}
	vec_free(&w.files);
	vec_free(&w.inodes);
	qsort(rc.ext.v, rc.ext.n, sizeof *rc.ext.v, by_ext);
	return rc;
}

ref_counts footer_counts(const char *path)
{
	jlines ls = log_lines(path);
	REQUIRE(ls.n > 0);
	jv *ft = ls.v[ls.n - 1];
	REQUIRE(jstr(ft, "t") && strcmp(jstr(ft, "t"), "footer") == 0, "the last line isn't the footer");
	jv *tot = json_get(ft, "totals"), *ch = json_get(ft, "chunks");
#define N(m, k) ((int64_t)jnum(m, k))
	ref_counts rc = {
	    .paths = N(tot, "paths"),
	    .inodes = N(tot, "inodes"),
	    .contents = N(tot, "contents"),
	    .groups = N(tot, "groups"),
	    .extra_copies = N(tot, "extra_copies"),
	    .bytes = N(tot, "bytes"),
	    .wasted_files = N(tot, "wasted_files"),
	    .link_paths = N(tot, "link_paths"),
	    .clones = N(tot, "clones"),
	    .edited_clones = N(tot, "edited_clones"),
	    .clone_bytes = N(tot, "clone_bytes"),
	    .clone_unknown = N(tot, "clone_unknown"),
	    .empty_paths = N(tot, "empty_paths"),
	};
	if (ch != NULL && ch->t == J_OBJ) {
		rc.chunks = N(ch, "chunks");
		rc.distinct = N(ch, "distinct");
		rc.chunk_bytes = N(ch, "bytes");
		rc.distinct_bytes = N(ch, "distinct_bytes");
		rc.wasted_chunks = N(ch, "wasted_chunks");
	}
	jv *ext = json_get(json_get(ft, "tables"), "ext");
	for (size_t i = 0; ext != NULL && i < ext->n; i++) {
		jv *m = ext->items[i];
		ext_add(&rc, jstr(m, "row"), N(m, "files"), N(m, "bytes"), N(m, "wasted_files"), N(m, "wasted_chunks"));
	}
#undef N
	jlines_free(&ls);
	qsort(rc.ext.v, rc.ext.n, sizeof *rc.ext.v, by_ext);
	return rc;
}

char *counts_text(const ref_counts *c)
{
	sbuf b = {0};
	sb_printf(&b,
	          "paths %lld inodes %lld contents %lld groups %lld extra %lld bytes %lld wasted %lld links %lld clones %lld "
	          "edited %lld clone_bytes %lld unknown %lld empty %lld chunks %lld distinct %lld chunk_bytes %lld "
	          "distinct_bytes %lld wasted_chunks %lld\n",
	          (long long)c->paths, (long long)c->inodes, (long long)c->contents, (long long)c->groups,
	          (long long)c->extra_copies, (long long)c->bytes, (long long)c->wasted_files, (long long)c->link_paths,
	          (long long)c->clones, (long long)c->edited_clones, (long long)c->clone_bytes, (long long)c->clone_unknown,
	          (long long)c->empty_paths, (long long)c->chunks, (long long)c->distinct, (long long)c->chunk_bytes,
	          (long long)c->distinct_bytes, (long long)c->wasted_chunks);
	for (size_t i = 0; i < c->ext.n; i++)
		sb_printf(&b, "  %s %lld %lld %lld %lld\n", c->ext.v[i].name, (long long)c->ext.v[i].files,
		          (long long)c->ext.v[i].bytes, (long long)c->ext.v[i].wasted_files,
		          (long long)c->ext.v[i].wasted_chunks);
	return sb_take(&b);
}

/* counts_match_reference: every count the footer gives, against the slow
 * reimplementation's, with 1, 4 and 32 readers, and with files finishing in
 * a shuffled order (10.11); apart from times, the log is the same whatever
 * order files finished in (5.11.9). */
TEST(counts_match_reference)
{
	fixture *fx = make_fixture(false, NULL);
	scan_volume v;
	REQUIRE(scan_statfs(fx->root, &v, NULL) == 0);
	ref_counts want = reference(fx->root, v.can_clone);
	if (v.can_clone && fx->cloned)
		REQUIRE(want.clones >= 1 && want.edited_clones >= 1,
		        "the reference found %lld whole and %lld edited clones; the fixture has one of each",
		        (long long)want.clones, (long long)want.edited_clones);
	char *wt = counts_text(&want);
	t_logf("reference: %s", wt);
	struct {
		int readers;
		bool shuffle;
	} cases[] = {{1, false}, {4, false}, {32, false}, {4, true}};
	jlines first = {0};
	for (size_t c = 0; c < QC_LEN(cases); c++) {
		char *out = temp_dir();
		recorder *rec = rec_new(fx->root, fx->fifo, NULL);
		scan_options o = opts(rec, out, fx->root, NULL);
		o.readers = cases[c].readers;
		o.tuner.max_readers = QC_MAX(cases[c].readers, 8);
		o.duplog = P("%s/dup.jsonl", out);
		scan_hooks h = hooks_key();
		h.shuffle = cases[c].shuffle;
		o.hooks = &h;
		run_out r = run_scan(o, rec);
		REQUIRE(r.s != NULL, "refused");
		CHECK(r.code == 1, "%d readers: exit %d\n%s", cases[c].readers, r.code, r.term); /* the unreadable file */
		ref_counts got = footer_counts(o.duplog);
		char *gt = counts_text(&got);
		CHECK(strcmp(gt, wt) == 0,
		      "%d readers, shuffle %d: the footer's counts differ from the reference's\ngot  %s\nwant %s",
		      cases[c].readers, cases[c].shuffle, gt, wt);
		free(gt);
		vec_free(&got.ext);
		jlines ls = log_lines(o.duplog);
		for (size_t i = 0; i < ls.n; i++) {
			json_del(ls.v[i], "started");
			json_del(ls.v[i], "stopped");
		}
		if (first.v == NULL) {
			first = ls;
		} else {
			bool same = ls.n == first.n;
			for (size_t i = 0; same && i < ls.n; i++)
				same = json_equal(ls.v[i], first.v[i]);
			CHECK(same, "%d readers, shuffle %d: the dup log isn't the same as the first run's", cases[c].readers,
			      cases[c].shuffle);
			jlines_free(&ls);
		}
		run_free(&r);
	}
	jlines_free(&first);
	free(wt);
	vec_free(&want.ext);
}
