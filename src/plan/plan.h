/* plan.h: qclone's arguments turned into copy roots, and the walks over them.
 *
 * Sources follow the rsync/cp convention:
 *
 *	qclone /path/to/source  /dst   ->  /dst/source/...   (the directory itself)
 *	qclone /path/to/source/ /dst   ->  /dst/...          (its contents)
 *
 * A trailing "/." or a source of "." also means contents. A file source lands
 * in the destination under its own name. A symlink source without a trailing
 * slash is copied as a link; with one, it is followed.
 *
 * Ownership, for the whole module: every char * inside a plan, a plan_root or
 * a plan_error is owned by that struct and freed by its _free. What a walk
 * hands its visit callback (a plan_entry, a path, a struct stat, a qerr) is
 * borrowed: valid during that one call only; copy what you keep. */
#ifndef QCLONE_PLAN_H
#define QCLONE_PLAN_H

#include "base/base.h"

#include <sys/stat.h>

/* --- the plan ------------------------------------------------------------ */

/* What a root is. */
typedef enum {
	PLAN_DIR,
	PLAN_FILE,
	PLAN_SYMLINK,
} plan_kind;

/* One source argument, resolved. */
typedef struct {
	char *arg;     /* as typed */
	char *src;     /* cleaned */
	char *dst;     /* the path in the destination that stands for src */
	bool contents; /* trailing slash: dst is the destination itself */
	plan_kind kind;
	char *label; /* prefix for display paths: the source's name, or "" (never NULL) for contents */
} plan_root;

/* The whole job. roots.v[0..roots.n) in argument order. */
typedef struct plan {
	VEC(plan_root) roots;
	char *dst;    /* the destination, cleaned */
	bool overlap; /* two roots write into the same part of the destination */
} plan;

/* An empty plan for destination dst (copied, not cleaned), for callers that
 * build one by hand (the survey: one contents root, dst = src = root). */
plan *plan_new(const char *dst);
/* Appends a root; every string is copied (label NULL means ""). */
void plan_add_root(plan *p, const char *arg, const char *src, const char *dst, bool contents,
                   plan_kind kind, const char *label);
void plan_free(plan *p); /* NULL-safe */

/* --- refusals -------------------------------------------------------------
 * The kinds of refusal plan_resolve returns, inside a plan_error, so the
 * caller can give each its exit status (spec qclone-v7.3 5.20). */
typedef enum {
	PLAN_ERR_USAGE = 1, /* exit 2: a missing or empty argument */
	PLAN_ERR_SOURCE,    /* exit 19: a source doesn't exist, or isn't a file, folder or link */
	PLAN_ERR_NOT_DIR,   /* exit 20: the destination exists and isn't a folder */
	PLAN_ERR_NESTED,    /* exit 21: copying into itself */
	PLAN_ERR_COLLIDE,   /* exit 22: two sources would be copied to the same place */
} plan_err_kind;

/* The kind's own text, Go's ErrUsage and friends: "bad arguments", ... */
const char *plan_err_kind_text(plan_err_kind k);

/* One argument a refusal names: "source 2" and its path as typed. */
typedef struct {
	char *what; /* "source 2", "the destination" */
	char *path;
} plan_arg;

/* A refusal from plan_resolve. Its message names the arguments by their
 * position (source 2, the destination), never by path, so it can go to
 * stderr; named are the arguments it names, for the terminal only. */
typedef struct {
	plan_err_kind kind;
	char *msg;          /* "source 2 doesn't exist" */
	plan_arg named[2];  /* named[0..n_named) */
	size_t n_named;     /* 0, 1 or 2 */
} plan_error;

void plan_error_free(plan_error *e); /* NULL-safe */

/* Checks the arguments: args[0..n-1) are the sources, args[n-1] the
 * destination. Returns the plan (the caller's, plan_free), or NULL with
 * *err set to a refusal (the caller's, plan_error_free; err may be NULL). */
plan *plan_resolve(const char *const *args, size_t n, plan_error **err);

