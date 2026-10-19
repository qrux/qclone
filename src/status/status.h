/* status.h: what qclone's full-screen display draws (src/ui): one snapshot of
 * a run, taken at one moment. Copy mode fills it in, and so do the modes that
 * walk a lot of files: --scan and --mask-study, --remove-revfs-xattrs and
 * --survey (each through its own snapshot function), so all of them get the
 * same display. Also here: the watcher that follows one disk's counters for
 * the display, and the peak rate.
 *
 * Times: an instant (status_snapshot.now and .start, a watcher's now) is
 * int64 nanoseconds on mono_ns()'s clock; only differences between instants
 * mean anything. A span (age, idle, window, flush_time) is int64 ns.
 *
 * Ownership, for every type here:
 *   - status_snapshot owns every char * in it (and in its active entries),
 *     its active and devices arrays and its extra strings. Each string is
 *     heap memory (xstrdup) or NULL, and NULL reads as "" (Go's zero string:
 *     use status_str). status_snapshot_free lets all of it go. Fill string
 *     fields with status_set, which copies.
 *   - status_device_view, tuner_status and devstat_info hold no pointers:
 *     plain values, copied freely, never freed.
 *   - status_watcher is the caller's (status_watcher_free) and owns the
 *     devstat_source it was given. */
#ifndef QCLONE_STATUS_H
#define QCLONE_STATUS_H

#include "base/base.h"
#include "devstat/devstat.h"
#include "tuner/tuner.h"

/* status_str is s, or "" for NULL: how to read a snapshot's strings. */
static inline const char *status_str(const char *s) { return s ? s : ""; }
/* status_set replaces *field with a copy of v (NULL: no string), freeing
 * what was there. */
void status_set(char **field, const char *v);

/* status_active is one file in flight. */
typedef struct {
	char *show; /* owned by the snapshot it's in (NULL: "") */
	int64_t size;
	int64_t done;
	double rate;
	bool rate_ok;
	int64_t age;      /* ns */
	bool reading;     /* a read of it is in flight now */
	bool quarantined; /* nothing fresh left in it, and some of it is slow: it moves only in the slow lane */
	bool recovered;   /* it has had slow reads, and now a fresh region of it is being read */
	bool slow_lane;   /* it holds a place in the slow lane: its slow work is being read */
	int64_t window;   /* v8's healthy reader: its cursor to the end of its furthest read */
} status_active;

/* status_active_free frees a's string and zeroes it. NULL-safe. */
void status_active_free(status_active *a);

/* The size of status_device_view.role, NUL included. */
#define STATUS_ROLE 16

/* status_device_view is one disk as the display shows it. No pointers: copy
 * it by value. */
typedef struct {
	char role[STATUS_ROLE]; /* "source", "dest" or "source+dest" */
	devstat_info info;
	devstat_rates rates;
	bool ok;        /* rates are from two good samples */
	bool idle;      /* the disk did nothing qclone cares about for the whole history kept */
	int64_t window; /* ns: what the rates are averaged over; when idle, how long it has been idle */
	uint64_t errors; /* read+write errors since qclone started */
	uint64_t retries;
} status_device_view;

typedef VEC(status_active) status_active_vec;       /* push with vec_push; strings owned */

/* status_v8 is the scan's healthy-drive reader, for the display's v8 lines
 * (qclone v8, Figure 3). No pointers: copy it by value. */
typedef struct {
	bool on;            /* the healthy reader is reading (else these lines aren't shown) */
	int target, actual; /* reads in flight wanted, and outstanding */
	char shortfall[32]; /* why actual < target ("open-file cap", ...); "" when there's none */
	int64_t read_size;
	tuner_status tuner; /* R's tuner (FLYING) */
	int open, open_cap, workers;
	bool pcores;        /* the workers are the performance cores (the default) */
	double busy;        /* the workers' busy share since the last frame, 0 to 1 */
	int64_t hold, hold_cap;
	int64_t stalls;     /* stall records written */
	int stalled_now;
	double own_rate;    /* qclone's own reads of this disk, bytes/s */
	bool own_rate_ok;
} status_v8;
typedef VEC(status_device_view) status_device_vec; /* push with vec_push */

/* status_snapshot is everything the display needs, taken at one moment.
 * Start from a zeroed one ({0}); free it with status_snapshot_free. Every
 * char * below is owned and may be NULL (""). */
