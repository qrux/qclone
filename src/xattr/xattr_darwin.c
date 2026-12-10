/* xattr_darwin.c: the calls with XATTR_NOFOLLOW, so a symlink's own
 * attributes are used, never its target's (spec qclone-v7.3 7.4). */
#if defined(__APPLE__)
#include "xattr/internal.h"
#include "xattr/xattr.h"

#include <sys/xattr.h>

bool xattr_is_missing(const qerr *e) { return e != NULL && e->code == ENOATTR; }

ssize_t xattr_sys_get(const char *path, const char *name, void *buf, size_t size, qerr *err)
{
	ssize_t r = getxattr(path, name, size ? buf : NULL, size, 0, XATTR_NOFOLLOW);
	if (r < 0)
		return xattr_errno(err, errno);
	return r;
}

ssize_t xattr_sys_list(const char *path, char *buf, size_t size, qerr *err)
{
	ssize_t r = listxattr(path, size ? buf : NULL, size, XATTR_NOFOLLOW);
	if (r < 0)
		return xattr_errno(err, errno);
	return r;
}

int xattr_sys_set(const char *path, const char *name, const void *value, size_t n, qerr *err)
{
	if (setxattr(path, name, n ? value : NULL, n, 0, XATTR_NOFOLLOW) < 0)
		return xattr_errno(err, errno);
	return 0;
}

int xattr_sys_fset(int fd, const char *name, const void *value, size_t n, qerr *err)
{
	if (fsetxattr(fd, name, n ? value : NULL, n, 0, 0) < 0)
		return xattr_errno(err, errno);
	return 0;
}

int xattr_sys_remove(const char *path, const char *name, qerr *err)
{
	if (removexattr(path, name, XATTR_NOFOLLOW) < 0)
		return xattr_errno(err, errno);
	return 0;
}
#endif