/* Reports whether path, or any directory above it, is the file target
 * (same st_dev and st_ino). It compares real directories, not names, so
 * letter case on a case-insensitive volume, Unicode normalization forms,
 * firmlinks and symlinks in the path can't slip past it.
 *
 * Both the path as written (made absolute as Go's filepath.Abs does, from
 * $PWD when it names the current directory) and the path with every symlink
 * in it resolved are walked up, each ancestor stat'ed (following links), so
 * a link to a folder inside target, reached from outside, is inside too. A
 * path that doesn't exist yet is resolved as far as it exists. */
bool plan_under(const char *path, const struct stat *target);

/* path, or the nearest folder above it that exists: where a destination not
 * made yet will be. The caller's. */
char *plan_existing(const char *path);

/* --- orders and layouts ---------------------------------------------------- */

/* The order files are copied in. */
typedef enum {
	/* Copies in order of a hash of each path, within a window of the next
	 * 1,024 files found: files from different folders, and so usually from
	 * different times and different parts of the drive, are in flight
	 * together. */
	PLAN_ORDER_HASH,
	/* Depth first, names sorted within each folder. */
	PLAN_ORDER_DFS,
	/* Depth first, in the order the file system lists each folder (on APFS
	 * that is already a hash of the names; on exFAT, roughly creation
	 * order). */
	PLAN_ORDER_DIRENT,
} plan_order;

/* Reads --order: 0, or -1 with err ("--order must be hash, dfs or dirent,
 * not \"x\"", the value quoted as Go's %q does). */
int plan_parse_order(const char *s, plan_order *out, qerr *err);
const char *plan_order_string(plan_order o); /* "hash", "dfs", "dirent" */

/* The order a walk takes each folder's entries in. */
typedef enum {
	/* The file system's own order. */
	PLAN_SORT_DIRENT,
	/* Names compared byte by byte, files and folders interleaved in one
	 * list, descending into a folder where it falls: the unix layout (and
	 * v5's --order dfs). */
	PLAN_SORT_BYTES,
	/* A folder's own files first, in Finder's name order, as one run, then
	 * its folders in the same order, each descended into: the finder
	 * layout. */
	PLAN_SORT_FINDER,
} plan_sort;

/* The order files land on the destination (spec v6.2 5.9). */
typedef enum {
	/* Names compared byte by byte, files and folders interleaved (what find
	 * and tar do). */
	PLAN_LAYOUT_UNIX,
	/* Each folder's own files in Finder's name order, as one run, then its
	 * folders, so arrowing through a folder in Finder (and QuickLook) reads
	 * one run of the disk. */
	PLAN_LAYOUT_FINDER,
} plan_layout;

/* Reads --layout: 0, or -1 with err ("--layout must be finder or unix, not
 * \"x\"", the value as typed, not escaped). */
int plan_parse_layout(const char *s, plan_layout *out, qerr *err);
const char *plan_layout_string(plan_layout l); /* "unix", "finder" */
/* The walk order that gives the layout. */
plan_sort plan_layout_sort(plan_layout l);
/* The layout for a destination on a file system of this type: finder on
 * APFS and HFS+, unix on the rest (ext*, btrfs, xfs, ...). */
plan_layout plan_default_layout(const char *fstype);

/* Fills order[0..n) with the indexes of names in Finder's name order. On
 * macOS that is the system's own compare (CoreFoundation, with
 * localizedStandardCompare:'s flags, in the user's locale), not a
 * reimplementation; elsewhere, as near as a plain compare comes (letter case
 * ignored, digits by value, bytes to break a tie). Equal names keep their
 * input order. */
void plan_finder_order(const char *const *names, size_t n, size_t *order);

/* --- file system types ------------------------------------------------------ */

#define PLAN_FSTYPE_MAX 16 /* macOS's MFSTYPENAMELEN, with its NUL */

/* Names the file system holding path into out: on macOS statfs's own name
 * ("apfs", "hfs", "exfat", ...); on Linux a name from its magic number
 * ("ext4" for ext2, ext3 and ext4, "xfs", "btrfs", "hfsplus", "exfat",
 * "vfat", "tmpfs", else "other"); elsewhere "". "" when path can't be
 * stat'ed. */
void plan_fstype(const char *path, char out[PLAN_FSTYPE_MAX]);

