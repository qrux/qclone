/* internal.h: the platform call under extent.c. */
#ifndef QCLONE_EXTENT_INTERNAL_H
#define QCLONE_EXTENT_INTERNAL_H

#include "extent/extent.h"

/* Appends fd's extents for its first size bytes to out, in whatever order
 * the system gives them. 0 or -1. */
int extent_sys_of(int fd, int64_t size, bool sync, extent_vec *out, qerr *err);

/* Fills err with the no-map error; returns -1. */
int extent_nomap(qerr *err);

#if defined(__linux__)
#define EXTENT_FIEMAP_FLAG_SYNC 0x1u
/* The request's fm_flags: FIEMAP_FLAG_SYNC only for sync. */
uint32_t extent_fiemap_call_flags(bool sync);
#endif

#endif
