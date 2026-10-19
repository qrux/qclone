/* list_other.c: no extended attributes here. */
#if !defined(__APPLE__) && !defined(__linux__)
#include "xattrnames/internal.h"

ssize_t xattrnames_sys_list(const char *path, char *buf, size_t size, qerr *err)
{
	return xattrnames_errno(err, ENOTSUP);
}
#endif
