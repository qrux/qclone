/* internal.h: the scan's shared, unexported pieces: the scan itself, its
 * ROOTs, disk groups and files, the chunk index, streams, and the functions
 * the files call across. See scan.h. */
#ifndef QCLONE_SCAN_INTERNAL_H
#define QCLONE_SCAN_INTERNAL_H

#include "scan/scan.h"

#include "devstat/devstat.h"
#include "dispatch/dispatch.h"
#include "errlog/errlog.h"
#include "extent/extent.h"
#include "hashrec/hashrec.h"
#include "rate/rate.h"

#include "blake3.h"

/* recordPrefix starts the names of v6.2's hash records, which the scan
 * counts by name and never reads or touches (5.14). */
#define SCAN_RECORD_PREFIX "user.qrux.revfs."

/* The hold's floor and ceiling, and what the budget must leave beside it
 * (5.7.3, 5.13.7). */
#define SCAN_HOLD_FLOOR (1LL << 30)
#define SCAN_HOLD_CEIL (4LL << 30)
#define SCAN_MIN_BESIDE (256LL << 20)

/* headDepth is how many reads ahead of its cursor a file's read is still
 * near: always eligible, so every open file can always move forward (copy
 * mode's ordered writer's constant, 5.7.3). */
#define SCAN_HEAD_DEPTH 4

/* A spinning source (5.7): reads of 1 MiB, three in flight, adjacent, in disk
 * order (the copy's sweepChunk and sweepReaders). */
#define SCAN_HDD_READ (1 << 20)
#define SCAN_HDD_READERS 3

/* frameOverhead is RevFS's per-chunk frame: a 12-byte nonce and a 16-byte
 * AES-256-GCM tag (RV_FRAME_OVERHEAD, 5.9.2). */
#define SCAN_FRAME_OVERHEAD 28

/* The size buckets (5.11.3). */
#define SCAN_BUCKETS 8
extern const char *const scan_bucket_names[SCAN_BUCKETS];
int scan_bucket_of(int64_t size);

/* A file's state. */
enum {
	ST_FOUND,      /* found by the walk, not read (yet) */
	ST_DONE,       /* read to the end, checked, and counted */
	ST_UNIQUE,     /* files-only: its size is unique, so it wasn't read */
	ST_UNREADABLE, /* couldn't be opened or read */
	ST_CHANGED,    /* changed while it was read */
	ST_FRESH,      /* SCAN_RECORD: its record is fresh under the key, so it wasn't read */
};

/* SCAN_RECORD: what a file's record was when the walk found it. */
enum {
	REC_NONE,       /* none */
	REC_FRESH,      /* fresh under the key: not read */
	REC_STALE,      /* the key's, and the file changed since (or it was hashed no later than it changed) */
	REC_OTHER_KEY,  /* made under another key */
	REC_DAMAGED,    /* the key's id, and its tag doesn't check */
	REC_MALFORMED,  /* not a record this qclone can read */
	REC_UNREADABLE, /* there, and couldn't be read */
};

/* Why the scan stopped early (Go's stopReason strings). */
enum { STOP_NONE, STOP_INTERRUPT, STOP_MEMORY };

/* --- fs.c ---------------------------------------------------------------- */

/* meta is what the scan keeps of an entry's stat. */
typedef struct {
	uint64_t dev, ino;
	uint32_t nlink;
	int64_t size;
	int64_t mtime, ctime; /* nanoseconds */
	uint32_t flags;
} scan_meta;

/* fs_<os>.c */
scan_meta scan_meta_of(const struct stat *st);
bool scan_dataless(scan_meta m);
int scan_statfs(const char *path, scan_volume *v, qerr *err);
int scan_no_materialize(void);
char *scan_remount_command(const char *quoted_mount); /* the caller's */

/* scan_not_supported: the file system has no extended attributes (ENOTSUP):
 * the entry has none, and that isn't an error (5.14.2). */
bool scan_not_supported(const qerr *e);

/* scan_why is an error's reason, without a path: for a system call's error
 * its errno's text, else the message (Go's why). */
const char *scan_why(const qerr *e, char buf[128]);

static inline bool scan_same_file(scan_meta a, scan_meta b) { return a.dev == b.dev && a.ino == b.ino; }

