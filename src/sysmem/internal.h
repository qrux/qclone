/* internal.h: sysmem's pieces shared between its files and its tests. */
#ifndef QCLONE_SYSMEM_INTERNAL_H
#define QCLONE_SYSMEM_INTERNAL_H

#include "base/base.h"

/* Free and available memory in bytes, from the platform's file. */
int sysmem_read(int64_t *free_b, int64_t *avail_b, qerr *err);

/* The smaller of free and half of available. */
int64_t sysmem_pick(int64_t free_b, int64_t avail_b);

#endif
