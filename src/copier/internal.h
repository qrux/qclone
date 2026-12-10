/* internal.h: what copier's files share, and what its tests reach into (Go's
 * tests were in the package and used its unexported names). Nothing here is
 * for other modules: they use copier.h. */
#ifndef QCLONE_COPIER_INTERNAL_H
#define QCLONE_COPIER_INTERNAL_H

#include "copier/copier.h"
#include "devstat/devstat.h"
#include "dispatch/dispatch.h"
#include "extent/extent.h"
#include "rate/rate.h"

#include <sys/stat.h>

#include "blake3.h"

/* --- small helpers (util.c) ---------------------------------------------- */

static inline uint64_t cp_float64bits(double f)
{
	uint64_t b;
	memcpy(&b, &f, sizeof b);
	return b;
}
static inline double cp_float64frombits(uint64_t b)
{
	double f;
	memcpy(&f, &b, sizeof f);
	return f;
}

/* cp_map maps 64-bit keys to pointers: base's u64map with the same use
 * (iterate: for i < cap, if used[i] == 1), but deleted slots count toward the
 * load, so a map that sees many puts and deletes (the files in flight) is
 * rebuilt instead of filling with tombstones (base's u64map_put then loops
 * forever looking for an empty slot). */
typedef struct {
	uint64_t *keys;
	void **vals;
	uint8_t *used; /* 0 empty, 1 used, 2 deleted */
	size_t n, dead, cap;
} cp_map;
void cp_map_init(cp_map *m);
void *cp_map_get(const cp_map *m, uint64_t key, bool *found);
void cp_map_put(cp_map *m, uint64_t key, void *val);
bool cp_map_del(cp_map *m, uint64_t key);
void cp_map_free(cp_map *m);

/* cp_strmap maps strings (copied in) to pointers: Go's map[string]T. Not
 * safe for concurrent use. */
typedef struct {
	char **keys;
	void **vals;
	uint8_t *used; /* 0 empty, 1 used, 2 deleted */
	size_t n, dead, cap;
} cp_strmap;
void *cp_strmap_get(const cp_strmap *m, const char *k, bool *found);
void cp_strmap_put(cp_strmap *m, const char *k, void *v);
bool cp_strmap_del(cp_strmap *m, const char *k);
void cp_strmap_free(cp_strmap *m); /* frees the keys, not the values */

/* cp_event is a channel that's only ever closed (Go's chan struct{} closed to
 * say something happened). */
typedef struct {
	pthread_mutex_t m;
	pthread_cond_t c;
	bool set;
} cp_event;
void cp_event_init(cp_event *ev);
void cp_event_set(cp_event *ev);
bool cp_event_is_set(cp_event *ev);
/* Waits until the event is set, or stop (may be NULL) is cancelled. */
void cp_event_wait(cp_event *ev, stoptok *stop);
void cp_event_destroy(cp_event *ev);

/* A JSON value, for reading .map files and smartctl's output with Go's
 * encoding/json rules (strict syntax; keys matched without regard to case;
 * an int field takes only an integer literal). */
typedef enum { CP_JNULL, CP_JBOOL, CP_JNUM, CP_JSTR, CP_JARR, CP_JOBJ } cp_jtype;
typedef struct cp_json {
	cp_jtype t;
	bool b;
	char *s;       /* a string's bytes (may hold NUL), or a number's literal */
	size_t slen;
	struct cp_json *items; /* an array's or object's values */
	char **keys;           /* an object's keys (NUL-terminated, unescaped) */
	size_t n;
} cp_json;
/* cp_json_parse returns the value s holds, or NULL when it isn't valid JSON
 * (one value, nothing but white space around it). */
cp_json *cp_json_parse(const char *s, size_t n);
void cp_json_free(cp_json *j);
/* cp_json_field is the value of key in object j (matched as Go does: the
 * last key that equals it, ignoring ASCII case), or NULL. */
const cp_json *cp_json_field(const cp_json *j, const char *key);
/* cp_json_int reads j into an int64 as Go's Unmarshal would: true with *out
 * set for an integer literal that fits; true, *out untouched, for null;
 * false for anything else (a type mismatch, which fails the Unmarshal). */
