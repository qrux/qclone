/* internal.h: the dispatcher's insides, shared by its files and its tests. */
#ifndef QCLONE_DISPATCH_INTERNAL_H
#define QCLONE_DISPATCH_INTERNAL_H

#include "dispatch/dispatch.h"

#define DISPATCH_DEFAULT_STUCK_AFTER (50 * NS_MS)
#define DISPATCH_DEFAULT_QUEUE 32        /* a SATA drive's command queue, when nothing better is known */
#define DISPATCH_PROBE_RESERVE 8         /* slots kept for probing (half a queue of 16 or less): R is at most Q - 8 */
#define DISPATCH_STARVED_AFTER (100 * NS_MS) /* a lane short of work this long: nothing to measure */

struct dispatch_region {
	dispatch_file *f;
	dispatch_spans todo; /* what's left to hand out: todo.v[head:] */
	size_t head;
	int64_t index;       /* its place in the file: offset / region size */
	bool zero;           /* nothing to read, but one empty job must still go, so the file is opened and finished */
	int rank;            /* its place in the file's breadth-first descent: 0 is its start, then its middle, its quarters, ... */
	_Atomic int64_t left; /* bytes not yet handed out (todo's total, for readers other than the dispatcher) */
	_Atomic int64_t inflight;
	_Atomic int64_t stuck; /* reads of it in flight now that count as stuck */
	atomic_bool last_slow; /* its last finished read took longer than stuck_after */
	atomic_bool proven;    /* a read of it has finished */
	_Atomic int64_t judged; /* when its last read finished (ns from start + 1): the verdict's age */
};

typedef VEC(dispatch_region *) region_vec;
typedef VEC(dispatch_file *) file_vec;

/* gate admits up to limit workers at once; the limit can change at any time.
 * Lowering it doesn't interrupt anyone: the extra workers finish their chunk
 * and then wait. */
typedef struct {
	pthread_mutex_t mu;
	pthread_cond_t cond;
	int limit, inflight;
	bool open;
} dispatch_gate;

struct dispatch_queue {
	pthread_mutex_t mu;
	pthread_cond_t kick_c;
	file_vec fifo;
	size_t head;
	file_vec win; /* a binary heap on (key, seq) */
	int window;
	bool closed;
	int64_t last_push; /* mono_ns; 0: never */
	bool kick;         /* a file arrived, or the walk ended, since the last wait_kick */
	/* notify nudges the dispatcher too (set before any thread runs). */
	void (*notify)(void *ctx);
	void *notify_ctx;
};

/* splitSample is the counters measure_split compares, at one moment. */
typedef struct {
	int64_t at; /* ns from start + 1; 0: none yet */
	devstat_stats disk;
	int64_t calls, bytes;
} split_sample;

/* slot is one worker's read in flight, as the control loop sees it, and the
 * worker's mailbox for the dispatcher's reply. */
typedef struct {
	pthread_mutex_t mu;
	dispatch_region *r;
	int64_t start; /* from the run's start; < 0 when not reading */
	int lane;      /* the lane the read went out in */
	bool stuck;    /* counted in dispatch.stuck and r->stuck now */
	bool was;      /* counted as stuck at some point: not a flying read */

	/* Under dispatch.ev_mu: the reply to the worker's request. */
	pthread_cond_t reply_c;
	bool has_job, closed;
	dispatch_job job;
} dispatch_slot;

enum { HOW_SET, HOW_DEFAULT, HOW_MEASURED, HOW_DISK };

struct dispatch {
	dispatch_options opt;
	dispatch_caller c;
	dispatch_ahead ahead; /* ahead.ahead NULL: none */
	int64_t start;
	atomic_bool closed;

