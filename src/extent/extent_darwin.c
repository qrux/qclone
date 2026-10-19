/* extent_darwin.c: F_LOG2PHYS_EXT, one contiguous run per call. */
#if defined(__APPLE__)
#include "extent/internal.h"

#include <fcntl.h>

/* map asks where the byte at off (and up to len after it) is; 0 or an errno. */
static int map(int fd, off_t off, off_t len, off_t *dev, off_t *contig)
{
	struct log2phys l = {0};
	l.l2p_contigbytes = len;
	l.l2p_devoffset = off;
	if (fcntl(fd, F_LOG2PHYS_EXT, &l) < 0)
		return errno;
	*dev = l.l2p_devoffset;
	*contig = l.l2p_contigbytes;
	return 0;
}

int extent_sys_of(int fd, int64_t size, bool sync, extent_vec *out, qerr *err)
{
	(void)sync;
	for (int64_t off = 0; off < size;) {
		off_t dev, contig;
		int e = map(fd, (off_t)off, (off_t)(size - off), &dev, &contig);
		if (e != 0) {
			if (e == ENOTSUP || e == EINVAL)
				return extent_nomap(err);
			return ({ char et_[128]; qerr_set(err, e, "%s", errno_text(e, et_)); });
		}
		int64_t n = (int64_t)contig;
		if (n <= 0)
			return extent_nomap(err); /* no progress: a hole, or a compressed file */
		n = QC_MIN(n, size - off);
		extent x = {.logical = off, .physical = (int64_t)dev, .length = n};
		vec_push(out, x);
		off += n;
	}
	return 0;
}
#endif