/* --- small tables (file.c) ------------------------------------------------- */

/* scan_kmap maps fixed 24-byte keys to pointers (Go's maps keyed by arrays):
 * open addressing, kept at most half full. Not safe for concurrent use. */
typedef struct {
	uint8_t (*keys)[24];
	void **vals; /* NULL: the slot is empty */
	size_t n, cap;
} scan_kmap;
void kmap_init(scan_kmap *m);
void *kmap_get(const scan_kmap *m, const uint8_t key[24]);
void kmap_put(scan_kmap *m, const uint8_t key[24], void *val); /* val not NULL */
void kmap_free(scan_kmap *m);
/* Iterate: for (size_t i = 0; i < m.cap; i++) if (m.vals[i]) ... */

/* --- types ------------------------------------------------------------------ */

typedef struct scan_root scan_root;
typedef struct scan_group scan_group;
typedef struct scan_file scan_file;
typedef struct scan_reading scan_reading;
typedef struct scan_stream scan_stream;
typedef struct scan_index scan_index;
typedef struct scan_content scan_content;

/* span is a byte range of a file. */
typedef struct {
	int64_t off, n;
} scan_span;
typedef VEC(scan_span) scan_spans;

/* scan_file is one regular file (an inode), as the scan keeps it, and a path
 * reference (5.13.5). Go's fileRec. */
struct scan_file {
	uint32_t id;  /* its number in the file table */
	uint64_t key; /* canonical key: root number in the top 16 bits, position in the root's walk below */
	scan_root *root;
	scan_group *group;
	scan_meta m;
	bool clone; /* its file system can clone (5.10.6) */

	int32_t open;      /* the path it's read by: its first in walk order */
	int32_t min;       /* its first path in byte order: the one its rows and waste go to */
	int32_t npaths;
	uint64_t hash_key; /* the SSD's order in: a hash of its path */

	_Atomic uint32_t state;
	uint8_t cid[16]; /* its content id (5.10.2), in memory only */
	bool record;     /* it carries a user.qrux.revfs.* attribute */
	uint8_t rec_old; /* SCAN_RECORD: REC_*, its record when the walk found it */

	_Atomic int64_t dup_bytes; /* its duplicate chunk bytes (5.11.6) */
	atomic_bool involved;      /* shares a chunk with something (5.10.7) */
	int64_t shared;            /* bytes whose blocks back an earlier file (5.10.10) */
	bool unknown;              /* its sharing couldn't be seen (5.10.12) */
	int64_t shared_dup;        /* of its duplicate chunk bytes, those whose blocks are shared */
	scan_spans runs;           /* its duplicate runs (cloning file systems only), under its run lock */

	extent_vec extents; /* a spinning source's: where it sits on the disk */
	dispatch_file *dp;  /* an SSD's: the dispatcher's view of it, while it's being read */

	/* The report's (report.c), set once the reads have stopped. */
	int64_t rep_waste, rep_chunk_waste;
	int32_t rep_original;        /* its number in its content (0: the original) */
	int32_t rep_first, rep_last; /* its paths, chained through report.next (-1: none) */
	bool rep_seen;               /* the dup log's: its first path is written */
	scan_content *rep_content;
};

/* root is one ROOT. */
struct scan_root {
	int n;     /* 1-based */
	char *arg; /* as typed */
	char *abs; /* made absolute, not symlink-resolved: the dup log's */
	scan_volume vol;
	uint64_t dev;
	const char *atime; /* "noatime", "read-only" or "ignored" */
	scan_group *group;
	_Atomic int64_t records; /* entries carrying a record under it */
	_Atomic int64_t rec_files, rec_dirs, rec_links;
	atomic_bool crossed; /* records were found under a mount it entered */
	bool fs_can_clone;
	const char *clone_check; /* "done", "skipped" or "not-run" */
};

typedef struct ssd_file ssd_file;

/* group is a disk and the ROOTs on it (5.6): read with its own profile,
 * readers and walk, and at the same time as the other groups. */
struct scan_group {
	scan *s;
	int n;
	char name[DEVSTAT_STR]; /* the disk's name, or "unknown" */
	bool hdd;
	const char *how; /* "disk" or "flag" */
	VEC(scan_root *) roots;
	devstat_source src;    /* its counters (nil when the disk isn't known); the watcher owns it */
	sim_drive drive;       /* tests only: a simulated disk (nil: none) */
	VEC(scan_file *) files; /* in walk order (a spinning source's, and files-only's) */
	dispatch *d;