bool cp_json_int(const cp_json *j, int64_t *out);
/* cp_json_quote appends s as Go's json.Marshal writes a string (HTML
 * characters and U+2028/9 escaped, invalid UTF-8 as �). */
void cp_json_quote(sbuf *b, const char *s);

/* --- ranges (rescue.c) --------------------------------------------------- */

typedef struct {
	int64_t off, len;
} cp_span;
static inline int64_t cp_span_end(cp_span s) { return s.off + s.len; }

/* cp_ranges is a sorted set of non-overlapping, non-touching spans (Go's
 * ranges). The zero value is empty. A .map's raw pairs are held in the same
 * type, unnormalized. */
typedef VEC(cp_span) cp_ranges;
void cp_ranges_add(cp_ranges *r, int64_t off, int64_t n);
int64_t cp_ranges_total(const cp_ranges *r);
int64_t cp_ranges_last(const cp_ranges *r);
cp_ranges cp_ranges_gaps(const cp_ranges *r, int64_t size); /* new; the caller frees */
cp_ranges cp_ranges_clone(const cp_ranges *r);
cp_ranges cp_ranges_minus(const cp_ranges *r, int64_t off, int64_t n); /* new */
/* cp_ranges_from_pairs normalizes raw [offset, length] pairs, refusing any
 * outside [0, size) or empty: true with *out (the caller frees), else false. */
bool cp_ranges_from_pairs(const cp_ranges *pairs, int64_t size, cp_ranges *out);
/* "4096 bytes at 2105344, ..." (the caller frees). */
char *cp_ranges_describe(const cp_ranges *r, int max);
static inline void cp_ranges_free(cp_ranges *r) { vec_free(r); }
/* "1 range", "2 ranges" (the caller frees). */
char *cp_count(int64_t n, const char *word);

/* cp_map_file is the record kept beside a part (.map) or a rescued file
 * (.bad). */
typedef struct {
	int64_t v;
	char *name;      /* the destination file's name */
	size_t name_len; /* it may hold a NUL (from JSON) */
	int64_t size;    /* the source's size... */
	int64_t mtime;   /* ...and modification time (ns), when the record was made */
	cp_ranges done;  /* [offset, length] written to the part */
	cp_ranges bad;   /* [offset, length] that could not be read */
	cp_ranges skip;  /* [offset, length] skipped by a spinning source's sweep: the next run starts there at the gentle return */
} cp_map_file;
void cp_map_file_free(cp_map_file *m);
/* cp_load_map reads path: 0 with *m filled, or -1 with err (err->code ENOENT
 * when the file isn't there). */
int cp_load_map(const char *path, cp_map_file *m, qerr *err);
/* cp_save_map writes path atomically: a crash leaves the old record or the
 * new one. */
int cp_save_map(const char *path, const cp_map_file *m, qerr *err);
char *cp_part_path(const char *base);
char *cp_map_path(const char *base);
char *cp_marker_path(const char *base);

/* --- the engine's records ------------------------------------------------- */

typedef struct cp_file cp_file;
typedef struct cp_dir_state cp_dir_state;
typedef struct cp_ordered cp_ordered;
typedef struct cp_sweeper cp_sweeper;
typedef struct cp_scratch cp_scratch;
typedef struct cp_segment cp_segment;
typedef struct cp_obuf cp_obuf;
typedef VEC(cp_file *) cp_filevec;

/* cp_file_hash is a file's --verify hash, fed from the stream. */
typedef struct {
	pthread_mutex_t mu;
	blake3_hasher h;
	int64_t n;   /* bytes hashed so far */
	cp_map held; /* offset -> cp_held: chunks ahead of their turn */
	bool lost;   /* a chunk couldn't be held: there's nothing to compare the read-back with */
} cp_file_hash;

