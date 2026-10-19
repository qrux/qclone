/* disk_other.c: reserving room and flushing where there's nothing better. */
#if !defined(__APPLE__) && !defined(__linux__)
#include "copier/internal.h"

#include <unistd.h>

int cp_preallocate(int fd, int64_t n)
{
	(void)fd;
	(void)n;
	return 0;
}

int cp_full_sync(int fd) { return fsync(fd) == 0 ? 0 : errno; }
#endif
