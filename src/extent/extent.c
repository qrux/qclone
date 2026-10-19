/* extent.c: see extent.h. */
#include "extent/extent.h"
#include "extent/internal.h"

#include <fcntl.h>
#include <unistd.h>

bool extent_is_nomap(const qerr *e) { return e != NULL && e->code == ENOTSUP; }

int extent_nomap(qerr *err) { return qerr_set(err, ENOTSUP, "%s", EXTENT_NOMAP_MSG); }

int extent_of(int fd, int64_t size, extent_vec *out, qerr *err)
{
	if (extent_map(fd, size, true, out, err) != 0)
		return -1;
	for (size_t i = 0; i < out->n; i++) {
		if (out->v[i].flags & EXTENT_FLAG_UNKNOWN) {
			out->n = 0;
			return extent_nomap(err);
		}
	}
	return 0;
}

static int by_logical(const void *a, const void *b)
{
	int64_t x = ((const extent *)a)->logical, y = ((const extent *)b)->logical;
	return x < y ? -1 : x > y;
}

int extent_map(int fd, int64_t size, bool sync, extent_vec *out, qerr *err)
{
	out->n = 0;
	if (size <= 0)
		return 0;
	if (extent_sys_of(fd, size, sync, out, err) != 0) {
		out->n = 0;
		return -1;
	}
	if (out->n > 1)
		qsort(out->v, out->n, sizeof *out->v, by_logical);
	out->n = extent_merge(out->v, out->n);
	return 0;
}

size_t extent_merge(extent *es, size_t n)
{
	size_t w = 0;
	for (size_t i = 0; i < n; i++) {
		extent e = es[i];
		if (e.length <= 0)
			continue;
		if (w > 0) {
			extent *p = &es[w - 1];
			if (p->logical + p->length == e.logical && extent_end(*p) == e.physical && p->flags == e.flags) {
				p->length += e.length;
				continue;
			}
		}
		es[w++] = e;
	}
	return w;
}

int extent_path(const char *path, int64_t size, extent_vec *out, qerr *err)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		out->n = 0;
		return qerr_sys(err, errno, "open", path);
	}
	int r = extent_of(fd, size, out, err);
	close(fd);
	return r;
}
