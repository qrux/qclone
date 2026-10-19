/* nocache_darwin.c: F_NOCACHE and no read-ahead. */
#if defined(__APPLE__)
#include "nocache/nocache.h"

#include <fcntl.h>

void nocache_set(int fd)
{
	fcntl(fd, F_NOCACHE, 1);
	fcntl(fd, F_RDAHEAD, 0);
}
#endif