	tuner *tuner;      /* W */
	tuner *slow_tuner; /* R; NULL when there's no slow lane or it's fixed */
	dispatch_gate gate;
	int64_t stuck_after;
	int64_t stall_line;
	int64_t front_window;
	_Atomic int64_t queue;  /* Q */
	atomic_int queue_how;   /* HOW_* */
	_Atomic int64_t flying; /* W */
	_Atomic int64_t slow_lane; /* R */
	atomic_bool slow_on;       /* the slow tuner is in use (Q leaves room for a slow lane) */
	_Atomic int64_t in_lane[DISPATCH_NLANES];
	_Atomic int64_t stuck;   /* reads in flight now that count as stuck */
	_Atomic int64_t reading; /* reads in flight now */
	_Atomic int64_t peak_stuck;
	_Atomic int64_t quarantine; /* slow regions with chunks waiting */
	atomic_bool filling;        /* everything explored and nothing fresh: slow work fills the queue, probes first on the reserve */
	_Atomic int64_t chunk;      /* bytes per read now: opt.chunk, the disk's largest read, or measured (measure_split) */
	atomic_int chunk_how;       /* HOW_*: where the chunk size came from */
	_Atomic int64_t read_calls; /* reads of the source made (every read_at counted), and their bytes, */
	_Atomic int64_t read_call_b; /* for measure_split to set against the disk's own counts */
	split_sample split;          /* measure_split's last sample (tick's own) */
	bool split_can_hide;         /* a bridge could cut the source's reads (dispatch_split_can_hide) */
	_Atomic int64_t probed;      /* probes finished */
	_Atomic int64_t probe_fresh; /* of those, the ones that came back fresh */
	_Atomic int64_t sweep_from;  /* when the probes' current pass began (ns from start + 1); 0: no probe yet */
	_Atomic int64_t sweeps;      /* passes finished */
	_Atomic int64_t sweep_done;  /* slow regions judged again this pass */
	_Atomic int64_t sweep_of;    /* slow regions in all */
	_Atomic int64_t fly_short;   /* since when W couldn't be filled for lack of fresh work (ns from start + 1); 0: it could */
	_Atomic int64_t slow_short;  /* since when R wasn't in force or couldn't be filled; 0: it was */
	_Atomic int64_t ineligible;  /* reads not handed out, or not yet, for want of eligibility */

	dispatch_queue q;

	/* Events for the dispatcher's thread (Go's want, kick and nudge
	 * channels): ev_pending says something changed; want lists the workers
	 * waiting for a chunk, oldest first. quit: the dispatcher has nothing
	 * more (Go's closed quit channel). */
	pthread_mutex_t ev_mu;
	pthread_cond_t ev_c;
	atomic_bool ev_pending;
	int want[DISPATCH_MAX_QUEUE];
	int want_head, want_n;
	bool quit;

	dispatch_slot *workers; /* DISPATCH_MAX_QUEUE */
	size_t rr;              /* the dispatcher's round-robin position */
	file_vec lane;          /* the files holding the slow lane's places (the dispatcher's own) */
	int files_open;         /* files with regions still to hand out (the dispatcher's own count) */
	_Atomic int64_t open_now;

	stoptok *stop; /* the run's (dispatch_run) */
	stoptok own_stop;
	bool run_over; /* under stop->m: dispatch_run is finishing */
};

/* Shared between dispatch.c, calibrate.c and queue.c, and open to the tests. */
void dispatch_queue_init(dispatch_queue *q, int window);
void dispatch_queue_destroy(dispatch_queue *q);
void dispatch_gate_init(dispatch_gate *g, int limit);
void dispatch_gate_destroy(dispatch_gate *g);
void dispatch_gate_acquire(dispatch_gate *g);
void dispatch_gate_release(dispatch_gate *g);
void dispatch_gate_set_limit(dispatch_gate *g, int n);
void dispatch_gate_open_all(dispatch_gate *g);

region_vec dispatch_start_file(dispatch *d, dispatch_file *f); /* the new regions (the vec is the caller's to free) */
void dispatch_measure_queue(dispatch *d, region_vec *open, bool *walk_done);
/* dispatch_wait_event waits at most ns for something to change (a want, a
 * kick, a poke, a stop). */
void dispatch_wait_event(dispatch *d, int64_t ns);

/* Tests: breadth_first fills order[0..n) (the caller's, n long). */
void dispatch_breadth_first(int n, int *order);
dispatch_region *dispatch_lane_region(dispatch *d, region_vec *open, int64_t r);
bool dispatch_pick(dispatch *d, region_vec *open, bool *walk_done, dispatch_job *out);
int64_t dispatch_bytes_left(dispatch_file *f);
/* What a worker does around a read: begin_read when it starts, end_read when
 * it's over (returns whether it ever counted as stuck), finished when the
 * chunk is done. */
void dispatch_begin_read(dispatch *d, int id, dispatch_region *r, int lane, int64_t now);
bool dispatch_end_read_at(dispatch *d, int id, int64_t now);
void dispatch_finished(dispatch *d, const dispatch_job *j);
void dispatch_mark_stuck(dispatch *d, int64_t now);
/* go_duration is Go's Duration.String for d rounded to the millisecond. */
void dispatch_go_duration(char out[48], int64_t d);

#endif