/* cp_src_attrs is a source file's extended attributes, read during the walk.
 * With a spinning source they're kept, so installing a file never sends the
 * head back to the catalog mid-sweep (5.3.2). A file whose attributes come
 * to more than CP_CACHE_XATTRS isn't kept; it's read again when installed. */
typedef struct {
	strvec names;
	VEC(uint8_t *) values;
	VEC(size_t) lens;
	bool yellow;
} cp_src_attrs;

/* cp_piece is a stretch of a file to read, and where it is. */
typedef struct {
	cp_file *f;
	int64_t off, n;
	int64_t key; /* the elevator's order: the device offset (or the file offset, for a file streamed by offset) */
} cp_piece;
typedef VEC(cp_piece) cp_pieces;

struct cp_file {
	char *show, *src, *dst, *tmp;
	int64_t size;
	mode_t mode;     /* st_mode */
	int64_t mtime;   /* ns */
	int64_t started; /* mono_ns */
	rate_meter *meter;
	_Atomic int64_t done;
	_Atomic int64_t refs;
	_Atomic int64_t reads; /* the sweep's reads of it in flight now (a spinning source) */
	_Atomic int64_t pins;  /* a sweep reader is using its descriptors: don't close them (C only, see sweep.c) */
	dispatch_file dp;      /* the dispatcher's view of it (data is this file) */

	pthread_mutex_t once_mu; /* Go's sync.Once for open */
	bool once_done;
	bool open_failed;
	qerr open_err;
	int sf, df; /* the source and the part; -1 when not open */

	pthread_mutex_t err_mu;
	char *fail_op;
	char *fail_err;
	atomic_bool failed;
	atomic_bool canceled;

	/* Attributes (records.c). */
	cp_file_hash *hash;  /* --verify's, from the stream */
	cp_dir_state *dir;   /* its destination directory */
	cp_src_attrs *attrs; /* its source's attributes, read in the walk (a spinning source) */

	/* The ordered writer's (ordered.c). */
	bool part_tagged; /* its part wears the yellow tag */
	bool mapped;      /* a .map was saved for it this run */
	cp_obuf *ob;      /* what the buffer holds of it (Go's w.bufs[f]); w.mu */

	/* A spinning source's (sweep.c). */
	extent_vec extents;   /* where it sits on the source disk */
	cp_pieces pieces;     /* waiting to join the elevator */
	int64_t todo;         /* bytes to read this run */
	cp_ranges skip_set;   /* skipped, for the gentle return (range_mu) */

	/* Rescue (rescue.c). base is the part's name without ".part" when it can
	 * be resumed: the plain claim, not a numbered one. */
	char *base;
	cp_ranges patch; /* set when re-reading the zero-filled ranges of a rescued file (Go: non-nil) */
	bool resuming;   /* the part already holds done_set from an earlier run */
	pthread_mutex_t range_mu;
	cp_ranges done_set;
	cp_ranges bad_set;
	bool dirty;
	pthread_mutex_t io_mu; /* guards sf, df and closed against the map flusher */
	bool closed;
	int64_t flushed; /* mono_ns; 0: never */

	_Atomic int hold; /* C only: references to this memory (the engine's own, and the map flusher's) */
	atomic_bool abandoned; /* C only: the dispatcher let go of it unfinished (see cp_retire) */
};

void cp_file_fail(cp_file *f, const char *op, const char *err);
static inline cp_file *cp_file_of(dispatch_file *d) { return (cp_file *)d->data; }
void cp_file_hold(cp_file *f);
void cp_file_unhold(cp_file *f);

/* cp_dir_state follows one destination directory for its yellow tag. */
struct cp_dir_state {
	char *dst, *src; /* src NULL: not known */
	cp_dir_state *parent;
	int pending; /* children not finished: files to copy, and directories not done */
	bool tagged; /* it wears the yellow tag */
	bool done;
	bool keep; /* the source directory has a yellow tag of its own */
};

typedef struct {
	char *dst;
	mode_t mode;
	int64_t mtime;
} cp_dir_attr;

typedef struct {
	int64_t at; /* mono_ns */
	devstat_stats s;
} cp_dev_sample;

