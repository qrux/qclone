/* internal.h: the platform calls under xattr.c. Each returns what the system
 * call does (a size, or 0), or -1 with err filled; ERANGE when buf is too
 * small. A NULL buf with size 0 asks for the size. */
#ifndef QCLONE_XATTR_INTERNAL_H
#define QCLONE_XATTR_INTERNAL_H

#include "base/base.h"

ssize_t xattr_sys_get(const char *path, const char *name, void *buf, size_t size, qerr *err);
ssize_t xattr_sys_list(const char *path, char *buf, size_t size, qerr *err);
int xattr_sys_set(const char *path, const char *name, const void *value, size_t n, qerr *err);
int xattr_sys_remove(const char *path, const char *name, qerr *err);
int xattr_sys_fset(int fd, const char *name, const void *value, size_t n, qerr *err);

/* The error for errno code: ENOTSUP becomes the not-supported error. */
int xattr_errno(qerr *err, int code);

#endif