	_Atomic int64_t files_read, bytes_read;
	_Atomic int64_t files_found, bytes_found;
	_Atomic int64_t stalls, deferred, fragmented;
	pthread_mutex_t problem_mu;
	char *problem; /* why the disk is in the problem state (NULL: it isn't) */
	rate_meter *meter;
	status_watcher *watch; /* its counters, for the display */
	atomic_bool walked;        /* its walk has stopped */
	atomic_bool walk_complete; /* its walk got to the end */
	atomic_bool sweeping;      /* a spinning disk's reads have begun: its totals are known */
	int open_cap;              /* N, the open-files cap (an SSD's) */
	_Atomic int64_t pending;   /* files pushed to the dispatcher and not yet done with */
	char cap_why[128];

	/* ssd.c's: the dispatcher's thread, and the files pushed to it and not
	 * yet freed (a file pushed but never started is freed at the end). */
	pthread_t d_thread;
	bool d_started, d_joined;
	bool d_running; /* under live_mu; d_done is signalled when it turns false */
	pthread_cond_t d_done;
	pthread_mutex_t live_mu;
	ssd_file *live;

	/* healthy.c's: v8's healthy-drive reader, until trouble moves the group
	 * to the dispatcher (under h_mu). */
	pthread_mutex_t h_mu;
	struct ssdread *rd;
	struct tuner *h_tuner;   /* the flying reads' tuner: R */
	bool fallback;           /* the drive showed trouble: the dispatcher reads, front to back */
	bool rd_stopped;
	int last_short;          /* ssr_short of the last control interval */
	int64_t busy_ns, busy_at; /* the workers' busy time at the last display frame */
};

void scan_group_trouble(scan_group *g, const char *why);
char *scan_group_problem(scan_group *g); /* "" when none; the caller's */

/* dirRec is one folder: its parent and its name (the ROOT's absolute path
 * for a top folder). */
typedef struct {
	int32_t parent;
	char *name;
} scan_dir_rec;

/* pathRec is one name of a regular file. */
typedef struct {
	scan_file *file;
	int32_t ext;  /* its extension's row */
	int32_t dir;  /* with --duplog (and a file's first path always): its folder */
	char *name;   /* NULL when not kept */
} scan_path_rec;

/* fileTable numbers the files, for the index's owners: an id is the order a
 * file was found in, and looking one up takes no lock. */
#define SCAN_FT_BLOCK (1 << 16)
typedef struct {
	pthread_mutex_t mu;
	_Atomic uint32_t n;
	_Atomic(_Atomic(scan_file *) *) blocks[1 << 16];
} scan_file_table;

uint32_t ft_add(scan_file_table *t, scan_file *f);
scan_file *ft_get(scan_file_table *t, uint32_t id);
size_t ft_len(scan_file_table *t);

/* counters are the scan's running totals. */
typedef struct {
	_Atomic int64_t dirs, links, others, fifos, sockets, devices;
	_Atomic int64_t mounts_not_entered, mounts_no_atime;
	_Atomic int64_t regular_paths, inodes;
	_Atomic int64_t bytes_found;
	_Atomic int64_t dataless;
	_Atomic int64_t files_read, bytes_read;
	_Atomic int64_t bytes_skipped; /* files-only: unique sizes, not read */
	_Atomic int64_t unreadable, changed;
	_Atomic int64_t record_files, record_dirs, record_links;
	_Atomic int64_t chunks, chunk_bytes;
	_Atomic int64_t applied; /* files whose content is known */
	/* SCAN_RECORD's: records written (new, and replacing an old one), files
	 * skipped for a fresh record, and files read that got none (a
	 * modification time in the future, or the write failed). */
	_Atomic int64_t rec_new, rec_replaced, rec_fresh, rec_future, rec_write_failed;
	_Atomic int64_t xattr_notes;
} scan_counters;

/* output is a file the user named. */
typedef struct {
	char *path;
	int fd; /* -1 once closed */
} scan_output;

/* --- index.c -------------------------------------------------------------------- */