typedef struct {
	char role[STATUS_ROLE];
	devstat_source src;
	devstat_stats first;
	int64_t prev_at;
	bool have_prev;
	status_device_view view;
	bool have_first;
	VEC(cp_dev_sample) hist; /* one a second, newest last, up to CP_DEV_HISTORY */
} cp_dev_watch;

/* cp_problem is a disk's sticky problem state. */
typedef struct {
	atomic_bool on;
	_Atomic(char *) why; /* the first reason (set once, freed with the engine) */
} cp_problem;
bool cp_problem_set(cp_problem *p, const char *why);
const char *cp_problem_reason(cp_problem *p);

/* --- the engine ------------------------------------------------------------ */

#define CP_CONTROL_TICK (20 * NS_MS) /* marking stuck reads, stepping the tuners */
#define CP_DEV_HISTORY (120 * NS_S)  /* how far back a disk's rate may reach to find movement */

/* A read fault (tests only): 0, or -1 with err to fail the read. */
typedef int (*cp_read_fault_fn)(void *ctx, const char *show, int64_t off, int64_t n, qerr *err);

struct copier {
	const plan *plan;
	copier_options opt; /* its strings are the engine's copies */
	int64_t start;      /* mono_ns */

	dispatch *d;
	_Atomic uint64_t seq;
	rate_meter *global;
	_Atomic uint64_t peak; /* double bits */

	_Atomic int64_t files_total, files_done, files_skipped, files_failed;
	_Atomic int64_t links, dirs_seen;
	_Atomic int64_t bytes_total, bytes_done, bytes_skipped, bytes_failed;
	_Atomic int64_t read_bytes, retries;
	_Atomic int64_t bytes_resumed, bytes_zeroed, files_rescued;
	_Atomic int64_t bad_ranges, bad_bytes, bad_files;
	atomic_bool scanning, dispatch_done;
	atomic_bool canceled, done;

	pthread_mutex_t mu;
	cp_map active; /* cp_file * -> itself: the files in flight */
	VEC(cp_dir_attr) dirs;
	cp_strmap seen; /* used when the plan's roots overlap */
	bool fold;      /* the destination ignores letter case */
	cp_strmap tmps; /* temporary names in use this run (folded) */
	cp_event scan_end;
	VEC(cp_dev_watch *) devs;
	cp_dev_watch *src_dev; /* the one source disk, when there is exactly one */
	bool devs_closed;

	/* Attributes and the problem state (records.c). */
	int64_t stall_line;
	cp_problem src_problem, dst_problem;
	stoptok run;           /* the run's own stop token: Go's stopRun cancels it (a destination with a problem) */
	stoptok *parent;       /* the caller's (NULL: none), set before the run's threads start */
	atomic_bool run_live;  /* run is in use (Go: stopRun set) */
	bool src_hdd;          /* the source is a spinning disk */
	_Atomic int64_t held;  /* out-of-order chunk bytes held for --verify's hash */
	_Atomic int64_t verified;
	pthread_mutex_t dir_mu;
	cp_strmap dir_by_dst; /* -> cp_dir_state * */
	bool walk_over;       /* dir_mu */
	cp_ordered *ordered;
	cp_sweeper *sw;     /* a spinning source's state */
	atomic_bool direct; /* write straight into parts, even with the ordered writer (it has finished) */
	bool dst_hdd;
	const char *src_how, *dst_how;
	char *start_err; /* why run can't start (the scratch disk); NULL: it can */

	/* C only: every file record not yet retired, freed with the engine; and
	 * the regions of files the dispatcher abandoned, kept until dispatch_run
	 * has returned (see cp_retire). */
	pthread_mutex_t files_mu;
	cp_map files;
	VEC(dispatch_file) graveyard;

	/* Tests only. */
	cp_read_fault_fn read_fault;
	void *read_fault_ctx;
	void (*before_verify)(void *ctx, const char *show, int part); /* runs before a part is read back for --verify */
	void *before_verify_ctx;
};

