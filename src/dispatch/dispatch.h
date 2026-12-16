/* dispatch.h: qclone's SSD read dispatcher, shared by copy mode and the scan
 * (spec qclone-v7.3 5.2.10, 5.7): it decides which read goes out next, and
 * leaves what's done with the bytes to its caller (copy mode writes them; the
 * scan chunks them).
 *
 * Files come from a queue the caller fills (in hash order, among the next
 * 1,024 found, or in the order found). Each is cut into regions (32 MiB),
 * each judged on its own: unknown until a read of it comes back, then fresh
 * while its reads take less than stuck_after (50 ms), or slow, and
 * quarantined, once one doesn't. A read is one command to the drive (the
 * chunk is the largest read the disk takes at once), so reads in flight
 * count what the drive counts, and never exceed the queue length Q, measured
 * at the start (calibrate.c): nothing waits in macOS's queue, where a fresh
 * read would sit behind slow ones and be judged by the wait. Slow files are
 * quarantined: only R of them at a time (the slow lane, R measured, at most
 * Q - 8), fewest bytes left first, get reads, one each; the rest are paused.
 * The other slots explore: W flying reads of fresh regions (W tuned); when
 * there's no fresh work, tries of unknown regions, breadth first; and with
 * nothing to try, probes, which read slow regions again, stalest verdict
 * first. 8 slots (the reserve) are never the slow lane's, and once slow work
 * fills the queue, probes still come first on 8, so probing never stops.
 *
 * Front to back (qclone v8 Behavior 7.2, the scan's degraded fallback): with
 * dispatch_options.front_to_back, each file is read strictly in offset order,
 * from its first unread byte forward (no breadth-first tries), and no read is
 * handed out that ends more than front_window reads past the file's cursor
 * (dispatch_caller.cursor). Everything else is as above.
 *
 * How it differs from Go: errors are qerr out-parameters; durations and
 * instants are int64 nanoseconds (instants on mono_ns()'s clock); Go's
 * interfaces (Caller, Ahead) are structs of function pointers plus a ctx;
 * context.Context is a stoptok *; Go's string fields in Stats are static
 * strings.
 *
 * Threads: dispatch_run starts the dispatcher's own thread and a pool of
 * DISPATCH_MAX_QUEUE workers, and returns when all have stopped. Unless a
 * function says otherwise it may be called from any thread. */
#ifndef QCLONE_DISPATCH_H
#define QCLONE_DISPATCH_H

#include "base/base.h"
#include "devstat/devstat.h"
#include "tuner/tuner.h"

/* DISPATCH_HASH_WINDOW is how many found files hash order chooses among. */
#define DISPATCH_HASH_WINDOW 1024

#define DISPATCH_DEFAULT_CHUNK (256 << 10)
#define DISPATCH_DEFAULT_REGION (32LL << 20)
#define DISPATCH_MAX_QUEUE 256                    /* workers in the pool */
#define DISPATCH_MAX_OPEN_FILES 1024              /* files open at once: explored, paused, or being read */
#define DISPATCH_TICK (20 * NS_MS)                /* the dispatcher looks again at least this often */
#define DISPATCH_DEFAULT_STALL_LINE (500 * NS_MS) /* a read this slow means its disk has a problem */
#define DISPATCH_FRONT_WINDOW 8                   /* front_to_back's reads past the cursor, by default */

/* Lanes a read can go out in. */
enum {
	DISPATCH_LANE_FLY,   /* a fresh region's chunk: one of W */
	DISPATCH_LANE_SLOW,  /* a slow region's chunk: counted as stuck from the start */
	DISPATCH_LANE_TRY,   /* the first read of an unknown region */
	DISPATCH_LANE_PROBE, /* a slow region read again, to see whether it's still slow */
	DISPATCH_NLANES
};

/* dispatch_calibrate_budget is how long to look for fresh data before
 * settling for a queue of 32 (5 s). A variable, as in Go, so tests can
 * shorten it; set it only while no dispatcher runs. */
extern int64_t dispatch_calibrate_budget;

