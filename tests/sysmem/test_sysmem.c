/* test_sysmem.c: sysmem_test.go. */
#include "t.h"

#include "sysmem/internal.h"
#include "sysmem/sysmem.h"

TEST(default)
{
	int64_t free_b, avail_b;
	qerr err;
	if (sysmem_read(&free_b, &avail_b, &err) != 0)
		SKIP("%s", err.msg);
	REQUIRE(free_b > 0 && avail_b >= free_b, "free %lld, available %lld", (long long)free_b,
	        (long long)avail_b);
	/* One reading: free memory moves between two calls, so sysmem_default's
	 * own reading can't be held against this one. */
	int64_t d = sysmem_pick(free_b, avail_b);
	REQUIRE(d > 0 && d <= free_b && d <= avail_b / 2, "default %lld (free %lld, available %lld)",
	        (long long)d, (long long)free_b, (long long)avail_b);
	REQUIRE(sysmem_default() > 0, "sysmem_default() read nothing");
}

TEST(half_available)
{
	int64_t free_b, avail_b;
	qerr err;
	if (sysmem_read(&free_b, &avail_b, &err) != 0)
		SKIP("%s", err.msg);
	int64_t h = sysmem_half_available();
	REQUIRE(h > 0 && h <= avail_b && h >= free_b / 4, "half of available %lld (free %lld, available %lld)",
	        (long long)h, (long long)free_b, (long long)avail_b);
}