/* cp_stopped: the run is stopping, by the caller or by itself (Go's
 * ctx.Err() != nil on the run's child context, which a stop of the parent
 * reaches at once: the run token alone would learn of it a moment later,
 * from watch_main). */
static inline bool cp_stopped(copier *e) { return stop_done(&e->run) || (e->parent != NULL && stop_done(e->parent)); }

/* engine.c */
void cp_log_err(copier *e, const char *op, const char *path, const char *err);
void cp_log_errf(copier *e, const char *op, const char *path, const char *fmt, ...) QC_PRINTF(4, 5);
char *cp_tmp_base(copier *e, const char *dst);
void cp_claim_tmp(copier *e, const char *dst, char **name, char **base);
void cp_release_tmp(copier *e, const char *name);
int cp_open_part_file(copier *e, cp_file *f, qerr *err); /* the descriptor, or -1 */
int cp_store(copier *e, cp_file *f, int64_t off, const void *b, int64_t n);
void cp_counted(copier *e, cp_file *f, int64_t n);
/* cp_read_at reads n bytes of f at off: the bytes read, with *ek 0 (all of
 * them), 1 (the end of the file came first: Go's io.EOF) or 2 (an error, in
 * err). */
int64_t cp_read_at(copier *e, cp_file *f, void *b, int64_t n, int64_t off, int *ek, qerr *err);
void cp_release(copier *e, cp_file *f);
void cp_settle(copier *e, cp_file *f);
void cp_retire(copier *e, cp_file *f);
void cp_poll_devices(copier *e, int64_t now, bool force);
char *cp_existing_ancestor(const char *p);
int cp_mkdir_all(const char *path, mode_t perm, qerr *err);
int cp_chtimes(const char *path, int64_t mtime, qerr *err);
const char *cp_errno_text(int code, char out[128]);

/* records.c */
#define CP_HOLD_BUDGET (64LL << 20)        /* the most out-of-order chunk data held for hashing from the stream */
#define CP_DEFAULT_STALL_LINE (500 * NS_MS) /* a read this slow means its disk has a problem (6.1) */
#define CP_RECORD_PREFIX "user.qrux.revfs." /* v6.2's hash records: never copied, read or written */
#define CP_CACHE_XATTRS (1 << 20)
void cp_src_trouble(copier *e, const char *why);
void cp_dst_trouble(copier *e, const char *why);
bool cp_disk_error(int code);
bool cp_keep_xattr(const char *name);
int cp_sync_xattrs(const char *src, const char *dst, qerr *err);
bool cp_own_yellow(const char *src);
cp_dir_state *cp_dir_for(copier *e, const char *dst, const char *src);
void cp_pending_up(copier *e, cp_dir_state *d);
void cp_pending_down(copier *e, cp_dir_state *d);
void cp_walk_ended(copier *e);
void cp_tag_add(copier *e, const char *path);
void cp_tag_remove(copier *e, const char *path, bool keep);
void cp_start_hash(copier *e, cp_file *f);
void cp_feed(copier *e, cp_file *f, int64_t off, const void *b, int64_t n);
void cp_drop_held(copier *e, cp_file_hash *fh);
void cp_file_hash_free(cp_file_hash *fh);
int cp_verify_part(copier *e, cp_file *f, int df, qerr *err);
int cp_finish_attrs(copier *e, cp_file *f, int df, const cp_ranges *bad, qerr *err);
void cp_after_install(copier *e, cp_file *f, bool whole);
void cp_write_failed(copier *e, cp_file *f, const qerr *err);
plan_sort cp_walk_sort(copier *e);
const char *cp_profile_name(bool hdd);
void cp_set_profiles(copier *e);
void cp_cache_source_xattrs(copier *e, cp_file *f);
void cp_src_attrs_free(cp_src_attrs *a);
int cp_copy_xattrs(copier *e, cp_file *f, const char *dst, qerr *err);
bool cp_src_yellow(copier *e, cp_file *f);

