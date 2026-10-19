/* test_extent_linux.c: extent_linux_test.go (Linux only, as there). */
#if defined(__linux__)
#include "t.h"

#include "extent/internal.h"

/* The clone check's lookups never ask the kernel to flush (5.10.8); copy
 * mode's and the survey's still do. */
TEST(map_sync_flag)
{
	REQUIRE(extent_fiemap_call_flags(false) == 0 && extent_fiemap_call_flags(true) == EXTENT_FIEMAP_FLAG_SYNC,
	        "fm_flags: %#x without sync, %#x with", extent_fiemap_call_flags(false),
	        extent_fiemap_call_flags(true));
}
#endif