typedef struct dispatch dispatch;
typedef struct dispatch_queue dispatch_queue;
typedef struct dispatch_region dispatch_region;
typedef struct dispatch_file dispatch_file;

/* dispatch_span is a stretch of a file: len bytes from off. */
typedef struct {
	int64_t off, len;
} dispatch_span;
typedef VEC(dispatch_span) dispatch_spans; /* push with vec_push */

/* dispatch_file is one file as the dispatcher sees it. The caller makes it
 * (dispatch_file_init: embedded in its own record, or allocated), puts its
 * own state in data, and pushes it on the queue.
 *
 * Ownership: the file is always the caller's. The dispatcher holds it from
 * the push until its last reference is released (dispatch_caller.release
 * bringing the caller's count to 0); after that it never touches the file,
 * and the caller may dispatch_file_destroy it, even from inside that release
 * callback. A file pushed but never started (the run was stopped first) is
 * the caller's to destroy once dispatch_run has returned. */
struct dispatch_file {
	int64_t size;
	uint64_t key, seq; /* the queue's order: path hash (or seq), then the order found; set before the push */
	void *data;        /* the caller's */

	/* The rest is the dispatcher's own: read it through the functions below. */
	_Atomic int64_t done;    /* bytes the caller has finished with (dispatch_file_add_done) */
	_Atomic int64_t reads;   /* reads of it in flight now */
	_Atomic int64_t flying;  /* of those, flying reads (fresh regions) */
	_Atomic int64_t slow_out; /* of those, slow-lane reads */
	atomic_bool in_lane;     /* it holds one of the slow lane's R places */
	_Atomic int64_t probing; /* probes of it in flight now (at most one) */
	atomic_bool ever_slow;   /* a read of it has been slow */
	dispatch_region **regions; /* set before the file is listed as active (started), then never changed */
	size_t nregions;
	size_t regions_left; /* regions still with chunks to hand out (the dispatcher's own count) */
	size_t front;        /* front_to_back: no region before this one has work left (the dispatcher's own) */
};

/* dispatch_file_init readies f (zeroing the dispatcher's part).
 * dispatch_file_destroy frees what the dispatcher hung on it (its regions);
 * f itself is the caller's memory. NULL-safe. */
void dispatch_file_init(dispatch_file *f, int64_t size, uint64_t key, uint64_t seq, void *data);
void dispatch_file_destroy(dispatch_file *f);

/* dispatch_file_add_done counts n more of f's bytes finished, for the slow
 * lane's "fewest bytes left" (copy mode: written; the scan: read). */
void dispatch_file_add_done(dispatch_file *f, int64_t n);
/* dispatch_file_done is how many of f's bytes are finished. */
int64_t dispatch_file_done(dispatch_file *f);
/* dispatch_file_reading: a read of f is in flight now. */
bool dispatch_file_reading(dispatch_file *f);
/* dispatch_file_in_slow_lane: f holds one of the slow lane's places. */
bool dispatch_file_in_slow_lane(dispatch_file *f);
/* dispatch_file_recovered: f has had slow reads, isn't quarantined, and a
 * fresh region of it is being read. */
bool dispatch_file_recovered(dispatch_file *f);
/* dispatch_file_quarantined: f is paused. Nothing fresh is left in it, some
 * of it is slow (stuck reads out, or slow regions waiting), and it doesn't
 * hold a place in the slow lane, so it gets no reads. Callable once f is
 * started (the display asks about files the caller listed in started). */
bool dispatch_file_quarantined(dispatch_file *f);
/* dispatch_file_regions are f's regions, in offset order (set once the
 * dispatcher starts it); *n gets how many. Borrowed. */
dispatch_region *const *dispatch_file_regions(dispatch_file *f, size_t *n);

/* A region is a stretch of a file, at most region_size long, that the
 * dispatcher hands out chunk by chunk and judges on its own: unknown until a
 * read of it has finished, then fresh while its reads come back fast, or slow
 * (quarantined) once one doesn't. Data written together sits together and
 * ages together, so one read is a good guess for the rest of a region, while
 * a big file can hold old and fresh stretches side by side. Regions belong
 * to their file. */