/* entry is one distinct chunk: the first 16 bytes of its BLAKE3 name, its
 * length, its owner (the file with the smallest canonical key that holds it)
 * and where in the owner its original occurrence is (5.13.1). 32 bytes, and
 * no pointers. */
typedef struct {
	uint8_t name[16];
	uint32_t n;     /* 0: the slot is empty (a chunk is never empty) */
	uint32_t owner; /* a file id (the file table) */
	int64_t off;
} scan_entry;

#define SCAN_ENTRY_SIZE 32

typedef struct {
	pthread_mutex_t mu;
	scan_entry *slots;
	size_t cap, used;
} scan_shard;

/* index is the chunk index: 256 shards by the name's first byte, each its
 * own open-addressing table kept at most 75% full, each with its own lock,
 * so concurrent disk groups don't serialize on it (5.6.3). */
struct scan_index {
	scan_shard shards[256];
	_Atomic int64_t bytes;    /* memory held by the tables */
	_Atomic int64_t distinct; /* entries, for the display */
};

/* What apply did with one chunk occurrence. */
enum {
	APPLY_NEW,  /* a new chunk: this file owns it */
	APPLY_TOOK, /* this file now owns it; the old owner's occurrence is a duplicate */
	APPLY_DUP,  /* this occurrence is a duplicate (of an owner with a smaller key, or of the file itself) */
};

scan_index *index_new(void);
void index_free(scan_index *x);
int index_apply(scan_index *x, scan *s, const uint8_t name[16], uint32_t n, uint32_t id, uint64_t key, int64_t off,
                uint32_t *old_owner, int64_t *old_off);
void index_add(scan_index *x, const uint8_t name[16], uint32_t n);
void index_each(scan_index *x, void (*fn)(const scan_entry *e, void *arg), void *arg);

/* --- stream.c ------------------------------------------------------------------- */

/* chunk is one chunk of a file, as its chunker cut it. */
typedef struct {
	int64_t off;
	uint32_t n;
	int how;          /* QAC_CUT_TEST, QAC_CUT_MAX or QAC_CUT_END */
	uint8_t name[32]; /* unkeyed BLAKE3 of its bytes, in memory only (5.8.4) */
} scan_chunk;
typedef VEC(scan_chunk) scan_chunks;

/* cutter is one chunker over a file's bytes: the scan has one (5.8), the
 * mask study one per candidate (5.21.4). v8: each names its current chunk
 * inline, feeding its hasher the same bytes the chunker scans as they
 * arrive, so the stream never keeps a chunk's bytes. */
typedef struct {
	qac_chunker c;
	blake3_hasher h;
	int64_t start; /* where the current chunk starts */
	int64_t len;   /* its bytes so far */
	scan_chunks chunks;
} scan_cutter;

typedef struct scan_held scan_held;

/* stream follows one file's bytes, in file order, through its cutters (or,
 * in files-only mode, one whole-file hash). Bytes that arrive ahead of the
 * cursor are copied and wait in held (the SSD hold, 5.7.3); bytes at the
 * cursor are fed at once, so the reader's buffer is free when deliver
 * returns. */
struct scan_stream {
	scan *s;
	scan_file *f;
	pthread_mutex_t mu;
	int64_t cursor;
	_Atomic int64_t at; /* cursor, for readers that mustn't wait for mu (the hold's eligibility) */
	scan_held *held;    /* sorted by offset */
	scan_cutter *cuts;
	int ncuts;
	blake3_hasher *whole;
	hashrec_stream *rec; /* SCAN_RECORD: the content tag */
	int64_t hashed_at;   /* SCAN_RECORD: wall_ns() when the read began (call 6) */
	bool dead; /* dropped: unreadable, changed, deferred or stopped */
};

scan_stream *stream_new(scan *s, scan_file *f);
void stream_free(scan_stream *st);
int64_t stream_cursor(scan_stream *st);
int64_t stream_deliver(scan_stream *st, int64_t off, const uint8_t *b, size_t n);
void stream_drop(scan_stream *st);
bool stream_end(scan_stream *st);
void scan_content_id(int64_t size, const scan_chunks *chunks, uint8_t out[16]);
extern uint8_t scan_empty_id[16];
void scan_complete(scan *s, scan_stream *st);
void scan_applied(scan *s);
uint64_t scan_key_of(scan *s, uint32_t id);
void scan_merge_runs(scan_spans *rs); /* in place */

