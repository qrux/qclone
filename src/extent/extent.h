/* extent.h: maps a file's bytes to where they sit on the disk: each extent
 * is a contiguous run of the file at a known device offset (macOS:
 * F_LOG2PHYS_EXT; Linux: the FIEMAP ioctl). qclone uses it to read a spinning
 * disk in head order, and --survey (and qfrag) to measure fragmentation. It
 * reads metadata only, never the file's data. */
#ifndef QCLONE_EXTENT_H
#define QCLONE_EXTENT_H

#include "base/base.h"

/* One contiguous run of a file. */
typedef struct {
	int64_t logical;  /* offset in the file */
	int64_t physical; /* offset on the device, in bytes */
	int64_t length;
	uint32_t flags; /* Linux's fe_flags (FIEMAP_EXTENT_*); 0 on macOS */
} extent;

typedef VEC(extent) extent_vec;

/* Linux's extent flags that matter to qclone (linux/fiemap.h). */
enum {
	EXTENT_FLAG_UNKNOWN = 0x2,       /* FIEMAP_EXTENT_UNKNOWN: no location yet */
	EXTENT_FLAG_DELALLOC = 0x4,      /* FIEMAP_EXTENT_DELALLOC: delayed allocation */
	EXTENT_FLAG_ENCODED = 0x8,       /* FIEMAP_EXTENT_ENCODED: compressed, say (Btrfs) */
	EXTENT_FLAG_DATA_INLINE = 0x200, /* FIEMAP_EXTENT_DATA_INLINE: kept in the metadata */
	EXTENT_FLAG_SHARED = 0x2000,     /* FIEMAP_EXTENT_SHARED: its blocks back another file too */
};

/* The device offset just past the extent. */
static inline int64_t extent_end(extent e) { return e.physical + e.length; }

/* The message of the no-map error (Go's ErrNoMap): the file system doesn't
 * say where a file's bytes are. Its code is ENOTSUP; the system calls'
 * own ENOTSUP is always turned into it. */
#define EXTENT_NOMAP_MSG "the file system doesn't map files to the disk"
bool extent_is_nomap(const qerr *e);

/* Puts fd's extents in out (emptied first), in file order, adjacent ones
 * merged. size is how much of the file to map (its size). A file with no
 * bytes has none. It is extent_map(fd, size, true, ...), except that an
 * extent with no location yet makes the whole file the no-map error.
 * 0 or -1. */
int extent_of(int fd, int64_t size, extent_vec *out, qerr *err);

/* Puts fd's extents in out (emptied first), in file order, adjacent ones
 * with the same flags merged, each with its flags (Linux; 0 on macOS). sync
 * asks the kernel to flush the file first (Linux's FIEMAP_FLAG_SYNC; macOS
 * has no such flag): the scan's clone check passes false, so a lookup never
 * makes the kernel write anything. Metadata only: no data is read. 0 or -1. */
int extent_map(int fd, int64_t size, bool sync, extent_vec *out, qerr *err);

/* Joins, in place, extents that continue each other in the file and on the
 * disk, and have the same flags; drops those with no length. Returns the new
 * count. */
size_t extent_merge(extent *es, size_t n);

/* extent_of for a path. */
int extent_path(const char *path, int64_t size, extent_vec *out, qerr *err);

#endif