/* dispatch_region_file is the file r belongs to. */
dispatch_file *dispatch_region_file(dispatch_region *r);
/* dispatch_region_exhausted: everything in r has been handed out. The
 * dispatcher's own: ask from its thread (its hooks: ahead, eligible). */
bool dispatch_region_exhausted(dispatch_region *r);
/* dispatch_region_left is how many of r's bytes haven't been handed out. */
int64_t dispatch_region_left(dispatch_region *r);
/* dispatch_region_inflight is how many reads of r are out now. */
int64_t dispatch_region_inflight(dispatch_region *r);
/* dispatch_region_next_off is where r's next read starts (false: nothing
 * left). The dispatcher's own; callers ask from its thread, through its
 * hooks. */
bool dispatch_region_next_off(dispatch_region *r, int64_t *off);
/* dispatch_region_next_len is how long r's next read would be with chunk c
 * (the dispatcher's own, as next_off). */
int64_t dispatch_region_next_len(dispatch_region *r, int64_t c);
/* dispatch_region_fresh: r has work left, and its reads come back fast.
 * dispatch_region_slow: r has work left, and its reads are slow. (The
 * dispatcher's own, as next_off.) */
bool dispatch_region_fresh(dispatch_region *r);
bool dispatch_region_slow(dispatch_region *r);

/* dispatch_job is one read: n bytes of f at off, in a lane. n is 0 for the
 * one empty job of a file with nothing to read. */
typedef struct {
	dispatch_file *f;
	dispatch_region *r;
	int64_t off;
	int64_t n;
	int lane;
} dispatch_job;

/* dispatch_buf is a worker's read buffer, kept from read to read (Go's
 * *[]byte): dispatch_aligned_buf gives n bytes of it. */
typedef struct {
	void *p;
	size_t cap;
} dispatch_buf;

/* dispatch_aligned_buf returns n bytes of b, growing it as needed (to a power
 * of two, at least 64 KiB), starting on a 16 KiB boundary so uncached I/O
 * can go straight to the disk. Growing doesn't keep the old bytes.
 * dispatch_buf_free lets it go. */
void *dispatch_aligned_buf(dispatch_buf *b, size_t n);
void dispatch_buf_free(dispatch_buf *b);

/* dispatch_caller is what the dispatcher needs from whoever uses it (Go's
 * dispatch.Caller interface). Each function gets ctx back first. All are
 * required but cursor (front_to_back only). Which thread calls what:
 *
 *   the dispatcher's thread: start, started, gone, ref, release (its own
 *     reference), abandon, open and read_at (measuring the queue), cursor;
 *   the workers (any of DISPATCH_MAX_QUEUE threads, concurrently): read,
 *     gone, abandon, release;
 *   calibrate's threads (several at once, measuring the queue): read_at;
 *   endRead's caller (a worker, inside read): trouble.
 *
 *   start     readies f when the dispatcher takes it from the queue, and
 *             pushes what's left of it to read onto *out (empty, the
 *             dispatcher's; vec_push), in offset order. Nothing left: one
 *             empty job still goes out, so f is opened and finished. Spans
 *             may begin past 0 (a file handed over mid-read starts at its
 *             cursor).
 *   started   f's regions are set (dispatch_file_regions); it's now in
 *             flight.
 *   gone      f failed or was stopped: nothing more of it is handed out.
 *   ref       one more reference to f (a read of it goes out).
 *   release   one ends (a read finished, or the dispatcher handed out the
 *             last of it). The first reference is the dispatcher's own, from
 *             start: the caller sets its count to 1 there. When the count
 *             reaches 0 the dispatcher is done with f.
 *   abandon   the dispatcher stops with f not all handed out (the run was
 *             stopped); its own reference is released right after.
 *   read      does job *j for worker id: reads it (with the caller's
 *             retries) and does what the caller does with the bytes; returns
 *             the bytes read. It calls dispatch_end_read(d, id) once the
 *             reading itself is over, before anything slower. *clean is
 *             preset to true; set it false when the read ran into unreadable
 *             sectors, so the tuners learn nothing from it. buf is the
 *             worker's own (dispatch_aligned_buf); stop is the run's.
 *   open      opens f for reading (measuring the queue reads files the
 *             dispatcher has started, before any job): 0, or -1 with err.
 *   read_at   reads n bytes of f at off into b: the bytes read (short only
 *             at the end of the file, which counts as a failure, as Go's
 *             io.EOF did), or -1 with err.
 *   trouble   a read took longer than the stall line; why is "a read took
 *             1.234s" (Go's Duration wording), valid during the call.
 *   cursor    front_to_back only: where f's reader has consumed it to, in
 *             order (an offset in the file; the scan's stream cursor). The
 *             dispatcher hands out no read of f that ends past cursor +
 *             front_window x chunk. NULL reads as 0. */