/* --- the scan ---------------------------------------------------------------------- */

/* studyCount is one candidate's numbers (5.21.5). */
typedef struct {
	pthread_mutex_t mu;
	int64_t chunks, bytes;
	double sum, sum_sq; /* over chunks cut by the test or at MAX, for the deviation */
	int64_t cut_n;
	int64_t lengths[6]; /* tail, 16K-32K, 32K-64K, 64K-128K, 128K-256K, 256K */
} scan_study_count;

/* studyWhole is the data set's whole-file distinct bytes: each distinct
 * content once, by the scan's own candidate's content id. */
typedef struct {
	pthread_mutex_t mu;
	scan_kmap seen;
	int64_t distinct;
	int64_t files;
	int64_t bytes;
	int64_t sizes[SCAN_BUCKETS];
} scan_study_whole;

/* One mask-study candidate (v8: Chk-PHTE parameters). */
typedef struct {
	const char *name;
	qac_params p;
} scan_candidate;
extern const scan_candidate *scan_candidates(void); /* SCAN_CANDIDATES of them */

struct scan {
	scan_options opt; /* its strings and arrays are the scan's own copies */
	scan_fs fsys;
	const char *verb; /* "scan" or "study" */

	VEC(scan_root *) roots;
	VEC(scan_group *) groups;
	int64_t budget; /* B */
	int64_t hold;   /* H, the SSD hold */
	char *err_path;

	scan_output *duplog, *stats; /* the named outputs, created at start */

	scan_file_table *ft; /* every file (inode) found, by id */
	pthread_mutex_t files_mu;
	scan_kmap by_inode; /* files with more than one link, for their other paths */
	VEC(scan_dir_rec) dirs;
	VEC(scan_path_rec) paths;
	scan_kmap exts;
	strvec ext_names;
	pthread_mutex_t paths_mu;

	scan_index *idx;                          /* the chunk index (full) */
	scan_index *study_idx[SCAN_CANDIDATES];   /* one per candidate (study) */
	scan_study_count study[SCAN_CANDIDATES]; /* the mask study's counts */
	bool studying;

	scan_counters c;

	atomic_bool walk_done;
	atomic_int stop_reason;
	_Atomic int64_t mem_peak;
	_Atomic int64_t hold_peak;
	_Atomic int64_t held; /* bytes in the hold now */

	errlog *errs;

	pthread_rwlock_t apply_mu; /* applying a file's chunks (read) against freezing the counts (write) */
	bool frozen;               /* the counts are being written: nothing more is applied */

	stoptok stop;                /* stops the reading (Go's context) */
	_Atomic int64_t names_bytes; /* bytes of folder and file names kept */
	_Atomic int64_t runs_added;  /* duplicate runs kept, for the memory budget */
	_Atomic int64_t set_bytes;   /* the clone check's set S now */
	int64_t started;             /* mono_ns */
	int64_t read_end;            /* mono_ns */
	scan_study_whole *whole;
	atomic_bool abandoned; /* a second Ctrl-C: reads in flight are no longer waited for */
	atomic_bool hooked;    /* the test hook has run */
	pthread_mutex_t run_locks[256]; /* guard files' duplicate runs, striped by file */

	/* SCAN_RECORD: what's derived from the file key (NULL until
	 * scan_record_key). */
	hashrec_keys *rk;

	/* The chunker (v8): one key for the run, shared by every thread. */
	qac_key *key;
	qac_hash hash;
	qac_params params;

	/* The display's (snapshot.c). */
	rate_meter *meter; /* bytes read, all disks */
	status_peak peak;
	pthread_mutex_t active_mu;
	VEC(scan_reading *) active; /* files being read now */
	atomic_bool finished;       /* the reading is over */
	pthread_mutex_t term_mu;
};

static inline int scan_stopped(scan *s) { return atomic_load(&s->stop_reason); }
static inline bool scan_ctx_done(scan *s) { return stop_done(&s->stop); }
static inline const scan_hooks *scan_hooks_of(scan *s) { return s->opt.hooks; }

