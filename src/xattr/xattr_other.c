/* xattr_other.c: no extended attributes here. */
#if !defined(__APPLE__) && !defined(__linux__)
#include "xattr/internal.h"
#include "xattr/xattr.h"

/* Never, here. */
bool xattr_is_missing(const qerr *e) { return false; }

ssize_t xattr_sys_get(const char *path, const char *name, void *buf, size_t size, qerr *err)
{
	return xattr_errno(err, ENOTSUP);
}

ssize_t xattr_sys_list(const char *path, char *buf, size_t size, qerr *err)
{
	return xattr_errno(err, ENOTSUP);
}

int xattr_sys_set(const char *path, const char *name, const void *value, size_t n, qerr *err)
{
	return xattr_errno(err, ENOTSUP);
}

int xattr_sys_fset(int fd, const char *name, const void *value, size_t n, qerr *err)
{
	return xattr_errno(err, ENOTSUP);
}

int xattr_sys_remove(const char *path, const char *name, qerr *err) { return xattr_errno(err, ENOTSUP); }
#endif
