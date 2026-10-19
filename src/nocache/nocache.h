/* nocache.h: keeps a file's reads (and writes) out of the OS file cache, so
 * the rate shown is the disk's: F_NOCACHE and no read-ahead on macOS,
 * POSIX_FADV_RANDOM on Linux. It changes how the OS caches, not the file. */
#ifndef QCLONE_NOCACHE_H
#define QCLONE_NOCACHE_H

/* macOS: turns off the unified buffer cache for fd (F_NOCACHE), so reads come
 * from the disk when asked for and writes reach it when made. Two reasons:
 * the rate shown is the disk's, not the cache's (no fast-then-stall from
 * write-back), and the reads in flight are exactly the tuner's setting, with
 * no kernel read-ahead adding its own (F_RDAHEAD off).
 *
 * Linux: the nearest it has to macOS's F_NOCACHE without O_DIRECT (whose
 * alignment rules a file's odd-sized tail breaks): no read-ahead
 * (POSIX_FADV_RANDOM), so the reads in flight are the ones qclone made. The
 * page cache still takes what's read and written; the batch flush (syncfs)
 * is what puts writes on the disk.
 *
 * Elsewhere it does nothing. Failures are ignored. */
void nocache_set(int fd);

#endif
