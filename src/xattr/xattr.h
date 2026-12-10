/* xattr.h: reads and writes extended attributes on files and directories
 * (never following a symlink), the same way on macOS and Linux.
 *
 * Errors carry the errno alone, as Go's did (no operation or path in the
 * message). A file system with no extended attributes gives code ENOTSUP and
 * the message "extended attributes not supported here" (Go's
 * ErrNotSupported). */
#ifndef QCLONE_XATTR_H
#define QCLONE_XATTR_H

#include "base/base.h"

/* The message of the not-supported error. */
#define XATTR_NOT_SUPPORTED_MSG "extended attributes not supported here"

/* The file system has no extended attributes (Go's ErrNotSupported). */
bool xattr_not_supported(const qerr *e);

/* The attribute isn't set (ENOATTR on macOS, ENODATA on Linux). */
bool xattr_is_missing(const qerr *e);

/* Returns the value of name on path (the caller frees it; never NULL on
 * success, even when empty) and its length in *n; NULL with err filled when
 * it can't, xattr_is_missing(err) when it isn't set. */
uint8_t *xattr_get(const char *path, const char *name, size_t *n, qerr *err);

/* Puts the names set on path, sorted, in out (emptied first). 0 or -1. */
int xattr_list(const char *path, strvec *out, qerr *err);

/* Sets name on path to value. 0 or -1. */
int xattr_set(const char *path, const char *name, const void *value, size_t n, qerr *err);

/* Sets name on the file open at fd (any open mode) to value: the file the
 * descriptor holds, whatever its path names now. 0 or -1. */
int xattr_fset(int fd, const char *name, const void *value, size_t n, qerr *err);

/* Removes name from path; it's not an error if it wasn't set. 0 or -1. */
int xattr_remove(const char *path, const char *name, qerr *err);

/* Copies every attribute of src that keep accepts (all, if keep is NULL) to
 * dst. It goes on past one that can't be copied (on Linux, a security. or
 * trusted. name an ordinary user can't set) and returns the first error.
 * A source on a file system without attributes copies nothing and succeeds. */
int xattr_copy(const char *src, const char *dst, bool (*keep)(const char *name, void *ctx), void *ctx,
               qerr *err);

#endif
