/* extent_other.c: no file maps here. */
#if !defined(__APPLE__) && !defined(__linux__)
#include "extent/internal.h"

int extent_sys_of(int fd, int64_t size, bool sync, extent_vec *out, qerr *err)
{
	return extent_nomap(err);
}
#endif
