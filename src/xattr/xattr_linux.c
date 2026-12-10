/* xattr_linux.c: the l calls act on a symlink itself, never its target, as
 * XATTR_NOFOLLOW does on macOS (spec qclone-v7.3 7.4). */
#if defined(__linux__)
#include "xattr/internal.h"
#include "xattr/xattr.h"

#include <sys/xattr.h>

/* The attribute isn't set (ENODATA on Linux). */
bool xattr_is_missing(const qerr *e) { return e != NULL && e->code == ENODATA; }

ssize_t xattr_sys_get(const char *path, const char *name, void *buf, size_t size, qerr *err)
{
	ssize_t r = lgetxattr(path, name, size ? buf : NULL, size);
	if (r < 0)
		return xattr_errno(err, errno);
	return r;
}

ssize_t xattr_sys_list(const char *path, char *buf, size_t size, qerr *err)
{
	ssize_t r = llistxattr(path, size ? buf : NULL, size);
	if (r < 0)
		return xattr_errno(err, errno);
	return r;
}

int xattr_sys_set(const char *path, const char *name, const void *value, size_t n, qerr *err)
{
	if (lsetxattr(path, name, n ? value : NULL, n, 0) < 0)
		return xattr_errno(err, errno);
	return 0;
}

int xattr_sys_fset(int fd, const char *name, const void *value, size_t n, qerr *err)
{
	if (fsetxattr(fd, name, n ? value : NULL, n, 0) < 0)
		return xattr_errno(err, errno);
	return 0;
}

int xattr_sys_remove(const char *path, const char *name, qerr *err)
{
	if (lremovexattr(path, name) < 0)
		return xattr_errno(err, errno);
	return 0;
}
#endif