/* start.c */
int64_t scan_hold_for(int64_t budget);
void scan_bounds_header(scan *s, int ssds);
int scan_create_output(scan *s, const char *path, qerr *err);
void scan_close_outputs(scan *s);
void scan_close_disks(scan *s);
int scan_inside(scan *s, const char *dir);

/* run.c */
void scan_check_memory(scan *s);
int64_t scan_mem_now(scan *s);
int scan_code(scan *s);
void scan_ready(scan *s);
bool scan_all_walked(scan *s);
bool scan_found(scan *s, scan_file *f, bool hdd);
const char *scan_stop_word(int reason); /* "", "interrupt", "memory" */

/* walk.c */
typedef void (*scan_found_fn)(scan *s, scan_file *f, void *arg);
typedef void (*scan_done_fn)(scan *s, scan_group *g, scan_root *r, void *arg);
void scan_walk_group(scan *s, scan_group *g, scan_found_fn found, scan_done_fn done, void *arg);
char *scan_path_of(scan *s, int32_t i); /* the caller's */
char *scan_dir_path(scan *s, int32_t dir, const char *name);
void scan_look_extents(scan *s, scan_file *f, const char *path);
const char *scan_ext_of(const char *name, char out[16]);

/* file.c */
void scan_file_add_run(scan *s, scan_file *f, int64_t off, int64_t n);

/* hdd.c: reading is one file being read: its descriptor, its stream, and
 * its reads in flight. */
struct scan_reading {
	scan_file *f;
	scan_stream *st;
	pthread_mutex_t mu;
	int fd; /* -1 until opened */
	bool open_failed;
	bool open_changed; /* the open found another file */
	qerr open_err;
	int inflight;
	int64_t issued; /* bytes handed out */
	atomic_bool failed;
	atomic_bool deferred;
	atomic_bool short_read; /* a read came up short: the file changed */
	bool closed;            /* settled (under mu): no more reads of it */
	int64_t started;        /* the display's: when its first read went out (mono_ns) */
	rate_meter *meter;      /* its bytes read, for the display */
	_Atomic int64_t read;
	size_t active_ix; /* its place in scan.active */
};

void reading_init(scan_reading *r, scan *s, scan_file *f);
void reading_destroy(scan_reading *r); /* closes fd, frees stream and meter */
int scan_open_read(scan *s, scan_file *f, qerr *err, bool *changed);
ssize_t scan_read_at(scan *s, scan_file *f, int fd, void *b, size_t n, int64_t off, qerr *err);
bool scan_after_read(int fd, scan_file *f);
void scan_finish_read(scan *s, scan_reading *r);
void scan_unreadable(scan *s, scan_file *f, const qerr *err);
void scan_open_failed(scan *s, scan_file *f, const qerr *err, bool changed);
void scan_disk_order(scan_file **files, size_t n);
void scan_read_hdd(scan *s, scan_group *g, scan_file **files, size_t n);

/* ssd.c: the dispatcher's reader. Every SSD group goes through these four:
 * start before its walk, push each found file, idle after each ROOT's walk
 * (wait until everything pushed is done with), finish after its last (no
 * more files; wait for the reader). Another reader replaces them. */
void scan_new_dispatcher(scan *s, scan_group *g);
/* An SSD group's reading (healthy.c): the healthy reader, or after trouble
 * the dispatcher. */
void ssd_start(scan *s, scan_group *g);
void ssd_push(scan *s, scan_file *f);
void ssd_idle(scan *s, scan_group *g);
void ssd_finish(scan *s, scan_group *g);
void healthy_init(scan *s, scan_group *g);
void healthy_tick(scan *s, scan_group *g, int64_t now, bool near_end);
void healthy_free(scan_group *g);
bool healthy_view(scan *s, scan_group *g, int64_t now, status_v8 *v, status_active_vec *files);
int scan_workers(scan *s);
char *scan_show(scan *s, scan_file *f); /* a file's name for the display (snapshot.c) */
/* The dispatcher's reading (ssd.c), the degraded fallback. */
void dsp_start(scan *s, scan_group *g);
void dsp_push(scan *s, scan_file *f);
void dsp_finish(scan *s, scan_group *g);
void ssd_free_group(scan_group *g); /* at scan_free */
void scan_add_held(scan *s, int64_t n);

/* snapshot.c */
void scan_counted(scan *s, scan_group *g, scan_reading *r, int64_t n);
void scan_active_add(scan *s, scan_reading *r);
void scan_active_del(scan *s, scan_reading *r);

