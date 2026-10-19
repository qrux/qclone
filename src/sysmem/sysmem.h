/* sysmem.h: reads how much memory is free, for the reorder buffer's default
 * size (spec v6.2 5.4.1). */
#ifndef QCLONE_SYSMEM_H
#define QCLONE_SYSMEM_H

#include <stdint.h>

/* The reorder buffer's default: the smaller of free memory and half of
 * available memory (macOS: available is free + inactive + speculative pages;
 * Linux: MemFree and MemAvailable, an equivalent the spec leaves open), read
 * once. 0 when it can't be read. */
int64_t sysmem_default(void);

/* The scan's default memory budget: half of available memory, read once; 0
 * when it can't be read. Free memory isn't counted against it: macOS keeps
 * "free" small, and its inactive and speculative pages, which available
 * counts, are given back as soon as they're asked for. */
int64_t sysmem_half_available(void);

#endif
