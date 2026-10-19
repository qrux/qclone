/* test_extent.c: extent_test.go. */
#include "t.h"

#include "extent/extent.h"

#include <fcntl.h>
#include <unistd.h>

TEST(maps_a_file)
{
	char *p = path_join(t_tmpdir(), "f");
	size_t size = (3 << 20) + 5;
	uint8_t *data = xmalloc(size);
	for (size_t i = 0; i < size; i++)
		data[i] = (uint8_t)(i * 7);
	t_write_file(p, data, size);
	free(data);
	int fd = open(p, O_RDONLY);
	REQUIRE(fd >= 0, "%s", strerror(errno));
	fsync(fd);
	close(fd);
	extent_vec es = {0};
	qerr err;
	int r = extent_path(p, (int64_t)size, &es, &err);
	if (r != 0 && extent_is_nomap(&err))
		SKIP("this file system doesn't map files");
	REQUIRE(r == 0, "%s", err.msg);
	int64_t at = 0;
	for (size_t i = 0; i < es.n; i++) {
		extent e = es.v[i];
		REQUIRE(e.logical == at && e.length > 0 && e.physical >= 0,
		        "extents don't cover the file in order: #%zu {%lld %lld %lld}", i, (long long)e.logical,
		        (long long)e.physical, (long long)e.length);
		at += e.length;
	}
	REQUIRE(at == (int64_t)size, "extents cover %lld of %zu bytes", (long long)at, size);
	r = extent_path(p, 0, &es, &err);
	REQUIRE(r == 0 && es.n == 0, "an empty map: %zu extents, %s", es.n, r ? err.msg : "");
	vec_free(&es);
	free(p);
}

static bool same(extent a, extent b)
{
	return a.logical == b.logical && a.physical == b.physical && a.length == b.length && a.flags == b.flags;
}

TEST(merge)
{
	extent es[] = {{0, 100, 10, 0}, {10, 110, 5, 0}, {15, 500, 5, 0}, {20, 505, 0, 0}, {20, 505, 1, 0}};
	extent want[] = {{0, 100, 15, 0}, {15, 500, 6, 0}};
	size_t n = extent_merge(es, QC_LEN(es));
	REQUIRE(n == 2 && same(es[0], want[0]) && same(es[1], want[1]),
	        "got %zu: {%lld %lld %lld} {%lld %lld %lld}", n, (long long)es[0].logical, (long long)es[0].physical,
	        (long long)es[0].length, (long long)es[1].logical, (long long)es[1].physical,
	        (long long)es[1].length);
}

/* Merge keeps extents with different flags apart. */
TEST(merge_keeps_flags_apart)
{
	extent es[] = {{0, 100, 10, 0}, {10, 110, 10, EXTENT_FLAG_SHARED}, {20, 120, 10, EXTENT_FLAG_SHARED}};
	size_t n = extent_merge(es, QC_LEN(es));
	REQUIRE(n == 2 && es[1].length == 20 && es[1].flags == EXTENT_FLAG_SHARED, "merged to %zu", n);
}
