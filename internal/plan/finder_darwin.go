//go:build darwin

package plan

/*
#cgo LDFLAGS: -framework CoreFoundation
#include <stdlib.h>
#include <CoreFoundation/CoreFoundation.h>

// The flags behind -[NSString localizedStandardCompare:], which is what
// Finder sorts names by: case-insensitive, digits by value, width-insensitive,
// with a forced order for strings that are otherwise equal, in the user's
// locale.
static const CFStringCompareFlags qp_flags = kCFCompareCaseInsensitive | kCFCompareNumerically |
	kCFCompareWidthInsensitive | kCFCompareForcedOrdering | kCFCompareLocalized;

typedef struct { CFStringRef *s; CFLocaleRef loc; } qp_ctx;

static int qp_cmp(void *c, const void *a, const void *b) {
	qp_ctx *x = c;
	int i = *(const int *)a, j = *(const int *)b;
	CFComparisonResult r = CFStringCompareWithOptionsAndLocale(x->s[i], x->s[j],
		CFRangeMake(0, CFStringGetLength(x->s[i])), qp_flags, x->loc);
	if (r != kCFCompareEqualTo) return r == kCFCompareLessThan ? -1 : 1;
	return i < j ? -1 : i > j;
}

// qp_sort puts into order the indexes of names in Finder's order.
static void qp_sort(const char **names, int n, int *order) {
	qp_ctx x;
	x.s = malloc(sizeof(CFStringRef) * n);
	x.loc = CFLocaleCopyCurrent();
	for (int i = 0; i < n; i++) {
		x.s[i] = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingUTF8);
		if (!x.s[i]) // not UTF-8: compare its bytes as Latin-1
			x.s[i] = CFStringCreateWithCString(NULL, names[i], kCFStringEncodingISOLatin1);
		order[i] = i;
	}
	qsort_r(order, n, sizeof(int), &x, qp_cmp);
	for (int i = 0; i < n; i++) CFRelease(x.s[i]);
	CFRelease(x.loc);
	free(x.s);
}
*/
import "C"

import "unsafe"

// FinderOrder returns the indexes of names in Finder's name order, from the
// system's own compare (CoreFoundation, with localizedStandardCompare:'s
// flags), not a reimplementation.
func FinderOrder(names []string) []int {
	n := len(names)
	cs := make([]*C.char, n)
	for i, s := range names {
		cs[i] = C.CString(s)
	}
	order := make([]C.int, n)
	if n > 0 {
		C.qp_sort((**C.char)(unsafe.Pointer(&cs[0])), C.int(n), &order[0])
	}
	out := make([]int, n)
	for i := range order {
		out[i] = int(order[i])
		C.free(unsafe.Pointer(cs[i]))
	}
	return out
}
