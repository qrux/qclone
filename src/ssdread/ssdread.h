/* ssdread.h: the scan's reader for a healthy SSD (qclone v8, Behaviors 1
 * to 5).
 *
 * Each file is read front to back. A file's reads lie in its window, which
 * starts at its cursor (the bytes handed to the consumer so far) and holds at
 * most `window` reads; they're issued in offset order, so a read that lands
 * out of order waits only for the reads before it in the same window, never
 * for one that hasn't been issued. The last read of a file is whatever is
 * left, however short. A free read slot goes, in this order, to:
 *   (i)   the head read (the one at its cursor) of an open file that has
 *         none outstanding, oldest-opened first;
 *   (ii)  opening a new file, while fewer files are open than workers;
 *   (iii) extending an open file's window, oldest-opened first;
 *   (iv)  opening a new file.
 * Buffers come from a fixed pool made at the start; each open file has one
 * reserved for its head read, so a head read never waits for a buffer and
 * a full pool can't deadlock. Workers take files whose next bytes are in and
 * hand them to the consumer (which chunks and names them), one worker per
 * file at a time, then return the buffers at once; a file is closed in the
 * same step as its last bytes are consumed.
 *
 * When fewer reads are in flight than the target while bytes are left to
 * read, that's a shortfall, and the reader says which limit caused it. A
 * file whose cursor hasn't moved for the stall time gets one stall record,
 * through the stall callback.
 *
 * Nothing here knows about paths, chunks or the index: the scan plugs those
 * in through the callbacks. */
#ifndef QCLONE_SSDREAD_H
#define QCLONE_SSDREAD_H

#include "base/base.h"

typedef struct ssdread ssdread;

/* Why fewer reads are in flight than the target (Behavior 5: every limit
 * that can cause it has a name, and the name is what the display shows). */
typedef enum {
	SSR_SHORT_NONE = 0,
	SSR_SHORT_BUFFER,  /* "no free buffer": the pool is spent */
	SSR_SHORT_CAP,     /* "open-file cap": files are waiting and the cap is reached */
	SSR_SHORT_NOBYTES, /* "no unread bytes": everything open is requested; the walk is behind */
	SSR_SHORT_WORKERS, /* "workers behind": windows are full of bytes waiting to be chunked */
} ssr_short;

const char *ssdread_short_name(ssr_short s);

/* How a file ended, for the finish callback. */
typedef enum {
	SSR_DONE = 0,     /* every byte consumed, in order */
	SSR_FAIL_OPEN,    /* open failed (err says why) */
	SSR_FAIL_READ,    /* a read failed three times (err says why) */
	SSR_SHORT_READ,   /* a read came up short: the file is shorter than its size */
	SSR_DROPPED,      /* the consumer said to stop reading it */
	SSR_STOPPED,      /* the reader was stopped first */
} ssr_end;

typedef struct {
	int workers;      /* chunking threads; 0: the performance cores (ssdread_pcores) */
	int open_cap;     /* most files open at once; 0: max(4 x workers, max_target), at most 256 */
	int window;       /* most reads in one file's window; 0: 8 */
	int pool;         /* buffers in the pool; 0: open_cap x window + workers */
	size_t read_size; /* 0: 512 KiB (measured: see ssdread.c) */
	int target;       /* reads in flight to aim for at first; 0: 8 */
	int max_target;   /* the most the target may become (reader threads); 0: 128 */
	int64_t stall_ns; /* a file's cursor still this long: a stall; 0: 5 s */
	int64_t slow_ns;  /* a read longer than this is trouble (the stall line); 0: 500 ms */

	void *ctx; /* handed to every callback */
	/* Opens a file for reading; returns its descriptor, or -1 with err set. */
	int (*open)(void *ctx, void *file, qerr *err);
	/* Reads n bytes at off (NULL: pread). Returns the bytes read (fewer only
	 * at the end of the file), or -1 with err set. Tests inject faults here. */
	ssize_t (*read)(void *ctx, void *file, int fd, void *buf, size_t n, uint64_t off, qerr *err);
	/* The file's next bytes, in order, on a worker thread (never two at once
	 * for one file). Returns false to stop reading the file (SSR_DROPPED). */
	bool (*consume)(void *ctx, void *file, const uint8_t *b, size_t n, uint64_t off);
	/* The file is done with, its descriptor closed. Any thread. err is set
	 * for SSR_FAIL_OPEN and SSR_FAIL_READ. */
	void (*finish)(void *ctx, void *file, ssr_end how, const qerr *err);
	/* A stall record (Behavior 5), one per stalled file, for the log: the
	 * file's name (from describe, NULL without it) and the details. Called
	 * unlocked: the file may have finished by then, so don't dereference it. */
	void (*stall)(void *ctx, void *file, const char *name, const char *details);
	/* Names a file for a stall record (its path), called under the reader's
	 * lock while the file is surely open. The string is the reader's to free. */
	char *(*describe)(void *ctx, void *file);
	/* Names a file for the display's list, the same way; NULL: no names. */
	char *(*show)(void *ctx, void *file);
	/* Something looks wrong with the drive: a read failed, or took longer
	 * than slow_ns. The scan decides what to do (the degraded fallback). */
	void (*trouble)(void *ctx, const char *why);
	/* One read finished (for the tuner's measurements). */
	void (*read_done)(void *ctx, int64_t start_mono, int64_t end_mono, size_t n);
} ssdread_opts;

