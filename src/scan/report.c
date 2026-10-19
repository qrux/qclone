/* report.c: the files grouped into contents, and everything counted once
 * the reads have stopped (5.9-5.11): what the summary and the dup log's
 * footer say. */
#include "scan/internal.h"

/* included: f's content is known, so it's in an entry. */
static bool included(scan_file *f, bool walked)
{
	switch (atomic_load(&f->state)) {
	case ST_DONE:
		return true;
	case ST_UNIQUE:
		return walked;
	}
	return false;
}

static int by_key(const void *a, const void *b)
{
	const scan_file *x = *(scan_file *const *)a, *y = *(scan_file *const *)b;
	return x->key < y->key ? -1 : x->key > y->key;
}

static _Thread_local bool full_sort;

/* sort_rows: by wasted space, biggest first (in a full scan the chunk
 * column, then the whole-copy column; in files-only the whole-copy column),
 * then by files, then by name, byte by byte (5.11.10). */
static int by_row(const void *pa, const void *pb)
{
	const scan_row *a = pa, *b = pb;
	if (full_sort && a->wasted_chunks != b->wasted_chunks)
		return a->wasted_chunks > b->wasted_chunks ? -1 : 1;
	if (a->wasted_files != b->wasted_files)
		return a->wasted_files > b->wasted_files ? -1 : 1;
	if (a->files != b->files)
		return a->files > b->files ? -1 : 1;
	return strcmp(a->name, b->name);
}

static void sort_rows(scan_rows *rs, bool full)
{
	full_sort = full; /* qsort has no context argument */
	if (rs->n > 1)
		qsort(rs->v, rs->n, sizeof *rs->v, by_row);
}

static int by_entry_order(const void *pa, const void *pb)
{
	const scan_content *a = *(scan_content *const *)pa, *b = *(scan_content *const *)pb;
	if (a->paths != b->paths)
		return a->paths > b->paths ? -1 : 1;
	if (a->size != b->size)
		return a->size > b->size ? -1 : 1;
	return strcmp(a->first, b->first);
}

typedef struct {
	scan_content *c;
	size_t i;
} ranked;

static int by_waste(const void *pa, const void *pb)
{
	const ranked *x = pa, *y = pb;
	const scan_content *a = x->c, *b = y->c;
	if (a->wasted != b->wasted)
		return a->wasted > b->wasted ? -1 : 1;
	if (a->paths != b->paths)
		return a->paths > b->paths ? -1 : 1;
	int c = strcmp(a->first, b->first);
	if (c != 0)
		return c;
	return x->i < y->i ? -1 : x->i > y->i; /* stable */
}

static void count_entry(const scan_entry *e, void *arg)
{
	scan_chunk_totals *ct = arg;
	ct->distinct++;
	ct->distinct_bytes += e->n;
	ct->revfs_on_disk_4k += ((int64_t)e->n + SCAN_FRAME_OVERHEAD + 4095) / 4096 * 4096;
}

/* scan_build_report groups the files into contents and counts
 * everything. */
