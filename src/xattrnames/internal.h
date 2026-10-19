/* internal.h: the platform call under xattrnames.c: the size, or -1 with err
 * filled (ERANGE when buf is too small). A NULL buf with size 0 asks for the
 * size. */
#ifndef QCLONE_XATTRNAMES_INTERNAL_H
#define QCLONE_XATTRNAMES_INTERNAL_H

#include "base/base.h"

ssize_t xattrnames_sys_list(const char *path, char *buf, size_t size, qerr *err);

/* The error for errno code: ENOTSUP becomes the not-supported error. */
int xattrnames_errno(qerr *err, int code);

#endif