/* --- the copy walk ----------------------------------------------------------- */

/* One thing found under a root. Everything in it is borrowed for the visit
 * call. */
typedef struct {
	int root;         /* index into plan->roots.v */
	const char *src;  /* the path read */
	const char *dst;  /* the path it is copied to */
	const char *show; /* path as shown in the display: relative to the destination ("" for a contents root itself) */
	const char *rel;  /* path relative to the root ("" for the root itself) */
	const struct stat *info; /* lstat of src; NULL when it couldn't be looked at */
	const qerr *err;         /* NULL, or why the walk could not read this path */
} plan_entry;

/* Returns false to skip a directory's contents (ignored for anything else). */
typedef bool (*plan_visit_fn)(void *arg, const plan_entry *e);

/* Visits every root in order, parents before children, each folder's
 * entries in the order sort gives. A file or link root is visited once, with
 * its lstat (or the error). A contents root follows a link to a directory (a
 * trailing slash means follow). A directory that can't be read is visited a
 * second time, with info and err both set, and skipped; the walk goes on.
 * When visit returns false for a directory, its contents are skipped.
 *
 * stop may be NULL. Returns 0, or -1 with err ("context canceled", code
 * ECANCELED) when stop was cancelled; the walk checks it before each path.
 * Single-threaded: visit runs on the caller's thread. */
int plan_walk(stoptok *stop, const plan *p, plan_sort sort, plan_visit_fn visit, void *arg, qerr *err);

/* --- the scan's walk, over a seam ---------------------------------------------
 * plan_dirfs is how plan_walkfs lists and stats: the scan's seam onto the
 * file system (spec qclone-v7.3 5.5.1), so a test can record every call, or
 * fail one. It is a struct of two function pointers plus ctx, which is passed
 * back as each call's first argument; plan_walkfs never looks at ctx. Both
 * functions are called on the walking thread only, one at a time.
 *
 *   lstat     lstat(2) of path: 0 with *st filled, or -1 with err filled
 *             (Go's wording, "lstat <path>: <reason>"; err may be NULL).
 *   open_dir  opens the directory path O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
 *             O_CLOEXEC: never through a symlink, never for writing. Returns
 *             the descriptor, which plan_walkfs then owns (it fstat's it,
 *             reads it with fdopendir and closes it), or -1 with err filled
 *             ("open <path>: <reason>"). */
typedef struct plan_dirfs {
	void *ctx;
	int (*lstat)(void *ctx, const char *path, struct stat *st, qerr *err);
	int (*open_dir)(void *ctx, const char *path, qerr *err);
} plan_dirfs;

/* The text of a walkfs error for a directory that isn't the one lstat saw
 * (it was swapped, or replaced by a link, between the two): err->msg is
 * exactly this, and err->code is 0. Go's plan.ErrChanged. */
#define PLAN_ERR_CHANGED "it changed while the walk was reading it"

/* Visits path, info and err (each borrowed for the call); info is NULL when
 * the path couldn't be looked at; returns false to skip a directory's
 * contents. */
typedef bool (*plan_walkfs_fn)(void *arg, const char *path, const struct stat *info, const qerr *err);

/* plan_walk's sibling for the scan and --remove-revfs-xattrs: depth first,
 * parents before children, each directory's entries compared byte by byte
 * (PLAN_SORT_BYTES), files and directories interleaved, so its order, and
 * everything derived from it, is deterministic. It opens each directory
 * through fsys and checks with fstat that it's the directory lstat saw, and
 * it never follows a symlink: root's own info is root_info (the caller stats
 * root, following it if it's a link to a directory, since that's what the
 * user typed), and nothing under it is followed. visit returns false to skip
 * a directory's contents. A directory that can't be listed is visited a
 * second time, with the error, and the walk goes on; an entry that can't be
 * lstat'ed is visited with info NULL and the error.
 *
 * stop may be NULL. Returns 0, or -1 with err ("context canceled", code
 * ECANCELED) when stop was cancelled. */
int plan_walkfs(stoptok *stop, const plan_dirfs *fsys, const char *root, const struct stat *root_info,
                plan_walkfs_fn visit, void *arg, qerr *err);

#endif