typedef struct {
	int64_t now, start; /* mono_ns instants */
	bool scanning;
	int64_t files_total, files_done, files_skipped, files_failed;
	int64_t links, dirs;
	int64_t bytes_total, bytes_done, bytes_skipped, bytes_failed;
	double rate;
	bool rate_ok;
	bool rate_settled; /* the rate is measured between completions, not from the start (rate_meter_settled) */
	double avg;
	double peak;
	int64_t idle; /* ns */
	status_active_vec active;
	tuner_status tuner;
	status_device_vec devices;
	int64_t errors;
	char *error_file;
	char *last_error;
	int64_t retries;
	tuner_status slow_tuner; /* R; mode "off" when there's no slow lane */
	status_v8 v8;            /* the scan's healthy-drive reader (v8) */
	int queue;               /* Q */
	char *queue_how;         /* "measured", "set", or "default" (no fresh data to measure) */
	int slow_lane;           /* R */
	int in_fly, in_slow, in_try, in_probe; /* reads in flight in each lane */
	int reserve;  /* slots kept for probing: never the slow lane's, and probes first once slow work fills the queue */
	bool filling; /* everything explored and nothing fresh: slow work fills the queue, probes first on the reserve */
	int64_t probed, probed_fresh; /* probes finished, and of those, the ones that came back fresh */
	int sweep;                    /* the probes' current pass over the slow regions, from 1 (0: no probe yet) */
	int sweep_done, sweep_of;     /* slow regions judged again this pass, of all of them */
	char *chunk_how; /* "set", "disk" (the disk's largest read, or 256 KiB if it takes more), "measured" (the disk's counters showed reads cut up: measureSplit), or "default" (no limit known) */
	int reading;     /* reads in flight now */
	int stuck, peak_stuck; /* reads in flight over StuckAfter (or in the slow lane), now and at most */
	int quarantined;       /* slow regions with chunks waiting */
	int chunk;
	int64_t bytes_resumed; /* carried over from earlier runs' partial files */
	int64_t bytes_zeroed;  /* zeros written for unreadable ranges (--rescue) */
	int64_t bad_ranges, bad_bytes, bad_files, files_rescued; /* unreadable ranges found, and files installed with zeros */
	bool rescue;
	bool done, canceled;

	/* Other modes than copying. */
	char *mode;   /* "" (copying), "scan", "files-only", "study", "remove" or "survey" */
	char *unit;   /* what the rates count: "" (bytes) or "entries" */
	strvec extra; /* the mode's own lines (its counts), drawn under the totals */

	/* v6: --verify and the problem state. */
	int64_t verified;               /* files read back and checked (--verify) */
	char *src_problem, *dst_problem; /* why each disk is in the problem state ("" when it isn't) */

	/* v6: profiles and the ordered writer. */
	char *src_profile, *dst_profile;         /* "ssd" or "hdd" */
	char *src_profile_how, *dst_profile_how; /* "from the disk", "set", or "not known" */
	bool ordered;                            /* a spinning destination: one writer, in layout order */
	char *layout;
	int64_t buffer_held, buffer_peak; /* bytes read ahead and waiting for the writer, now and at most */
	int64_t buffer_ram;               /* the RAM budget */
	int64_t scratch_held, scratch_cap;
	int64_t batches;
	int64_t flush_time;                       /* ns */
	bool writer_waiting;                      /* the writer is waiting for the readers */
	int64_t landed_adjacent, landed_apart;    /* files that landed right after the one before, or not */
	int64_t landed_split;                     /* files that landed in more than one piece */

	/* v6: a spinning source. */
	char *phase;                           /* "sweep", "gentle return", "grind" ("" when the source isn't spinning) */
	int64_t skipped_ranges, skipped_bytes; /* skipped by skip-ahead (and read errors) in the sweep */
	int64_t skip_size;                     /* skip-ahead's next jump */
	int64_t returned, ground;              /* bytes the gentle return and the grind got back */
	int sweeps;                            /* the elevator's sweeps so far */
	int64_t units, units_in;               /* units planned, and admitted to the elevator */
	char *unit_now;                        /* the unit admitted last */
	char *erc;                             /* what came of capping the source drive's error recovery */
} status_snapshot;

/* status_snapshot_free lets go of everything s owns and zeroes it (s itself
 * isn't freed: snapshots usually live on the stack or inside something).
 * NULL-safe. */
void status_snapshot_free(status_snapshot *s);
/* status_snapshot_copy makes dst a deep copy of src (Go's assignment of a
 * Snapshot, without the sharing). dst's old contents are not freed. */
void status_snapshot_copy(status_snapshot *dst, const status_snapshot *src);

/* status_watcher follows one disk's counters for the display, as copy mode's
 * engine does: polled about once a second, its rate measured back from now
 * over the shortest span (at least a second) in which its counters moved, so
 * a disk slowly grinding through error correction shows a small rate, not
 * zero; only a disk idle for two minutes shows as idle. Safe for concurrent
 * use. */
typedef struct status_watcher status_watcher;

/* status_watcher_new watches src in role ("source", "dest" or
 * "source+dest"; cut to STATUS_ROLE-1 bytes), taking a first sample now. The
 * watcher takes src over: it closes it (status_watcher_close or _free), and
 * the caller must not close it. */
status_watcher *status_watcher_new(const char *role, devstat_source src);
/* status_watcher_poll takes a sample at now (mono_ns), at most once a second
 * unless force, and says whether the disk's own error or retry counters have
 * moved since the first. */
bool status_watcher_poll(status_watcher *w, int64_t now, bool force);
/* status_watcher_view is the disk as the display shows it now. */
status_device_view status_watcher_view(status_watcher *w);
/* status_watcher_close lets the disk's counters go (Go's Close). The last
 * view stays readable; later polls find no counters and mark the view not ok. */
void status_watcher_close(status_watcher *w);
/* status_watcher_free closes the source if it's still open, and frees w.
 * NULL-safe. */
void status_watcher_free(status_watcher *w);

/* status_peak keeps the highest rate sampled, for the display's "peak". A
 * zeroed status_peak is ready to use (as Go's zero Peak); safe for concurrent
 * use; holds nothing to free. */
typedef struct {
	_Atomic double v;
} status_peak;

/* status_peak_see notes a rate. */
void status_peak_see(status_peak *p, double r);
/* status_peak_get is the highest rate seen. */
double status_peak_get(status_peak *p);

#endif