typedef struct {
	void *ctx;
	void (*start)(void *ctx, dispatch_file *f, dispatch_spans *out);
	void (*started)(void *ctx, dispatch_file *f);
	bool (*gone)(void *ctx, dispatch_file *f);
	void (*ref)(void *ctx, dispatch_file *f);
	void (*release)(void *ctx, dispatch_file *f);
	void (*abandon)(void *ctx, dispatch_file *f);
	int64_t (*read)(void *ctx, stoptok *stop, const dispatch_job *j, dispatch_buf *buf, int id, bool *clean);
	int (*open)(void *ctx, dispatch_file *f, qerr *err);
	ssize_t (*read_at)(void *ctx, dispatch_file *f, void *b, size_t n, int64_t off, qerr *err);
	void (*trouble)(void *ctx, const char *why);
	int64_t (*cursor)(void *ctx, dispatch_file *f);
} dispatch_caller;

/* dispatch_ahead is optional (Go's dispatch.Ahead): what copy mode's ordered
 * writer needs next goes ahead of every lane (the region ahead returns), and
 * the rest is read only while *room says so. Called on the dispatcher's
 * thread with chunk (bytes per read now) and inflight (bytes of reads out
 * now); returns a region of one of the caller's started files, or NULL.
 * front_to_back doesn't apply to the region it returns. */
typedef struct {
	void *ctx;
	dispatch_region *(*ahead)(void *ctx, int64_t chunk, int64_t inflight, bool *room);
} dispatch_ahead;

/* dispatch_options configure a dispatcher. Zero is the default for each. */
typedef struct {
	int readers;        /* flying reads at the start (W) */
	tuner_config tuner; /* for W; tuner.max_readers is an optional limit (under 1: tuner_default_config()) */
	int slow_lane;      /* R at the start; R is measured unless slow_fixed */
	bool slow_fixed;    /* keep R at slow_lane (0: no slow lane) */
	int queue;          /* Q, the most reads in flight; 0: measured at the start, else 32 */
	bool no_lanes;      /* read every region alike, in order, readers at a time (rclone's way, to compare) */
	int64_t stuck_after; /* ns: a read in flight this long is slow (0: 50 ms) */
	int64_t stall_line;  /* ns: a read this slow is trouble (0: 500 ms) */
	int chunk;           /* bytes per read (0: max_read, at most 256 KiB) */
	int64_t max_read;    /* the largest read the source disks take in one command (0: not known) */
	int64_t region_size; /* 0: 32 MiB */
	bool fixed;          /* never change W or R */
	int window;          /* the queue's window: DISPATCH_HASH_WINDOW for hash order, else 1 */
	int max_open;        /* files open at once (0: 1,024) */

	/* eligible is optional: a read of r (n bytes) that isn't eligible isn't
	 * handed out (the scan's hold, 5.7.3). Every lane's choice skips such
	 * regions. Called on the dispatcher's thread with eligible_ctx. */
	bool (*eligible)(void *ctx, dispatch_region *r, int64_t n);
	void *eligible_ctx;

	/* source_stats is the source disk's own counters (stats NULL: none, or
	 * more than one disk), for measuring whether reads are being split.
	 * Borrowed: the dispatcher polls it from dispatch_tick and never closes
	 * it; it must outlive the dispatcher's use. */
	devstat_source source_stats;

	/* front_to_back: each file is read strictly in offset order, from its
	 * first unread byte forward (no breadth-first tries), and no read is
	 * handed out that ends more than front_window reads (of the chunk now)
	 * past the file's cursor (dispatch_caller.cursor, required). Lanes, the
	 * slow lane, probes, measuring the queue, the tuners, stuck marking and
	 * the open-files cap work as without it. Reads of a file the caller
	 * reports gone skip both rules (they're dropped without touching the
	 * disk). Off by default (copy mode). The scan's degraded fallback, qclone
	 * v8 Behavior 7.2. */
	bool front_to_back;
	int front_window; /* reads past the cursor (0: DISPATCH_FRONT_WINDOW, 8) */

	/* Tests only: R's tuner configuration instead of
	 * dispatch_slow_tuner_config(DISPATCH_MAX_QUEUE) (Go's WithSlowTuner). */
	bool slow_tuner_set;
	tuner_config slow_tuner;
} dispatch_options;