/* rescue.c */
#define CP_SECTOR 4096
#define CP_SALVAGE_BUDGET 64
#define CP_FLUSH_EVERY (2 * NS_S) /* how often progress maps are written */
void cp_add_done(copier *e, cp_file *f, int64_t off, int64_t n);
void cp_add_bad(copier *e, cp_file *f, int64_t off, int64_t n);
/* cp_salvage bisects a chunk that failed every retry; canceled is polled
 * (stop may be NULL). Returns the bytes it wrote. */
int64_t cp_salvage(copier *e, cp_file *f, stoptok *stop, uint8_t *b, int64_t len, int64_t off);
void cp_prepare(copier *e, cp_file *f);
cp_ranges cp_load_marker(copier *e, cp_file *f);
int cp_save_progress(copier *e, cp_file *f, qerr *err);
void cp_flush_maps(copier *e, int64_t now);
int cp_zero_fill(int df, const char *name, const cp_ranges *bad, qerr *err);
int cp_copy_plain(const char *src, const char *dst, qerr *err);

/* --- the ordered writer (ordered.c) ---------------------------------------- */

#define CP_BATCH_BYTES (256LL << 20)
#define CP_BATCH_FILES 1000
/* A batch's parts stay open until it's installed (with --verify, two
 * batches), and the readers hold source files open, so copy mode splits the
 * open-files limit, less QC_FD_RESERVE: half for the readers, half for the
 * batches. cp_fd_split gives both halves for a limit. */
void cp_fd_split(int limit, bool ordered, bool verify, int *max_open, int *batch_files);
#define CP_BATCH_TIME (2 * NS_S)
#define CP_HEAD_DEPTH 4 /* reads in flight at once on the writer's next region */

/* cp_chunk_ref is buffered data: in RAM, or in the scratch store. */
typedef struct {
	uint8_t *b;
	cp_segment *seg;
	int64_t at;
	int64_t n;
} cp_chunk_ref;

/* cp_obuf is what the buffer holds of one file. */
struct cp_obuf {
	cp_map data;     /* offset -> cp_chunk_ref * */
	cp_ranges holes; /* nothing will come for these: unreadable or skipped */
	bool read_done;  /* the readers are done with it */
	int64_t cursor;  /* where the writer is in it */
};

enum { CP_META_TAG_ADD, CP_META_TAG_REMOVE };
typedef struct {
	int op;
	char *path;
	bool keep;
} cp_meta_op;
typedef VEC(cp_meta_op) cp_meta_ops;

typedef void (*cp_on_write_fn)(void *ctx, const char *show, int64_t off, int64_t n, bool walking);

struct cp_ordered {
	copier *e;
	pthread_mutex_t mu;
	pthread_cond_t cond;
	cp_filevec queue; /* S order; queue.v[qhead] is the file being written */
	size_t qhead;

	int64_t ram, held_ram, held; /* the RAM budget, and bytes held in RAM and in all */
	cp_scratch *scratch;
	bool no_more;  /* no more files will come */
	bool started;  /* the skeleton is done and writing has begun */
	bool finished; /* the writer has stopped: metadata is done at once */
	cp_meta_ops later; /* metadata for the batch's end */

	/* The writer thread's own. */
	cp_filevec batch;  /* data complete, waiting for the flush */
	cp_filevec verify; /* the previous batch, waiting to be read back (--verify) */
	cp_filevec open;   /* parts open, still being written */
	int64_t b_bytes;
	int b_files;
	int batch_files; /* the most files in a batch: CP_BATCH_FILES, or fewer to fit the open-files limit */
	int64_t b_start; /* mono_ns; 0: none */

	_Atomic int64_t batches, flush_time;
	/* Where files landed (5.8.2, 5.9.8): right after the file before, or
	 * not; and in more than one piece. last_end is the writer's own. */
	_Atomic int64_t adjacent, apart, split;
	int64_t last_end;
	atomic_bool waiting; /* waiting for the readers */
	_Atomic int64_t held_now, held_peak;
	_Atomic int64_t scratch_now;
	_Atomic int64_t scratch_total; /* bytes that went through scratch */

	cp_on_write_fn on_write; /* tests only */
	void *on_write_ctx;
};

