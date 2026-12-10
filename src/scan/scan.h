/* scan.h: qclone --scan and --mask-study (spec qclone-v7.3 section 5, as
 * qclone v8 amends it): a strictly read-only pass over one or more trees
 * that reports how much of their data is duplicated, by whole files and by
 * the chunks RevFS would store, and, with --duplog, writes one log of every
 * content and every path where it appeared.
 *
 * Nothing in a scanned tree changes: files and folders are opened for
 * reading only, through the FS seam (scan_fs); no attribute's value is read,
 * and none is written; no part, marker, probe or temporary file is made
 * anywhere; no drive setting is touched. The only files a scan creates are
 * the dup log, the mask study's numbers and the error file, all outside
 * every scanned tree, all through one function (create_output, start.c).
 * Its own output goes to the terminal only.
 *
 * Chunking is Chk-PHTE through qachunk (qclone v8 Behavior 8): each scan
 * makes a fresh random 32-byte key, never written anywhere, shared by all
 * its threads; chunk names are unkeyed BLAKE3-256, named inline as the bytes
 * pass (no hash pool).
 *
 * How it differs from Go: Prepare returns NULL and an exit_refusal instead of
 * an error; Options.Term (an io.Writer) is a write callback; the FS seam is a
 * struct of function pointers plus ctx; Options.Sim (a map from ROOT index to
 * drive) is an array indexed by ROOT; Run takes no context (scan_stop stops
 * it) and returns the exit status; the hooks get the scan as an argument
 * (Go's tests reached it through a variable). Times: Options.started is
 * wall_ns(). */
#ifndef QCLONE_SCAN_H
#define QCLONE_SCAN_H

#include "base/base.h"
#include "exit/exit.h"
#include "sim/sim.h"
#include "status/status.h"
#include "tuner/tuner.h"

#include <fcntl.h>
#include <sys/stat.h>

#include "qachunk.h"

/* What the pass measures. */
typedef enum {
	SCAN_FULL,       /* chunks and whole files (--scan) */
	SCAN_FILES_ONLY, /* whole files only (--scan --files-only) */
	SCAN_STUDY,      /* the mask study (--mask-study) */
	SCAN_RECORD,     /* hash records (--record-hashes, qclone 9.1 W2): see below */
} scan_mode;

/* SCAN_RECORD (spec qclone-9.1 W2, D10, D11) reads every regular file as
 * the scan does, through the same readers for each kind of disk, and writes
 * each one's hash record (hashrec.h) to the file it read, through the
 * descriptor it read it by. It's the one scan mode that writes to the trees
 * it's given, and it writes nothing but those records: no data, mode,
 * owner, ACL, flags, times (writing an attribute moves the change time,
 * which no call can keep), other attribute or Finder tag; it creates,
 * renames and removes nothing. A file whose record is fresh under the key
 * isn't read. A file that couldn't be read, changed while it was read, or
 * has a modification time later than its hash time gets no record; one it
 * had is left as it was, and the error file says so. ROOTs on a volume
 * mounted read-only are refused (exit 18), and there's no noatime rule
 * (Q's call 8). It needs the file key: scan_record_key, before scan_run. */

/* The open flags (5.2.6). O_NONBLOCK: a FIFO swapped in after the walk can't
 * hang the scan. No O_NOATIME on Linux: access times are kept by the mount
 * option alone (5.3.2). */
#define SCAN_READ_FLAGS (O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
#define SCAN_DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)

/* The size of scan_volume.mount_point, NUL included. */
#define SCAN_MOUNT_MAX 1024

/* What statfs says about a file system. No pointers: copy it by value. */
typedef struct {
	char type[16];                    /* plan_fstype's name: apfs, hfs, btrfs, ... ("" not known) */
	bool no_atime;                    /* mounted noatime (MNT_NOATIME, ST_NOATIME) */
	bool read_only;                   /* mounted read-only (MNT_RDONLY, ST_RDONLY) */
	char mount_point[SCAN_MOUNT_MAX]; /* where it's mounted (5.3.4) */
	bool can_clone;                   /* files can share blocks: APFS; Btrfs or XFS on Linux (5.10.6) */
} scan_volume;

