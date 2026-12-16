/* devstat.h: per-disk I/O counters: the same numbers iostat prints, taken
 * straight from the kernel (IOKit's IOBlockStorageDriver "Statistics" on
 * macOS, /sys/block on Linux) so they can be polled several times a second
 * without spawning anything. */
#ifndef QCLONE_DEVSTAT_H
#define QCLONE_DEVSTAT_H

#include "base/base.h"

/* Stats are cumulative counters since the disk appeared. */
typedef struct {
	uint64_t read_bytes, write_bytes;
	uint64_t read_ops, write_ops;
	int64_t read_time, write_time; /* ns, summed over ops, so overlapping ops add up */
	uint64_t read_errors, write_errors;
	uint64_t read_retries, write_retries;
} devstat_stats;

/* The size of each of devstat_info's strings, NUL included. */
#define DEVSTAT_STR 256

/* Info describes the physical disk behind a path. It holds no pointers: copy
 * it by value. Each string is NUL-terminated, "" when not known, and cut to
 * DEVSTAT_STR-1 bytes if longer (fill them with snprintf). */
typedef struct {
	char name[DEVSTAT_STR];         /* BSD name of the whole disk, as iostat shows it: disk0, disk4 */
	char model[DEVSTAT_STR];
	char interconnect[DEVSTAT_STR]; /* USB, PCI-Express, SATA, Apple Fabric, ... */
	char medium[DEVSTAT_STR];       /* Solid State, Rotational */
	int64_t max_read; /* the most bytes one read command to the disk carries: macOS splits bigger reads (0: no limit known) */
	/* TRIM: whether the OS sends it to this disk (IOStorageFeatures' Unmap).
	 * An SSD that never gets it treats every block it has ever written as in
	 * use, and once its spare blocks run out its writes fall to a few MB/s
	 * (a WD Blue at 9 MB/s, December 16th, 2026). trim_known false: not
	 * found out (simulated drives, other systems). */
	bool trim_known;
	bool trim;
	bool simulated;
} devstat_info;

/* A source is something that can be polled for Stats: Go's devstat.Source
 * interface. devstat_for_path makes one for a real disk; internal/sim's
 * simulated drives make their own. Like a Go interface value it is small and
 * copied by value: a context pointer plus the implementation's functions,
 * each of which gets ctx back as its first argument.
 *
 *   info   the disk's description. Must not fail; may be NULL (callers then
 *          see a zeroed devstat_info).
 *   stats  fills *out with the counters now and returns 0, or fills err (may
 *          be NULL) and returns -1. Required: a source whose stats is NULL is
 *          the nil source.
 *   close  lets go of whatever the source holds (for devstat_for_path's
 *          sources: the IOKit driver object and ctx itself). After it, no
 *          function of the source may be called, through this copy or any
 *          other. May be NULL when there is nothing to let go of (a simulated
 *          drive owned by someone else).
 *
 * info and stats may be called from any thread, concurrently with each other
 * and themselves (the display polls while copy mode's dispatcher reads the
 * source's counters); an implementation guards its own state. close is called
 * once, by the source's owner, after every other call has returned.
 *
 * Ownership: whoever holds a source from devstat_for_path owns it and must
 * close it once (devstat_source_close). Copies share ctx; only one is closed.
 * status_watcher_new takes the source over (see status.h). */
typedef struct devstat_source {
	void *ctx;
	devstat_info (*info)(void *ctx);
	int (*stats)(void *ctx, devstat_stats *out, qerr *err);
	void (*close)(void *ctx);
} devstat_source;

/* True for a source that can be polled (not the zero, nil source). */
static inline bool devstat_source_ok(const devstat_source *s) { return s != NULL && s->stats != NULL; }
/* s->info(s->ctx), or a zeroed devstat_info for a nil source or no info. */
devstat_info devstat_source_info(const devstat_source *s);
/* s->stats(s->ctx, ...). A nil (or closed) source fails: "no statistics". */
int devstat_source_stats(const devstat_source *s, devstat_stats *out, qerr *err);
/* Calls s->close (if any) and zeroes *s, so closing the same copy twice is
 * harmless. NULL-safe. */
void devstat_source_close(devstat_source *s);

/* devstat_for_path finds the physical disk that holds path and fills *out
 * with a source for its counters; 0, or -1 with err filled. It reads only
 * that disk's counters; it never opens the disk or lists other disks. On
 * macOS it walks IOKit from the volume's media up to the disk's
 * IOBlockStorageDriver; on Linux it follows /sys/dev/block to the whole disk;
 * elsewhere it always fails ("disk counters are only read on macOS"). */
int devstat_for_path(const char *path, devstat_source *out, qerr *err);

/* Rates are what changed between two samples. */
typedef struct {
	double read_bps, write_bps;
	double read_iops, write_iops;
	int64_t read_latency; /* ns: mean time per read op */
	int64_t write_latency;
	double queue_depth;                /* mean ops in flight (reads + writes) */
	uint64_t read_errors, retries;     /* new in this interval */
	uint64_t write_errors;
} devstat_rates;

/* devstat_diff turns two samples dt ns apart into rates. A counter that went
 * backward (the disk was re-attached) reads as no change. */
devstat_rates devstat_diff(devstat_stats a, devstat_stats b, int64_t dt);

#endif