cp_ordered *cp_ordered_new(copier *e, int64_t ram, cp_scratch *sc);
void cp_ordered_free(cp_ordered *w);
int64_t cp_ordered_capacity(cp_ordered *w);
void cp_ordered_enqueue(cp_ordered *w, cp_file *f);
int cp_ordered_put(cp_ordered *w, cp_file *f, int64_t off, const void *b, int64_t n, qerr *err);
void cp_ordered_hole(cp_ordered *w, cp_file *f, int64_t off, int64_t n);
void cp_ordered_reader_done(cp_ordered *w, cp_file *f);
void cp_ordered_close(cp_ordered *w);
dispatch_region *cp_ordered_ahead(void *ctx, int64_t chunk, int64_t inflight, bool *room);
void cp_ordered_meta_later(cp_ordered *w, int op, const char *path, bool keep);
void cp_ordered_run(cp_ordered *w, stoptok *stop, cp_event *skeleton);

/* --- the scratch store (scratch.c) ------------------------------------------ */

#define CP_SEGMENT_SIZE (256LL << 20)

struct cp_segment {
	int fd;
	char *name;
	int64_t size; /* bytes appended */
	int64_t live; /* bytes not yet taken back */
};

struct cp_scratch {
	char *dir;
	int64_t cap; /* bytes it may hold */

	pthread_mutex_t mu;
	cp_segment *cur;
	VEC(cp_segment *) segs; /* every segment not yet removed */
	int n;
	int64_t live;
};

cp_scratch *cp_scratch_new(const char *path, qerr *err);
void cp_scratch_free(cp_scratch *s);
int cp_scratch_put(cp_scratch *s, const void *b, int64_t n, cp_segment **seg, int64_t *at, qerr *err);
uint8_t *cp_scratch_take(cp_scratch *s, cp_segment *seg, int64_t at, int64_t n, qerr *err);
void cp_scratch_drop(cp_scratch *s, cp_segment *seg, int64_t n);
int64_t cp_scratch_used(cp_scratch *s);
void cp_scratch_close(cp_scratch *s);

/* --- a spinning source (sweep.c, spinner.c) --------------------------------- */

#define CP_SWEEP_CHUNK (1 << 20)   /* a piece (5.5.4: 1-4 MiB, open) */
#define CP_SWEEP_READERS 3         /* reads in flight on a spinning source, adjacent (5.5.5: 2-4) */
#define CP_SKIP_START (1 << 20)    /* skip-ahead's first jump */
#define CP_SKIP_MOST (1LL << 30)
#define CP_SWEEP_OPEN_MAX 256 /* files held open at once while sweeping */
#define CP_SETTLE_SLOTS 32    /* installs running beside the sweep */
/* The elevator's direction: one way, upward (5.5.2: "one way for now.
 * Flippable later."). */
#define CP_SWEEP_UP true

/* The phases of a run with a spinning source (5.7). */
#define CP_PHASE_SWEEP "sweep"
#define CP_PHASE_RETURN "gentle return"
#define CP_PHASE_GRIND "grind"

/* cp_elevator serves pieces in disk order, one way (5.5). */
typedef struct {
	pthread_mutex_t mu;
	pthread_cond_t cond;
	cp_pieces cur; /* this sweep's, sorted, from at */
	size_t at;
	cp_pieces next; /* behind the head: the next sweep's, sorted */
	int64_t head;   /* the key just past the last piece handed out */
	bool started;
	int64_t pending; /* bytes waiting */
	int sweeps;      /* sweeps begun */
	bool closed;     /* no more will join */
} cp_elevator;

void cp_elevator_init(cp_elevator *el);
void cp_elevator_destroy(cp_elevator *el);
void cp_elevator_add(cp_elevator *el, cp_piece *ps, size_t n);
bool cp_elevator_take(cp_elevator *el, stoptok *stop, cp_piece *out);
cp_pieces cp_elevator_skip(cp_elevator *el, int64_t n);
void cp_elevator_close(cp_elevator *el);
void cp_elevator_wake(cp_elevator *el);
int64_t cp_elevator_waiting(cp_elevator *el);
int cp_elevator_sweep_count(cp_elevator *el);

