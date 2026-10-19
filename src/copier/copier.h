/* copier.h: qclone's copy engine (copy mode, spec v6.2 as amended by v7.2;
 * qclone v8: rewritten in C with behavior unchanged; it doesn't use the
 * chunker).
 *
 * One thread walks the sources and queues files (copying can start before
 * the walk ends). From an SSD, the dispatcher (src/dispatch) hands each of a
 * pool of workers a chunk to read, and the worker writes it at the same
 * offset in a hidden temporary file beside the destination. So a big file is
 * read by several workers at once and many small files are copied side by
 * side. When a file's last chunk lands, the temporary file gets the source's
 * mode and times and is renamed into place, so a destination file is either
 * the old one or a complete new one, never half-written. How the dispatcher
 * chooses (regions, lanes, tries, probes, the tuners) is in its module; a
 * spinning source is read in disk order instead (sweep.c), and a spinning
 * destination is written by one writer in layout order (ordered.c).
 *
 * How it differs from Go: Engine is copier; Options is copier_options;
 * Snapshot fills a status_snapshot (status.h); context.Context is a
 * stoptok *; durations are int64 nanoseconds; instants in the snapshot are
 * on mono_ns()'s clock. Run's error is a qerr. */
#ifndef QCLONE_COPIER_H
#define QCLONE_COPIER_H

#include "base/base.h"
#include "errlog/errlog.h"
#include "plan/plan.h"
#include "sim/sim.h"
#include "status/status.h"
#include "tuner/tuner.h"

/* copier_options configure a run. Zero is the default for each. Strings are
 * copied by copier_new; errors and sim are borrowed and must outlive the
 * engine. */
typedef struct {
	int readers;           /* flying reads at the start (W) */
	tuner_config tuner;    /* for W; tuner.max_readers is an optional limit */
	int slow_lane;         /* R at the start; R is measured unless slow_fixed */
	bool slow_fixed;       /* keep R at slow_lane (0: no slow lane) */
	int queue;             /* Q, the most reads in flight; 0: measured at the start, else 32 */
	bool no_lanes;         /* read every region alike, in order, readers at a time (rclone's way, to compare) */
	int64_t stuck_after;   /* ns: a read in flight this long is slow (0: 50 ms) */
	int chunk;             /* bytes per read (0: the largest read the source disk takes in one command, at most 256 KiB) */
	int64_t region_size;   /* 0: 32 MiB */
	bool fixed;            /* never change W or R */
	bool cached;           /* read and write through the OS cache */
	int64_t modify_window; /* ns: mtimes this close count as equal */
	int retries;           /* read attempts per chunk */
	errlog *errors;        /* borrowed; NULL: errors aren't recorded */
	sim_drive sim;         /* pretend the source is this drive (borrowed; the zero drive: none) */
	bool rescue;           /* install files with unreadable ranges, zeros there */
	plan_order order;      /* the order files are copied in, to a solid-state destination */
	plan_layout layout;    /* the order files land in, on a spinning destination */

	bool verify;        /* read each file back from the destination and compare (--verify) */
	int64_t stall_line; /* ns: a read this slow puts its disk in the problem state (0: 500 ms) */

	const char *src_medium, *dst_medium; /* "ssd" or "hdd" to override what the disk says (--medium-src, --medium-dst); NULL or "": the disk's */
	int64_t buffer;                      /* RAM for the reorder buffer (0: the smaller of free and half of available) */
	const char *scratch;                 /* a folder on a spare SSD for what the buffer can't hold in RAM (NULL or "": none) */
	bool no_erc;                         /* don't cap a spinning source's error recovery (--no-erc) */

	bool slow_tuner_set;     /* tests only: R's tuner configuration is slow_tuner */
	tuner_config slow_tuner; /* tests only */
} copier_options;

/* copier runs one copy (Go's Engine). */
typedef struct copier copier;

/* copier_new prepares a run of plan p (borrowed: it must outlive the
 * engine). It looks at the disks (their counters, what kind they are) but
 * writes nothing. The engine is the caller's: copier_free it. */
copier *copier_new(const plan *p, copier_options opt);

/* copier_run copies everything and returns when done or stopped (stop may be
 * NULL: never). Call it once. It returns -1 with err filled only when the run
 * can't start (the destination can't be made, or the scratch folder can't be
 * used); errors with single files go to the error file and the snapshot's
 * counts. Stopped by stop (Ctrl-C) or by a destination in the problem state,
 * the snapshot says canceled. */
int copier_run(copier *e, stoptok *stop, qerr *err);

/* copier_snapshot fills *out (zeroed by the caller, freed with
 * status_snapshot_free) with the current state for the display. Callable
 * from any thread, during copier_run or after it (or before). */
void copier_snapshot(copier *e, status_snapshot *out);

/* copier_free lets go of the engine, after copier_run has returned (or if it
 * never ran). NULL-safe. */
void copier_free(copier *e);

#endif