/* dispatch_options_with_slow_tuner replaces R's tuner configuration (tests
 * only). */
void dispatch_options_with_slow_tuner(dispatch_options *o, tuner_config c);

/* dispatch_slow_tuner_config: R is judged on every read, slow ones among
 * them, which finish in lumps seconds apart, so each measurement needs longer
 * and more of them. A measurement counts only reads begun after the change,
 * so it waits out the reads already in flight (settle): with a full queue of
 * slow reads that's most of a second, and any of it left in the window would
 * read as a loss for every change tried. */
tuner_config dispatch_slow_tuner_config(int max);

/* dispatch_reserve is how many of q slots the slow lane never gets, and
 * probes come first on once slow work fills the queue: 8, or half a queue
 * of 16 or less, so a short queue still has a slow lane. */
int64_t dispatch_reserve(int64_t q);

/* dispatch_new prepares a dispatcher; start is the run's start (mono_ns).
 * *c is copied; ahead may be NULL (copied when not). The dispatcher is the
 * caller's: dispatch_free it after dispatch_run has returned (or if it never
 * ran). */
dispatch *dispatch_new(const dispatch_caller *c, const dispatch_ahead *ahead, dispatch_options opt, int64_t start);
void dispatch_free(dispatch *d); /* NULL-safe; files still queued stay the caller's */

/* dispatch_get_queue is the files waiting (Go's Dispatcher.Queue): the
 * caller pushes, and closes it when the walk ends. Borrowed. */
dispatch_queue *dispatch_get_queue(dispatch *d);
/* dispatch_chunk is the bytes per read now. */
int64_t dispatch_chunk(dispatch *d);

/* dispatch_split_can_hide says whether a bridge (USB, Thunderbolt, an
 * enclosure) could sit between a disk on this interconnect and the Mac and cut
 * its reads into smaller commands than it publishes: false for a Mac's
 * internal SSD (Apple Fabric) and PCI-Express, true otherwise or when unknown. */
bool dispatch_split_can_hide(const char *interconnect);
/* dispatch_since is how long the dispatcher has run at t (a mono_ns
 * instant). */
int64_t dispatch_since(dispatch *d, int64_t t);
/* dispatch_count_read counts one read of the source, of n bytes, for
 * measuring split reads. The caller counts every read it makes (salvage's
 * too). */
void dispatch_count_read(dispatch *d, int64_t n);

/* dispatch_run hands out reads to a pool of workers until the queue is
 * closed and empty, or stop is cancelled (NULL: never), and returns when
 * every worker and the dispatcher's thread have stopped. Call it once. */
void dispatch_run(dispatch *d, stoptok *stop);
/* dispatch_done: the dispatcher has handed out everything it will. */
bool dispatch_done(dispatch *d);
/* dispatch_end_read notes that worker id's read is over (the caller calls it
 * from read once the bytes are in, before doing anything slow with them).
 * Calling it again before the next read changes nothing. */
void dispatch_end_read(dispatch *d, int id);

/* dispatch_read_starts restarts worker id's read clock: the caller calls it
 * once the file is open, just before it reads, so opening the source and
 * creating the destination's part don't count as the source's read time (a
 * busy destination was blamed on the source: "a read took 762ms"). */
