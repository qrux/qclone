/* nocache_linux.c: no read-ahead (POSIX_FADV_RANDOM). */
#if defined(__linux__)
#include "nocache/nocache.h"

#include <fcntl.h>

void nocache_set(int fd) { posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM); }
#endif