scan_report *scan_build_report(scan *s)
{
	int stop = scan_stopped(s);
	scan_report *rep = xcalloc(1, sizeof *rep);
	rep->complete = stop == STOP_NONE;
	rep->stopped_by = stop;
	rep->walked = atomic_load(&s->walk_done);
	scan_kmap by_key_map;
	kmap_init(&by_key_map);
	size_t n = ft_len(s->ft);
	for (size_t i = 0; i < n; i++) {
		scan_file *f = ft_get(s->ft, (uint32_t)i);
		f->rep_content = NULL;
		f->rep_first = f->rep_last = -1;
		if (!included(f, rep->walked)) {
			uint32_t st = atomic_load(&f->state);
			if (st == ST_FOUND || (st == ST_UNIQUE && !rep->walked)) {
				rep->totals.not_reached++;
				rep->totals.not_reached_bytes += f->m.size;
			}
			continue;
		}
		scan_content *c = NULL;
		if (atomic_load(&f->state) != ST_UNIQUE) {
			uint8_t key[24];
			memcpy(key, &f->m.size, 8);
			memcpy(key + 8, f->cid, 16);
			c = kmap_get(&by_key_map, key);
			if (c == NULL) {
				c = xcalloc(1, sizeof *c);
				c->size = f->m.size;
				kmap_put(&by_key_map, key, c);
				vec_push(&rep->contents, c);
			}
		} else {
			c = xcalloc(1, sizeof *c);
			c->size = f->m.size;
			vec_push(&rep->contents, c);
		}
		vec_push(&c->files, f);
	}
	kmap_free(&by_key_map);
	scan_content **all = rep->contents.v;
	size_t nall = rep->contents.n;
	for (size_t k = 0; k < nall; k++) {
		scan_content *c = all[k];
		if (c->files.n > 1)
			qsort(c->files.v, c->files.n, sizeof *c->files.v, by_key);
		for (size_t i = 0; i < c->files.n; i++) {
			c->files.v[i]->rep_original = (int32_t)i;
			c->files.v[i]->rep_content = c;
		}
	}
	if (rep->complete) {
		scan_clone_check(s, all, nall);
	} else {
		for (size_t i = 0; i < s->roots.n; i++)
			s->roots.v[i]->clone_check = s->roots.v[i]->fs_can_clone ? "not-run" : "skipped";
	}
	scan_totals *t = &rep->totals;
	bool full = s->opt.mode == SCAN_FULL;
	int64_t chunk_waste_all = 0, shared_dup_all = 0;
	for (size_t k = 0; k < nall; k++) {
		scan_content *c = all[k];
		for (size_t i = 0; i < c->files.n; i++) {
			scan_file *f = c->files.v[i];
			if (!rep->complete && f->clone && i > 0) {
				f->unknown = true; /* no clone check in a partial log (5.15.12) */
				f->shared = 0;
			}
			if (f->unknown)
				t->clone_unknown++;
			int64_t waste = 0;
			if (i > 0) {
				waste = f->m.size;
				if (!f->unknown)
					waste -= f->shared;
			}
			f->rep_waste = waste;
			c->wasted += waste;
			if (f->m.size > 0 && !f->unknown) {
				if (f->shared == f->m.size) {
					t->clones++;
					t->clone_bytes_whole += f->shared;
				} else if (f->shared > 0) {
					t->edited_clones++;
					t->clone_bytes_edited += f->shared;
				}
				t->clone_bytes += f->shared;
			}
			if (full) {
				int64_t cw = atomic_load(&f->dup_bytes);
				if (!f->unknown) {
					cw -= f->shared_dup;
					shared_dup_all += f->shared_dup;
				}
				cw = QC_MAX(cw, 0);
				f->rep_chunk_waste = cw;
				chunk_waste_all += cw;
				if (f->unknown)
					rep->clone_unk_b += cw;
			} else if (f->unknown) {
				rep->clone_unk_b += waste;
			}
		}
	}
	rep->paths_kept = s->duplog != NULL;
	pthread_mutex_lock(&s->paths_mu);
	size_t np = s->paths.n;
	rep->next = xmalloc((np + 1) * sizeof *rep->next);
	int32_t *ext_row = xmalloc((s->ext_names.n + 1) * sizeof *ext_row);
	for (size_t i = 0; i < s->ext_names.n; i++)
		ext_row[i] = -1;
	scan_row size_rows[SCAN_BUCKETS] = {0};
	for (size_t i = 0; i < np; i++) {
		scan_path_rec *p = &s->paths.v[i];
		scan_file *f = p->file;
		rep->next[i] = -1;
		scan_content *c = f->rep_content;
		if (c == NULL)
			continue;
		c->paths++;
		t->paths++;
		t->bytes += f->m.size;
		if (f->m.size == 0)
			t->empty_paths++;
		int64_t pw = 0;
		if ((int32_t)i == f->min)
			pw = f->rep_waste;
		else
			t->link_paths++;
		t->wasted_files += pw;
		if (ext_row[p->ext] < 0) {
			ext_row[p->ext] = (int32_t)rep->ext.n;
			scan_row r = {.name = xstrdup(s->ext_names.v[p->ext])};
			vec_push(&rep->ext, r);
		}
		scan_row *er = &rep->ext.v[ext_row[p->ext]];
		scan_row *sr = &size_rows[scan_bucket_of(f->m.size)];
		er->files++;
		er->bytes += f->m.size;
		er->wasted_files += pw;
		sr->files++;
		sr->bytes += f->m.size;
		sr->wasted_files += pw;
		if ((int32_t)i == f->min && full) {
			er->wasted_chunks += f->rep_chunk_waste;
			sr->wasted_chunks += f->rep_chunk_waste;
		}
		if (rep->paths_kept) {
			if (f->rep_last >= 0)
				rep->next[f->rep_last] = (int32_t)i;
			else
				f->rep_first = (int32_t)i;
			f->rep_last = (int32_t)i;
		}
	}
	pthread_mutex_unlock(&s->paths_mu);
	free(ext_row);
	for (size_t k = 0; k < nall; k++) {
		scan_content *c = all[k];
		t->inodes += (int64_t)c->files.n;
		t->contents++;
		if (c->paths > 1) {
			t->groups++;
			t->extra_copies += c->paths - 1;
		}
		char *first = NULL;
		for (size_t i = 0; i < c->files.n; i++) {
			char *p = scan_path_of(s, c->files.v[i]->min);
			if (first == NULL || strcmp(p, first) < 0) {
				free(first);
				first = p;
			} else {
				free(p);
			}
		}
		c->first = first ? first : xstrdup("");
	}
	for (int i = 0; i < SCAN_BUCKETS; i++)
		if (size_rows[i].files > 0) {
			size_rows[i].name = xstrdup(scan_bucket_names[i]);
			vec_push(&rep->size, size_rows[i]);
		}
	sort_rows(&rep->ext, full);
	sort_rows(&rep->size, full);
	if (nall > 1)
		qsort(all, nall, sizeof *all, by_entry_order);
	ranked *dups = xmalloc((nall + 1) * sizeof *dups);
	size_t nd = 0;
	for (size_t k = 0; k < nall; k++)
		if (all[k]->paths > 1) {
			dups[nd] = (ranked){all[k], nd};
			nd++;
		}
	if (nd > 1)
		qsort(dups, nd, sizeof *dups, by_waste);
	for (size_t k = 0; k < nd && k < 10; k++)
		vec_push(&rep->top, dups[k].c);
	free(dups);
	t->records_files = atomic_load(&s->c.record_files);
	t->records_dirs = atomic_load(&s->c.record_dirs);
	t->records_links = atomic_load(&s->c.record_links);
	t->not_read_dataless = atomic_load(&s->c.dataless);
	t->unreadable = atomic_load(&s->c.unreadable);
	t->changed = atomic_load(&s->c.changed);
	t->errors = errlog_count(s->errs);
	t->bytes_read = atomic_load(&s->c.bytes_read);
	t->bytes_skipped = atomic_load(&s->c.bytes_skipped);
	if (full) {
		scan_chunk_totals *ct = &rep->chunks;
		ct->chunks = atomic_load(&s->c.chunks);
		ct->bytes = atomic_load(&s->c.chunk_bytes);
		ct->wasted_chunks = chunk_waste_all;
		ct->shared_dup_bytes = shared_dup_all;
		index_each(s->idx, count_entry, ct);
		ct->revfs_objects = ct->distinct;
		ct->revfs_object_bytes = ct->distinct_bytes + SCAN_FRAME_OVERHEAD * ct->distinct;
		rep->has_chunks = true;
	}
	return rep;
}

void scan_report_free(scan_report *rep)
{
	if (rep == NULL)
		return;
	for (size_t k = 0; k < rep->contents.n; k++) {
		vec_free(&rep->contents.v[k]->files);
		free(rep->contents.v[k]->first);
		free(rep->contents.v[k]);
	}
	vec_free(&rep->contents);
	for (size_t i = 0; i < rep->ext.n; i++)
		free(rep->ext.v[i].name);
	for (size_t i = 0; i < rep->size.n; i++)
		free(rep->size.v[i].name);
	vec_free(&rep->ext);
	vec_free(&rep->size);
	vec_free(&rep->top);
	free(rep->next);
	free(rep);
}
