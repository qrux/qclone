/* list_darwin.c: listxattr(2) with XATTR_NOFOLLOW: the names on a symlink
 * itself, never its target. */
#if defined(__APPLE__)
#include "xattrnames/internal.h"

#include <sys/xattr.h>

ssize_t xattrnames_sys_list(const char *path, char *buf, size_t size, qerr *err)
{
	ssize_t r = listxattr(path, size ? buf : NULL, size, XATTR_NOFOLLOW);
	if (r < 0)
		return xattrnames_errno(err, errno);
	return r;
}
#endif