/* The number of performance cores (hw.perflevel0.physicalcpu on macOS; all
 * online CPUs elsewhere). */
int ssdread_pcores(void);

/* Starts the reader's threads. The options are copied. */
ssdread *ssdread_new(const ssdread_opts *o);

/* Queues a file of size bytes. Files are opened in the order queued. */
void ssdread_push(ssdread *r, void *file, uint64_t size);

/* No more files will be queued. */
void ssdread_close_queue(ssdread *r);

/* Changes the reads in flight to aim for (the tuner's number), within 1 and
 * max_target. */
void ssdread_set_target(ssdread *r, int target);

/* Takes back every file queued and not yet opened, in queue order, into
 * *out (the caller's to free): they get no finish callback. For a switch
 * to another reader mid-run (the scan's degraded fallback, Behavior 7). */
size_t ssdread_take_queued(ssdread *r, void ***out);

/* Turns the stall watch on or off. A stall is defined on a healthy drive
 * (Behavior 5); once the scan has judged the drive degraded, files still
 * being read here aren't stalls, they're slow. */
void ssdread_watch_stalls(ssdread *r, bool on);

/* Stops: no new reads; reads in flight finish; every file not finished ends
 * SSR_STOPPED. */
void ssdread_stop(ssdread *r);

/* Waits until every queued file has finished (after ssdread_close_queue),
 * or the reader has stopped and every file has been finished. */
void ssdread_wait(ssdread *r);

/* Joins the threads and frees everything. Call after ssdread_wait. */
void ssdread_free(ssdread *r);

/* One open file, for the display: oldest-opened first. */
typedef struct {
	void *file; /* may finish once ssdread_stats_get returns: don't dereference */
	char *name; /* from show, or NULL; the caller frees it */
	uint64_t size, cursor;
	uint64_t window_bytes; /* cursor to the end of its furthest read */
	uint64_t held_bytes;   /* read, waiting for the bytes before them or a worker */
	int64_t opened_mono, moved_mono;
} ssdread_fileview;

typedef struct {
	int target, actual;        /* reads in flight wanted, and outstanding now */
	int open, open_cap, open_peak;
	int workers, window, pool, pool_free;
	size_t read_size;
	uint64_t hold_bytes;       /* read and not yet consumed */
	uint64_t pool_bytes;       /* the pool's size: the hold's bound */
	ssr_short shortfall;       /* now; NONE when actual >= target or nothing is left */
	int64_t stalls;            /* stall records written */
	int stalled_now;           /* open files stalled right now */
	int64_t busy_ns;           /* time workers spent in consume, all workers, so far */
	uint64_t bytes_read, files_done, files_failed, files_queued;
	size_t nfiles;
	ssdread_fileview *files;   /* oldest-opened first, at most max_files; ssdread_stats_free */
} ssdread_stats;

void ssdread_stats_get(ssdread *r, ssdread_stats *s, size_t max_files);
void ssdread_stats_free(ssdread_stats *s);

/* Whether a shortfall happened since the last call, and the last reason
 * seen; clears it. The scan's control loop asks this before letting the
 * tuner count an interval (Behavior 5, tuner honesty). */
bool ssdread_take_shortfall(ssdread *r, ssr_short *why);

#endif
