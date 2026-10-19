/* cleanup.h: qclone --remove-revfs-xattrs (spec qclone-v7.3 section 7): it
 * counts, and with --apply removes, every extended attribute whose name
 * starts with user.qrux.revfs. (v6.2's hash records) on every regular file,
 * folder and symlink under each ROOT, the ROOT included; for a symlink, the
 * link's own. Nothing else is touched: no other attribute, no data, mode,
 * owner, ACL, flags or times, and no file is created, renamed or removed.
 * It's qclone's only operation that writes to a source, and it writes only
 * those removals. Symlinks are never followed, and no value is ever read.
 *
 * How it differs from Go: Prepare returns NULL and an exit_refusal instead of
 * an error; Options.Term (an io.Writer) is a write callback, as the scan's;
 * Options.FS is a borrowed scan_fs (scan.h); the hooks' Pause gets the run as
 * an argument (Go's tests reached it through a variable); Snapshot fills a
 * caller's status_snapshot; Go's Run and its Do are cleanup and cleanup_do.
 * Times: options.started is wall_ns(). */
#ifndef QCLONE_CLEANUP_H
#define QCLONE_CLEANUP_H

#include "base/base.h"
#include "exit/exit.h"
#include "scan/scan.h"
#include "status/status.h"

/* CLEANUP_PREFIX is what every record's name starts with: a byte-for-byte,
 * case-sensitive match. */
#define CLEANUP_PREFIX "user.qrux.revfs."

/* One run (Go's Run). */
typedef struct cleanup cleanup;

/* cleanup_options configure a run. Start from a zeroed one. The run copies
 * every string and array it keeps; fs and the callbacks' contexts are
 * borrowed and must outlive the run. */
typedef struct {
	char *const *roots; /* the ROOTs as typed: roots[0..nroots) */
	size_t nroots;
	bool apply; /* remove, not just count */
	bool cross_mounts;
	const char *errors; /* --errors (NULL or "": <timestamp>-qclone-errors.txt here) */
	char *const *args;  /* the command's arguments, for the error file's header */
	size_t nargs;
	int64_t started; /* wall_ns() */

	/* The terminal: each piece of text the run shows goes to term (NULL:
	 * no terminal, nothing shown). Called from one thread at a time. */
	void (*term)(void *ctx, const char *s, size_t n);
	void *term_ctx;
	/* before_report is called once the walk is over, before the report is
	 * shown: the caller takes its display down. */
	void (*before_report)(void *ctx);
	void *before_report_ctx;

	const scan_fs *fs; /* NULL: the real file systems (statfs, lstat, open_dir) */

	/* Hooks for tests: after_entries, when > 0, calls pause after that many
	 * entries; panic stops the run part way with an internal error
	 * (qc_fatal: the command's crash handler then writes its backtrace). */
	int after_entries;
	void (*pause)(cleanup *r, void *ctx);
	void *pause_ctx;
	bool panic;
} cleanup_options;

/* cleanup_prepare checks the ROOTs and the error file before anything is
 * walked or created: a ROOT that isn't a folder (15), one inside another
 * (14), a ROOT on a volume mounted read-only (18, with or without --apply),
 * and an error file inside a ROOT (11); no ROOT at all is bad usage (2).
 * There's no noatime rule here (Q's decision D). A refusal has changed
 * nothing and created nothing: NULL, with *refusal set (the caller's,
 * exit_refusal_free). */
cleanup *cleanup_prepare(const cleanup_options *o, exit_refusal **refusal);

/* cleanup_do walks every ROOT, one entry at a time in walk order, shows the
 * report on the terminal, and returns the exit status (7.16). Call it once. */
int cleanup_do(cleanup *r);

/* cleanup_stop stops after the entry in hand; what was removed stays
 * removed, and a rerun simply finishes the job. Any thread. */
void cleanup_stop(cleanup *r);

/* cleanup_snapshot fills *out (zeroed by the caller, freed with
 * status_snapshot_free) with the run as copy mode's full-screen display
 * draws it: entries walked and their rate, the entry in hand, the disk, the
 * counts so far. Any thread. */
void cleanup_snapshot(cleanup *r, status_snapshot *out);

/* cleanup_log_panic puts a crash's text in the error file, and closes it. */
void cleanup_log_panic(cleanup *r, const char *msg);

/* cleanup_error_file creates the error file now and returns its descriptor
 * (borrowed: the run closes it), for the crash output, when the user named
 * one; -1 with err if it can't. */
int cleanup_error_file(cleanup *r, qerr *err);

/* cleanup_free lets everything go, after cleanup_do (or instead of it).
 * NULL-safe. */
void cleanup_free(cleanup *r);

#endif
