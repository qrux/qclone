/* clone.c: the clone check (5.10.8-12): on file systems that can clone, the
 * bytes of each involved file whose physical blocks back a file earlier in
 * canonical-key order. */
#include "scan/internal.h"

#include <unistd.h>

/* physical is one extent of an involved file, for the sweep. */
typedef struct {
	int64_t start, end; /* on the device */
	int64_t logical;    /* where it starts in the file */
	scan_file *f;
	scan_spans shared_to; /* the logical ranges of it found shared */
} physical;

#define PHYSICAL_BYTES 80

typedef VEC(scan_file *) file_vec;

typedef struct {
	uint64_t dev;
	file_vec files;
} dev_files;

typedef struct {
	scan *s;
	scan_group *g;
	VEC(dev_files *) devs;
} group_devs;

static void clone_device(scan *s, scan_file **files, size_t n);

static int by_dev(const void *a, const void *b)
{
	uint64_t x = (*(dev_files *const *)a)->dev, y = (*(dev_files *const *)b)->dev;
	return x < y ? -1 : x > y;
}

static void *check_group(void *arg)
{
	group_devs *gd = arg;
	if (gd->devs.n > 1)
		qsort(gd->devs.v, gd->devs.n, sizeof *gd->devs.v, by_dev);
	for (size_t i = 0; i < gd->devs.n; i++)
		clone_device(gd->s, gd->devs.v[i]->files.v, gd->devs.v[i]->files.n);
	return NULL;
}

/* scan_clone_check finds, on file systems that can clone, the bytes of each
 * involved file whose physical blocks back a file earlier in canonical-key
 * order (5.10.8-12). It runs after every read has finished and before
 * anything is reported. Elsewhere nothing is looked up, and every file's
 * shared bytes are 0, known. */
void scan_clone_check(scan *s, scan_content **all, size_t nall)
{
	for (size_t i = 0; i < s->roots.n; i++)
		s->roots.v[i]->clone_check = s->roots.v[i]->fs_can_clone ? "done" : "skipped";
	VEC(dev_files *) by_dev_v = {0};
	for (size_t k = 0; k < nall; k++) {
		scan_content *c = all[k];
		size_t inodes = c->files.n;
		for (size_t i = 0; i < c->files.n; i++) {
			scan_file *f = c->files.v[i];
			if (!f->clone)
				continue;
			bool involved = atomic_load(&f->involved);
			if (s->opt.mode == SCAN_FILES_ONLY)
				involved = inodes > 1;
			if (!involved)
				continue;
			dev_files *d = NULL;
			for (size_t j = 0; j < by_dev_v.n && d == NULL; j++)
				if (by_dev_v.v[j]->dev == f->m.dev)
					d = by_dev_v.v[j];
			if (d == NULL) {
				d = xcalloc(1, sizeof *d);
				d->dev = f->m.dev;
				vec_push(&by_dev_v, d);
			}
			vec_push(&d->files, f);
		}
	}
	/* Per device: devices on different disk groups at the same time, one
	 * file at a time within a group (the lookups), then the sweep. */
	VEC(group_devs *) by_group = {0};
	for (size_t j = 0; j < by_dev_v.n; j++) {
		scan_group *g = by_dev_v.v[j]->files.v[0]->group;
		group_devs *gd = NULL;
		for (size_t k = 0; k < by_group.n && gd == NULL; k++)
			if (by_group.v[k]->g == g)
				gd = by_group.v[k];
		if (gd == NULL) {
			gd = xcalloc(1, sizeof *gd);
			gd->s = s;
			gd->g = g;
			vec_push(&by_group, gd);
		}
		vec_push(&gd->devs, by_dev_v.v[j]);
	}
	pthread_t *t = xcalloc(by_group.n + 1, sizeof *t);
	for (size_t k = 0; k < by_group.n; k++)
		t[k] = thread_start(check_group, by_group.v[k]);
	for (size_t k = 0; k < by_group.n; k++) {
		pthread_join(t[k], NULL);
		vec_free(&by_group.v[k]->devs);
		free(by_group.v[k]);
	}
	free(t);
	vec_free(&by_group);
	for (size_t j = 0; j < by_dev_v.n; j++) {
		vec_free(&by_dev_v.v[j]->files);
		free(by_dev_v.v[j]);
	}
	vec_free(&by_dev_v);
}

/* extents_for is f's extents for the clone check: a spinning disk's from the
 * walk; otherwise looked up again on a descriptor opened as for reading,
 * which must show the file as it was read, without asking the kernel to
 * flush anything (extent_map with sync false). False when they can't be seen
 * (5.10.12). out is filled (emptied first) when true. */
static bool extents_for(scan *s, scan_file *f, extent_vec *out)
{
	out->n = 0;
	if (f->extents.n > 0) {
		for (size_t i = 0; i < f->extents.n; i++)
			vec_push(out, f->extents.v[i]);
		return true;
	}
	sim_mapper m;
	if (f->group->hdd && sim_drive_mapper(&f->group->drive, &m)) {
		char *p = scan_path_of(s, f->open);
		m.extents(m.ctx, p, f->m.size, out);
		free(p);
		return true;
	}
	const scan_hooks *h = scan_hooks_of(s);
	if (h != NULL && h->no_map != NULL) {
		char *p = scan_path_of(s, f->open);
		bool no = h->no_map(p, h->ctx);
		free(p);
		if (no)
			return false;
	}
	int fd = scan_open_read(s, f, NULL, NULL);
	if (fd < 0)
		return false;
	bool ok = scan_after_read(fd, f) && extent_map(fd, f->m.size, false, out, NULL) == 0;
	close(fd);
	if (!ok)
		return false;
	for (size_t i = 0; i < out->n; i++)
		if (out->v[i].flags &
		    (EXTENT_FLAG_UNKNOWN | EXTENT_FLAG_DELALLOC | EXTENT_FLAG_ENCODED | EXTENT_FLAG_DATA_INLINE))
			return false;
	return true;
}