/* display.c */
void scan_say(scan *s, const char *fmt, ...) QC_PRINTF(2, 3);
void scan_poll_disks(scan *s, int64_t now);
int scan_num_cpu(void);
bool scan_cpu_bound_now(scan *s);
const char *scan_fs_name(const char *t);
int64_t scan_index_bytes(scan *s);

/* report.c */
typedef struct {
	char *name; /* the report's own */
	int64_t files, bytes, wasted_files;
	int64_t wasted_chunks;
} scan_row;
typedef VEC(scan_row) scan_rows;

/* content is one distinct file content: its files (inodes) in canonical-key
 * order, file 0 the original (5.11.5). */
struct scan_content {
	int64_t size;
	VEC(scan_file *) files;
	int64_t paths;  /* copies: every name counts */
	int64_t wasted; /* by whole copies */
	char *first;
};

/* totals are the footer's totals (5.15.5). */
typedef struct {
	int64_t paths, inodes, contents, groups, extra_copies, bytes, wasted_files;
	int64_t link_paths, clones, edited_clones, clone_bytes, clone_unknown;
	int64_t clone_bytes_whole, clone_bytes_edited;
	int64_t records_files, records_dirs, records_links, empty_paths;
	int64_t not_read_dataless, unreadable, changed, errors, bytes_read;
	int64_t bytes_skipped, not_reached, not_reached_bytes;
} scan_totals;

/* chunkTotals are the footer's chunk figures (5.9). */
typedef struct {
	int64_t chunks, distinct, bytes, distinct_bytes, wasted_chunks, shared_dup_bytes;
	int64_t revfs_objects, revfs_object_bytes, revfs_on_disk_4k;
} scan_chunk_totals;

/* report is everything the summary and the dup log's footer say, computed
 * once, after the reads have stopped. */
typedef struct {
	bool complete;
	int stopped_by;
	bool walked;
	VEC(scan_content *) contents;
	scan_rows ext, size;
	scan_totals totals;
	scan_chunk_totals chunks;
	bool has_chunks;            /* false in files-only */
	VEC(scan_content *) top;    /* the ten that waste the most, by whole copies */
	int64_t clone_unk_b;        /* bytes the unknown-clone files count as wasted */
	bool paths_kept;            /* with --duplog: each file's paths chained through next */
	int32_t *next;              /* path i's file's next path (-1: none) */
} scan_report;

scan_report *scan_build_report(scan *s);
void scan_report_free(scan_report *rep);

/* clone.c */
void scan_clone_check(scan *s, scan_content **all, size_t n);

/* duplog.c */
int scan_write_dup_log(scan *s, scan_report *rep, qerr *err);

/* display.c */
void scan_summary(scan *s, scan_report *rep);

/* study.c */
void scan_init_study(scan *s);
void scan_free_study(scan *s);
void scan_study_file(scan *s, scan_file *f, scan_stream *st);
void scan_study_empty(scan *s);
strvec scan_study_block(scan *s, int64_t seconds);

/* finish.c */
int scan_finish(scan *s);

/* record.c: SCAN_RECORD's own (spec qclone-9.1 W2). */
/* scan_os_get_xattr is the real scan_fs.get_xattr. */
uint8_t *scan_os_get_xattr(void *ctx, const char *path, const char *name, size_t *n, qerr *err);
/* scan_record_look reads f's record at path, during the walk, and sets
 * f->rec_old; it's true when the record is fresh (the file isn't read). */
bool scan_record_look(scan *s, scan_file *f, const char *path);
/* scan_record_write writes the record of a file read whole that passed the
 * after-read check, through r's descriptor. */
void scan_record_write(scan *s, scan_reading *r);
/* scan_record_empty records an empty file (it isn't read). */
void scan_record_empty(scan *s, scan_file *f);
/* scan_record_kept notes, for a file that gets no record, that the one it
 * had is left as it was. */
void scan_record_kept(scan *s, scan_file *f);
/* scan_record_volumes refuses a ROOT on a volume mounted read-only (18). */
exit_refusal *scan_record_volumes(scan *s);
/* scan_record_summary is the summary on the terminal. */
void scan_record_summary(scan *s);

#endif
