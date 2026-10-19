/* finder_other.c: Finder's name order off macOS. Go's finder_other.go is
 * built everywhere but darwin (Linux included), so this file is too. */
#if !defined(__APPLE__)

#include "plan/internal.h"

typedef struct {
	const char *name;
	size_t i;
} named;

static int cmp(const void *pa, const void *pb)
{
	const named *a = pa, *b = pb;
	if (plan_less_finder(a->name, b->name))
		return -1;
	if (plan_less_finder(b->name, a->name))
		return 1;
	return a->i < b->i ? -1 : a->i > b->i; /* stable */
}

/* plan_finder_order: as near as plan_less_finder comes off macOS. */
void plan_finder_order(const char *const *names, size_t n, size_t *order)
{
	if (n == 0)
		return;
	named *v = xmalloc(n * sizeof *v);
	for (size_t i = 0; i < n; i++)
		v[i] = (named){names[i], i};
	qsort(v, n, sizeof *v, cmp);
	for (size_t i = 0; i < n; i++)
		order[i] = v[i].i;
	free(v);
}

#endif
