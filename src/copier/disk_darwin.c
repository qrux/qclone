/* disk_darwin.c: reserving room and flushing on macOS. */
#if defined(__APPLE__)
#include "copier/internal.h"

#include <fcntl.h>
#include <unistd.h>

/* cp_preallocate reserves room for n more bytes of fd past its end,
 * contiguous where the file system can, so a big file isn't split into
 * extents (APFS ignores it). 0 or an errno. */
int cp_preallocate(int fd, int64_t n)
{
	if (n <= 0)
		return 0;
	fstore_t s = {F_ALLOCATECONTIG | F_ALLOCATEALL, F_PEOFPOSMODE, 0, (off_t)n, 0};
	if (fcntl(fd, F_PREALLOCATE, &s) == 0)
		return 0;
	s.fst_flags = F_ALLOCATEALL;
	if (fcntl(fd, F_PREALLOCATE, &s) == 0)
		return 0;
	return errno;
}

/* cp_full_sync is one real flush of everything written to fd's file system:
 * F_FULLFSYNC, which also empties the drive's own write cache (fsync where it
 * isn't supported). 0 or an errno. */
int cp_full_sync(int fd)
{
	if (fcntl(fd, F_FULLFSYNC) == 0)
		return 0;
	if (fsync(fd) == 0)
		return 0;
	return errno;
}
#endif