/* scan_fs is every call the scan makes to the file systems it reads (spec
 * qclone-v7.3 5.2.6): it opens, stats, lists and reads through one of these,
 * so a test can wrap it with a recorder (10.5) and fake mount flags and file
 * system types (10.6). There is no call here that writes. Each function gets
 * ctx back first; any thread may call any of them, concurrently.
 *
 *   lstat, stat  lstat(2) and stat(2): 0 with *st filled, or -1 with err
 *               ("lstat <path>: <reason>"). stat follows a symlink: only for
 *               a ROOT, which may be a link to the folder the user meant.
 *   open_dir    opens path with SCAN_DIR_FLAGS; the descriptor, or -1.
 *   open_file   opens a regular file to read with flags, which are always
 *               SCAN_READ_FLAGS (they're passed so a recorder can check
 *               them); the real one refuses any other flags. The
 *               descriptor, or -1.
 *   list_xattr  an entry's attribute names (never a value), on a symlink the
 *               link's own; 0, or -1 (xattrnames_not_supported(err) where
 *               the file system has none).
 *   get_xattr   a regular file's hash record (SCAN_RECORD only; NULL: the
 *               real one): the value (the caller's) and its length, or NULL
 *               with err (xattr_is_missing(err) when there's none). It never
 *               follows a symlink.
 *   statfs      describes the volume holding path; 0 or -1. */
typedef struct scan_fs {
	void *ctx;
	int (*lstat)(void *ctx, const char *path, struct stat *st, qerr *err);
	int (*stat)(void *ctx, const char *path, struct stat *st, qerr *err);
	int (*open_dir)(void *ctx, const char *path, qerr *err);
	int (*open_file)(void *ctx, const char *path, int flags, qerr *err);
	int (*list_xattr)(void *ctx, const char *path, strvec *out, qerr *err);
	uint8_t *(*get_xattr)(void *ctx, const char *path, const char *name, size_t *n, qerr *err);
	int (*statfs)(void *ctx, const char *path, scan_volume *out, qerr *err);
} scan_fs;

/* The real file systems (Go's OS{}); ctx is unused. */
scan_fs scan_os(void);

typedef struct scan scan;

/* scan_hooks let tests reach inside a scan (10.1, 10.11, 10.13). Every
 * callback gets ctx back. */
typedef struct {
	/* after_files, when > 0, calls pause once that many files are done (a
	 * test sends a signal there, or stops the scan). */
	int after_files;
	void (*pause)(scan *s, void *ctx);
	/* shuffle delays each file's completion a little at random, so files
	 * finish in another order (5.11.9). */
	bool shuffle;
	/* delay is called before each read of a disk group's files. */
	void (*delay)(int group, void *ctx);
	/* panic stops the scan with an internal error in the middle (qc_fatal:
	 * the command's crash handler then writes its backtrace). */
	bool panic;
	/* tick is called by the control loop every 20 ms. */
	void (*tick)(scan *s, void *ctx);
	/* hold, when > 0, is the SSD hold's size, under the 1 GiB floor, so a
	 * test can fill it without gigabytes of data. */
	int64_t hold;
	/* region_size, when > 0, is the dispatcher's region (32 MiB otherwise). */
	int64_t region_size;
	/* no_map makes the clone check find path's extents unreadable. */
	bool (*no_map)(const char *path, void *ctx);
	/* key, when not NULL, is the chunker's key instead of a fresh random one
	 * (QAC_KEY_BYTES), so a test can cut the same chunks itself. v8: new. */
	const uint8_t *key;
	/* stall_ns, when > 0, is the healthy reader's stall time (5 s otherwise). */
	int64_t stall_ns;
	void *ctx;
} scan_hooks;

/* scan_options configure a scan. Start from a zeroed one. The scan copies
 * every string and array it keeps; hooks and fs are borrowed and must outlive
 * the scan. */
