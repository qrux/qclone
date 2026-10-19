/* extent_linux.c: the FIEMAP ioctl. */
#if defined(__linux__)
#include "extent/internal.h"

#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/ioctl.h>

enum { PER_CALL = 256 };

uint32_t extent_fiemap_call_flags(bool sync) { return sync ? EXTENT_FIEMAP_FLAG_SYNC : 0; }

/* extent_sys_of uses FIEMAP, in calls of up to 256 extents, with
 * FIEMAP_FLAG_SYNC when sync is set. Each extent keeps its flags. */
int extent_sys_of(int fd, int64_t size, bool sync, extent_vec *out, qerr *err)
{
	uint32_t call_flags = extent_fiemap_call_flags(sync);
	size_t bytes = sizeof(struct fiemap) + PER_CALL * sizeof(struct fiemap_extent);
	struct fiemap *fm = xmalloc(bytes);
	int rc = 0;
	for (uint64_t start = 0; start < (uint64_t)size;) {
		memset(fm, 0, sizeof *fm);
		fm->fm_start = start;
		fm->fm_length = (uint64_t)size - start;
		fm->fm_flags = call_flags;
		fm->fm_extent_count = PER_CALL;
		if (ioctl(fd, FS_IOC_FIEMAP, fm) < 0) {
			int e = errno;
			if (e == ENOTSUP || e == EOPNOTSUPP || e == ENOTTY)
				rc = extent_nomap(err);
			else
				rc = ({ char et_[128]; qerr_set(err, e, "%s", errno_text(e, et_)); });
			break;
		}
		uint32_t n = fm->fm_mapped_extents;
		if (n == 0)
			break; /* a hole to the end */
		bool last = false;
		for (uint32_t i = 0; i < n; i++) {
			const struct fiemap_extent *x = &fm->fm_extents[i];
			extent e = {
			    .logical = (int64_t)x->fe_logical,
			    .physical = (int64_t)x->fe_physical,
			    .length = (int64_t)x->fe_length,
			    .flags = x->fe_flags & ~(uint32_t)FIEMAP_EXTENT_LAST,
			};
			if (e.logical + e.length > size)
				e.length = size - e.logical;
			vec_push(out, e);
			start = (uint64_t)(e.logical + e.length);
			last = (x->fe_flags & FIEMAP_EXTENT_LAST) != 0;
		}
		if (last)
			break;
	}
	free(fm);
	return rc;
}
#endif
