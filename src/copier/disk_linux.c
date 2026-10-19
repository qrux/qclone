/* disk_linux.c: reserving room and flushing on Linux. */
#if defined(__linux__)
#include "copier/internal.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

/* cp_preallocate reserves room for n more bytes of fd past its end without
 * changing its size (FALLOC_FL_KEEP_SIZE). 0 or an errno. */
int cp_preallocate(int fd, int64_t n)
{
	if (n <= 0)
		return 0;
	struct stat st;
	if (fstat(fd, &st) != 0)
		return errno;
	if (fallocate(fd, 1 /* FALLOC_FL_KEEP_SIZE */, st.st_size, (off_t)n) != 0)
		return errno;
	return 0;
}

/* cp_full_sync flushes the whole file system fd is on (syncfs), which on
 * Linux also flushes the drive's cache; fsync where syncfs isn't looked up
 * or fails. 0 or an errno. */
int cp_full_sync(int fd)
{
	if (cp_sys_syncfs == 0 || syscall(cp_sys_syncfs, fd) != 0) {
		if (fsync(fd) != 0)
			return errno;
	}
	return 0;
}
#endif