/* cp_sweep_slot is one read in flight, for the stall watch. */
typedef struct {
	pthread_mutex_t mu;
	int64_t start; /* mono_ns; 0 when not reading */
	int64_t epoch; /* skip-ahead's count when it was issued */
	bool fired;    /* it has already set off skip-ahead */
} cp_sweep_slot;

struct cp_sweeper {
	cp_elevator el;
	cp_sweep_slot slots[CP_SWEEP_READERS];
	_Atomic(const char *) phase;
	_Atomic int64_t skip_size;
	_Atomic int64_t epoch;    /* skip-ahead events so far */
	_Atomic int64_t inflight; /* bytes of reads in flight */

	_Atomic int64_t skipped_ranges, skipped_bytes;
	_Atomic int64_t returned, ground; /* bytes recovered by the gentle return, and by the grind */
	_Atomic int64_t units, units_in;
	pthread_mutex_t unit_mu;
	char *unit_now; /* the unit read last, for the display (unit_mu) */
	_Atomic(const char *) erc;

	chan *settle_slots;   /* installs running beside the sweep (a semaphore of CP_SETTLE_SLOTS) */
	chan *settle_work;    /* files for the settle threads */
	waitgroup settling;   /* and their count */
	pthread_t settlers[CP_SETTLE_SLOTS];

	pthread_mutex_t mu;
	cp_filevec deferred; /* files with skipped ranges, for the later phases */
	cp_filevec open;     /* files with descriptors open, least recently used first */
};

cp_sweeper *cp_sweeper_new(void);
void cp_sweeper_free(cp_sweeper *sw);
void cp_sweep_all(copier *e, stoptok *stop, pthread_t *writer, bool have_writer);
int64_t cp_locate(const extent *es, size_t n, int64_t off, int64_t *run);
typedef struct {
	cp_file **files;
	size_t n;
	int64_t bytes;
	char *name;  /* its folder, for the display */
	bool stream; /* one file bigger than the buffer: read by offset */
} cp_unit;
typedef VEC(cp_unit) cp_units;
cp_units cp_plan_units(cp_file **files, size_t n, int64_t capacity);
void cp_units_free(cp_units *u);
void cp_watch_stalls(copier *e, int64_t now);
int cp_ensure_open(copier *e, cp_file *f, bool part, qerr *err);
void cp_forget(copier *e, cp_file *f);
void cp_defer_file(copier *e, cp_file *f);
void cp_sweep_finish(copier *e, cp_file *f);
void cp_sweep_snapshot(copier *e, status_snapshot *s);

/* spinner.c: smartctl's runner, replaceable by tests (Go's smartctlRun
 * variable). It returns smartctl's stdout (the caller frees it; *n its
 * length; may be empty) and 0, or -1 when smartctl failed or exited non-zero
 * (with what it printed still returned), or -2 when smartctl isn't
 * installed. */
typedef int (*cp_smartctl_fn)(char *const *args, size_t nargs, char **out, size_t *n);
extern cp_smartctl_fn cp_smartctl_run;
void cp_prepare_spinner(copier *e);
bool cp_pending_sectors(const char *out, size_t n, int64_t *sectors);

/* --- per platform ------------------------------------------------------------ */

/* clone_*.c: dst becomes a copy of src: an APFS clone when the volume can,
 * a plain copy otherwise. */
int cp_clone_file(const char *src, const char *dst, qerr *err);
/* disk_*.c: reserve room for n more bytes of fd (0 or an errno), and one real
 * flush of everything written to its file system (0 or an errno). */
int cp_preallocate(int fd, int64_t n);
int cp_full_sync(int fd);
#if defined(__linux__)
/* syncfs_linux_*.c: syncfs's system call number (0: not looked up). */
extern const long cp_sys_syncfs;
#endif
/* fold_*.c: the volume holding path tells names apart by letter case. */
bool cp_case_sensitive(const char *path);

#endif
