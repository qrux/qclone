/* list_linux.c: llistxattr(2): the names on a symlink itself, never its
 * target. */
#if defined(__linux__)
#include "xattrnames/internal.h"

#include <sys/xattr.h>

ssize_t xattrnames_sys_list(const char *path, char *buf, size_t size, qerr *err)
{
	ssize_t r = llistxattr(path, size ? buf : NULL, size);
	if (r < 0)
		return xattrnames_errno(err, errno);
	return r;
}
#endif