typedef struct {
	char *const *roots; /* the ROOTs as typed: roots[0..nroots) */
	size_t nroots;
	scan_mode mode;
	const char *duplog;     /* --duplog (NULL or "": none) */
	const char *mask_stats; /* --create-mask-stats (alias --create-fastcdc-mask-stats) (NULL or "": none) */
	const char *errors;     /* --errors (NULL or "": <timestamp>-qclone-errors.txt here) */
	char *const *args;      /* the command's arguments, for the error file's header */
	size_t nargs;
	int64_t started;     /* wall_ns() */
	const char *version; /* "qclone 0.3.0" */

	bool cross_mounts, ignore_noatime, cached;
	const char *medium_src; /* "ssd" or "hdd" overrides what a disk says (NULL or "": not set) */

	/* Reading an SSD, as copy mode does (5.7). */
	int readers, slow_lane, queue;
	bool slow_fixed, no_lanes, fixed;
	tuner_config tuner;
	int chunk;
	int64_t buffer; /* the memory budget (0: half of available memory) */

	/* The chunker's universal hash (v8: QAC_GOLDILOCKS by default; 0 means
	 * QCLONE_CHUNKER=toeplitz in the environment picks QAC_TOEPLITZ, for
	 * measurements, and anything else QAC_GOLDILOCKS). */
	qac_hash chunker_hash;
	int workers; /* chunking threads on an SSD; 0: the performance cores (v8 Behavior 4) */

	/* The terminal: each piece of text the scan shows goes to term (NULL:
	 * none: nothing is shown). Called from one thread at a time. */
	void (*term)(void *ctx, const char *s, size_t n);
	void *term_ctx;
	/* before_summary is called once reading is over, before anything is
	 * written or the summary shown: the caller takes its display down. */
	void (*before_summary)(void *ctx);
	void *before_summary_ctx;

	const scan_fs *fs; /* NULL: the real file systems */
	/* Tests only: ROOT index -> a simulated disk under it (sim[i] for ROOT
	 * i+1; a nil drive or i >= nsim: none). Borrowed. */
	const sim_drive *sim;
	size_t nsim;
	const scan_hooks *hooks; /* tests only */
} scan_options;

/* scan_prepare checks everything a scan needs before it reads anything, and
 * creates its named outputs. A refusal has changed nothing and created
 * nothing (5.1.8, 5.20): NULL, with *refusal set (the caller's,
 * exit_refusal_free). */
scan *scan_prepare(const scan_options *o, exit_refusal **refusal);

/* scan_record_key hands a SCAN_RECORD scan the file key (key.h): the
 * values the records need are derived from it, and the caller wipes its
 * copy. Call it once, after scan_prepare and before scan_run. */
void scan_record_key(scan *s, const uint8_t key[32]);

/* scan_run reads every ROOT, counts, writes the dup log (or the mask-stats
 * file), and shows the summary on the terminal; it returns the exit status
 * (5.20). A Ctrl-C (scan_stop) or the memory budget ends it early, with
 * everything written marked partial. Call it once. */
int scan_run(scan *s);

/* scan_stop stops the scan cleanly (5.18.5-6): nothing more is read, reads in
 * flight finish, and what was counted is written, marked partial. reason is
 * "interrupt" or "memory"; the first reason given stays. Any thread. */
void scan_stop(scan *s, const char *reason);

/* scan_abandon is a second Ctrl-C: reads still in flight aren't waited for. */
void scan_abandon(scan *s);

/* scan_snapshot fills *out (zeroed by the caller, freed with
 * status_snapshot_free) with the scan as copy mode's full-screen display
 * draws it: totals, the rate, the files being read, the dispatcher's lanes
 * and tuners (an SSD's), the disks, and the scan's own figures. Any thread. */
void scan_snapshot(scan *s, status_snapshot *out);

/* scan_log_panic puts a crash's text in the error file, which is kept. */
void scan_log_panic(scan *s, const char *msg);

/* scan_error_file creates the error file now and returns its descriptor
 * (borrowed: the scan closes it), for the crash output, when the user named
 * one; -1 with err if it can't. */
int scan_error_file(scan *s, qerr *err);

/* scan_free lets everything go, after scan_run (or instead of it), joining
 * any reader a second Ctrl-C stopped waiting for. NULL-safe. */
void scan_free(scan *s);

/* The mask study's candidates (5.21.4, v8): six Chk-PHTE configurations,
 * the scan's own first. */
#define SCAN_CANDIDATES 6

/* scan_winner applies the rule that picks the masks (5.21.8) to object bytes
 * per data set (objects[d * ncand + c], candidates in their fixed order, the
 * default first) and each data set's bytes: the candidate with the smallest
 * mean of its object bytes over the default's, ties to the earlier one; the
 * default changes only if that one is no worse than the default on every
 * data set and saves at least 0.1% of all the bytes in all. It returns the
 * winner's index (0: the default stays). Go's Winner. */
int scan_winner(const int64_t *objects, size_t ndata, size_t ncand, const int64_t *bytes);

#endif
