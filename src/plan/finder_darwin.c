/* finder_darwin.c: Finder's name order, from CoreFoundation. */
#if defined(__APPLE__)

#include "plan/internal.h"

#include <CoreFoundation/CoreFoundation.h>

/* The flags behind -[NSString localizedStandardCompare:], which is what
 * Finder sorts names by: case-insensitive, digits by value, width-insensitive,
 * with a forced order for strings that are otherwise equal, in the user's
 * locale. */
static const CFStringCompareFlags qp_flags = kCFCompareCaseInsensitive | kCFCompareNumerically |
                                             kCFCompareWidthInsensitive | kCFCompareForcedOrdering |
                                             kCFCompareLocalized;

typedef struct {
	CFStringRef *s;
	CFLocaleRef loc;
} qp_ctx;

static int qp_cmp(void *c, const void *a, const void *b)
{
	qp_ctx *x = c;
	size_t i = *(const size_t *)a, j = *(const size_t *)b;
	CFComparisonResult r = CFStringCompareWithOptionsAndLocale(x->s[i], x->s[j],
	                                                           CFRangeMake(0, CFStringGetLength(x->s[i])),
	                                                           qp_flags, x->loc);
	if (r != kCFCompareEqualTo)
		return r == kCFCompareLessThan ? -1 : 1;
	return i < j ? -1 : i > j;
}

/* plan_finder_order: the system's own compare (CoreFoundation, with
 * localizedStandardCompare:'s flags), not a reimplementation. */
void plan_finder_order(const char *const *names, size_t n, size_t *order)
{
	if (n == 0)
		return;
	qp_ctx x;
	x.s = xmalloc(sizeof(CFStringRef) * n);
	x.loc = CFLocaleCopyCurrent();
	for (size_t i = 0; i < n; i++) {
		x.s[i] = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);
		if (!x.s[i]) /* not UTF-8: compare its bytes as Latin-1 */
			x.s[i] = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingISOLatin1);
		order[i] = i;
	}
	qsort_r(order, n, sizeof *order, &x, qp_cmp);
	for (size_t i = 0; i < n; i++)
		CFRelease(x.s[i]);
	CFRelease(x.loc);
	free(x.s);
}

#endif