void dispatch_read_starts(dispatch *d, int id);
/* dispatch_set_queue sets Q, and with it the slow lane's ceiling, Q less the
 * reserve, so some slots are always left to explore and probe. A queue of 1
 * has no slow lane. how is "set", "measured" or "default". */
void dispatch_set_queue(dispatch *d, int q, const char *how);
/* dispatch_poke tells the dispatcher to look again (something it waits on
 * changed: the caller's room for reads, say). */
void dispatch_poke(dispatch *d);
/* dispatch_tick marks stuck reads, measures whether reads are being split,
 * and steps the tuners; the caller calls it every 20 ms, from one thread.
 * now is a mono_ns instant. near_end: too little work is left to measure
 * anything by. */
void dispatch_tick(dispatch *d, int64_t now, bool near_end);
/* dispatch_slow_tuner is R's tuner, or NULL (tests only). Borrowed. */
tuner *dispatch_slow_tuner(dispatch *d);
/* dispatch_open_files is how many files have regions still to hand out. */
int dispatch_open_files(dispatch *d);
/* dispatch_set_max_open sets the most files open at once; call it before
 * dispatch_run. */
void dispatch_set_max_open(dispatch *d, int n);
/* dispatch_in_flight is the reads out now, in all lanes. */
int64_t dispatch_in_flight(dispatch *d);

/* dispatch_stats is the dispatcher's state for the display. No pointers but
 * static strings: copy it by value. */
typedef struct {
	tuner_status tuner, slow_tuner;
	int queue;             /* Q */
	const char *queue_how; /* "measured", "set", or "default" (no fresh data to measure) */
	int slow_lane;         /* R */
	int in_fly, in_slow, in_try, in_probe; /* reads in flight in each lane */
	int reserve;
	bool filling;
	int64_t probed, probed_fresh;
	int sweep, sweep_done, sweep_of;
	const char *chunk_how; /* "set", "default", "disk" or "measured" */
	int reading, stuck, peak_stuck;
	int quarantined;
	int chunk;
	int files_open;
	int64_t ineligible; /* times a read waited for the caller's room (eligible, or front_to_back's window) */
} dispatch_stats;

/* dispatch_get_stats fills *out with the dispatcher's state at now (a
 * mono_ns instant). */
void dispatch_get_stats(dispatch *d, int64_t now, dispatch_stats *out);

/* The queue sits between the walk and the dispatcher. It hands out, from the
 * next `window` files the walk has found, the one with the lowest key: in
 * hash order the key is a hash of the path, so files come out scattered
 * across folders; otherwise it's the order found, and the window is 1. The
 * walk can run ahead without limit, so the totals are known early. It holds
 * the files it's given; they stay the caller's. */

/* dispatch_queue_new is a queue on its own (copy mode's spinning source
 * reads from one without the dispatcher); dispatch_queue_free it. A
 * dispatcher's own queue (dispatch_get_queue) is freed with it. */
dispatch_queue *dispatch_queue_new(int window);
void dispatch_queue_free(dispatch_queue *q); /* NULL-safe */
/* dispatch_queue_push adds a file the walk found. */
void dispatch_queue_push(dispatch_queue *q, dispatch_file *f);
/* dispatch_queue_close: the walk has ended (or the run was stopped). */
void dispatch_queue_close(dispatch_queue *q);
/* dispatch_queue_try_pop returns the next file if one may go now (else
 * NULL); *done (may be NULL) means the walk has ended and nothing is left.
 * While the walk is still finding files it holds out for a full window,
 * unless nothing new has turned up for a moment. now is a mono_ns instant. */
dispatch_file *dispatch_queue_try_pop(dispatch_queue *q, int64_t now, bool *done);
/* dispatch_queue_wait_kick waits at most ns for a file to arrive or the walk
 * to end (Go's Queue.Kick channel), and reports whether one did; a kick
 * that came while nobody waited is remembered once. */
bool dispatch_queue_wait_kick(dispatch_queue *q, int64_t ns);

#endif