static int by_file_key(const void *a, const void *b)
{
	const scan_file *x = *(scan_file *const *)a, *y = *(scan_file *const *)b;
	return x->key < y->key ? -1 : x->key > y->key;
}

typedef struct {
	int64_t at;
	physical *p;
	bool open;
} event;

static int by_event(const void *pa, const void *pb)
{
	const event *a = pa, *b = pb;
	if (a->at != b->at)
		return a->at < b->at ? -1 : 1;
	if (a->open != b->open)
		return a->open ? 1 : -1; /* close before open at the same point */
	return 0;
}

/* sweep marks, on each extent, the parts used by an extent of a file with a
 * smaller canonical key: the device's stretches are visited in order, each
 * with the extents over it, and each stretch belongs to the smallest key
 * over it. */
static void sweep(physical **ps, size_t n)
{
	event *ev = xmalloc((2 * n + 1) * sizeof *ev);
	size_t ne = 0;
	for (size_t i = 0; i < n; i++)
		if (ps[i]->end > ps[i]->start) {
			ev[ne++] = (event){ps[i]->start, ps[i], true};
			ev[ne++] = (event){ps[i]->end, ps[i], false};
		}
	if (ne > 1)
		qsort(ev, ne, sizeof *ev, by_event);
	VEC(physical *) active = {0};
	for (size_t i = 0; i < ne;) {
		int64_t at = ev[i].at;
		for (; i < ne && ev[i].at == at; i++) {
			if (ev[i].open) {
				vec_push(&active, ev[i].p);
			} else {
				for (size_t k = 0; k < active.n; k++)
					if (active.v[k] == ev[i].p) {
						active.v[k] = active.v[--active.n];
						break;
					}
			}
		}
		if (i == ne || active.n < 2)
			continue;
		int64_t end = ev[i].at;
		uint64_t min = UINT64_MAX;
		for (size_t k = 0; k < active.n; k++)
			if (active.v[k]->f->key < min)
				min = active.v[k]->f->key;
		for (size_t k = 0; k < active.n; k++) {
			physical *p = active.v[k];
			if (p->f->key <= min)
				continue;
			int64_t off = p->logical + at - p->start;
			size_t m = p->shared_to.n;
			if (m > 0 && p->shared_to.v[m - 1].off + p->shared_to.v[m - 1].n == off)
				p->shared_to.v[m - 1].n += end - at;
			else
				vec_push(&p->shared_to, ((scan_span){off, end - at}));
		}
	}
	vec_free(&active);
	free(ev);
}

/* overlap is the total length of the intersection of two sorted, merged
 * range lists. */
static int64_t overlap(const scan_spans *a, const scan_spans *b)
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

/* clone_device is the check on one device. Each involved file's extents are
 * looked up, in canonical-key order; then, physically, every stretch of the
 * device is owned by the earliest file that uses it, and every later file
 * that uses it shares it. A file whose extents can't be read, or that
 * changed since it was read, is "unknown": it shares nothing (so all it
 * duplicates counts as wasted) and owns nothing. */
static void clone_device(scan *s, scan_file **files, size_t n)
{
	qsort(files, n, sizeof *files, by_file_key);
	VEC(physical *) ps = {0};
	extent_vec es = {0};
	for (size_t i = 0; i < n; i++) {
		scan_file *f = files[i];
		if (!extents_for(s, f, &es)) {
			f->unknown = true;
			continue;
		}
		for (size_t k = 0; k < es.n; k++) {
#if defined(__linux__)
			if ((es.v[k].flags & EXTENT_FLAG_SHARED) == 0)
				continue; /* this file's alone: nothing can overlap it */
#endif
			physical *p = xcalloc(1, sizeof *p);
			p->start = es.v[k].physical;
			p->end = extent_end(es.v[k]);
			p->logical = es.v[k].logical;
			p->f = f;
			vec_push(&ps, p);
		}
	}
	vec_free(&es);
	atomic_store(&s->set_bytes, (int64_t)ps.n * PHYSICAL_BYTES);
	sweep(ps.v, ps.n);
	/* Each file's shared ranges, gathered from its extents (ps is in file
	 * order: each file's extents are together). */
	size_t at = 0;
	for (size_t i = 0; i < n; i++) {
		scan_file *f = files[i];
		if (f->unknown)
			continue;
		scan_spans sr = {0};
		for (; at < ps.n && ps.v[at]->f == f; at++)
			for (size_t j = 0; j < ps.v[at]->shared_to.n; j++)
				vec_push(&sr, ps.v[at]->shared_to.v[j]);
		scan_merge_runs(&sr);
		int64_t sum = 0;
		for (size_t j = 0; j < sr.n; j++)
			sum += sr.v[j].n;
		f->shared = sum;
		scan_merge_runs(&f->runs);
		f->shared_dup = overlap(&sr, &f->runs);
		vec_free(&sr);
	}
	for (size_t k = 0; k < ps.n; k++) {
		vec_free(&ps.v[k]->shared_to);
		free(ps.v[k]);
	}
	vec_free(&ps);
	atomic_store(&s->set_bytes, 0);
}
