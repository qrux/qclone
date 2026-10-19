/* xattrnames.h: lists the names of an entry's extended attributes, and does
 * nothing else: no value is read, and nothing is set or removed (a test
 * checks the source). The scan counts v6.2's records with it, by name alone
 * (spec qclone-v7.3 5.14.2, 5.14.8). A symlink's own attributes are listed,
 * never its target's. */
#ifndef QCLONE_XATTRNAMES_H
#define QCLONE_XATTRNAMES_H

#include "base/base.h"

/* The message of the not-supported error (code ENOTSUP). */
#define XATTRNAMES_NOT_SUPPORTED_MSG "extended attributes not supported here"

/* The file system has no extended attributes (Go's ErrNotSupported). */
bool xattrnames_not_supported(const qerr *e);

/* Puts the names set on path, sorted, in out (emptied first): none, and the
 * not-supported error, where the file system has no attributes. 0 or -1;
 * errors carry the errno alone, as Go's did. */
int xattrnames_list(const char *path, strvec *out, qerr *err);

#endif
