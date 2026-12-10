/* qclone.h: what the command's files share: the parsed flags, how a source
 * is read, the display, the output channels, the signal watcher and the crash
 * handler. One header for the one program (Go's package main). */
#ifndef QCLONE_CMD_QCLONE_H
#define QCLONE_CMD_QCLONE_H

#include "base/base.h"
#include "exit/exit.h"
#include "status/status.h"
#include "tuner/tuner.h"

/* --- flags (main.c, goflag.c) ------------------------------------------- */

/* Every flag qclone knows, by index into the flag table (main.c). */
enum {
	F_READERS, F_J, F_MAX_READERS, F_SLOW_LANE, F_QUEUE, F_NO_LANES, F_ORDER, F_CHUNK, F_FIXED,
	F_ERRORS, F_CACHED, F_RESCUE, F_PLAIN, F_NO_COLOR, F_SIMULATE, F_VERIFY, F_SURVEY, F_LAYOUT,
	F_BUFFER, F_SCRATCH, F_MEDIUM_SRC, F_MEDIUM_DST, F_NO_ERC, F_SCAN, F_DUPLOG, F_FILES_ONLY,
	F_CROSS_MOUNTS, F_IGNORE_NOATIME, F_WORKERS, F_MASK_STUDY, F_MASK_STATS, F_MASK_STATS_OLD,
	F_REMOVE, F_APPLY, F_RECORD, F_MAKE_KEY, F_SHOW_KEY, F_RECOVER_KEY, F_VERSION, F_HELP, F_H,
	F_COUNT
};

/* flags is every flag, parsed. Strings are borrowed from argv (Go's flag
 * package keeps the argument's string too); numbers are Go's int, 64 bits. */
typedef struct {
	bool set[F_COUNT]; /* the flags given */

	int64_t readers, max_readers, slow_lane, queue, workers;
	bool no_lanes, fixed, cached, plain;
	bool no_color, rescue, verify, no_erc;
	const char *order, *chunk, *errors, *simulate;
	const char *layout, *buffer, *scratch;
	const char *medium_src, *medium_dst;
	bool help, version;

	bool survey, scan, mask_study, remove, record;
	const char *duplog, *mask_stats;
	bool files_only, cross_mounts;
	bool ignore_noatime, apply;
	bool make_key, show_key, recover_key; /* qclone 9.1 W1 */
} flags;

/* The C stand-in for Go's flag package (goflag.c): one flag's definition. */
typedef enum { GOFLAG_INT, GOFLAG_BOOL, GOFLAG_STRING } goflag_kind;
typedef struct {
	const char *name;
	goflag_kind kind;
	void *p; /* int64_t *, bool * or const char ** */
} goflag;

/* goflag_parse is Go's FlagSet.Parse over args[0..n): it sets flags until
 * the first argument that isn't one, consuming a "--" there as Go does, and
 * returns the index of the first argument left. On an error it returns -1
 * and *msg (the caller frees it) is the flag package's text ("flag provided
 * but not defined: -x"). set[i] is marked for each flag given. */
long goflag_parse(const goflag *defs, size_t ndefs, bool *set, char *const *args, size_t n, char **msg);

/* reading is how a source is read, for copy mode and for the scan and the
 * study: the readers, the lanes, the tuners, the chunk, the cache. */
typedef struct {
	int readers, slow_lane, queue;
	bool slow_fixed;
	tuner_config tuner;
	int chunk;
	int64_t buffer;
	int workers;
} reading;

/* versionString: "qclone 0.1.0" (main.c). */
const char *version_string(void);

/* --- the output channels (out.c) ------------------------------------------ */

/* refuse reports why qclone won't start and returns its exit status, freeing
 * r. term is the terminal's descriptor, or -1. */
int refuse(int term, exit_refusal *r);
/* to_stdout prints --help's or --version's text. */
void to_stdout(const char *s);
/* say writes to the terminal, when there is one (term >= 0). */
void say(int term, const char *fmt, ...) QC_PRINTF(2, 3);
/* say_write is say for text already formatted: a term callback for the scan
 * and --remove-revfs-xattrs (ctx is the descriptor, as an intptr_t). */
void say_write(void *ctx, const char *s, size_t n);
/* usage_text is the help (the caller frees it). */
char *usage_text(void);
/* quote is ui_shell_quote (the caller frees it). */
char *quote(const char *p);
/* crash_to sends a crash's traceback to the error file as well as stderr,
 * when the user named one with --errors; open creates it (the mode's
 * error-file function) and returns its descriptor, which stays the mode's. */
void crash_to(const char *named, int (*open)(void *ctx, qerr *err), void *ctx);

/* --- the display (display.c) ------------------------------------------- */

/* snap_fn fills *out (zeroed) with a snapshot of the run. */
typedef void (*snap_fn)(void *ctx, status_snapshot *out);

typedef struct display display;

/* display_start draws snap's snapshots, four times a second, until
 * display_stop. roots are the folders as typed, for the header; start is a
 * mono_ns instant. With no terminal (term < 0) it does nothing. */
display *display_start(int term, const flags *f, char *const *roots, size_t nroots, int64_t start, snap_fn snap,
                       void *ctx);
/* display_stop takes the display down, leaving its last frame on screen.
 * Safe to call more than once, NULL-safe. */
void display_stop(display *d);
/* display_restore puts the terminal back without a last frame. Any thread,
 * NULL-safe. */
void display_restore(display *d);
/* display_free stops the display if it's still up, and frees it. NULL-safe. */
void display_free(display *d);

/* --- signals (signals.c): Go's os/signal, for Ctrl-C, SIGTERM and SIGHUP -- */

/* signals_init blocks SIGINT, SIGTERM and SIGHUP in every thread and starts
 * the thread that waits for them. Call it first in main, before any thread
 * starts. While no handler is set they act as they would by default (an
 * ignored one stays ignored), as in Go before signal.Notify. */
void signals_init(void);
/* signals_notify calls fn(ctx, n) for each of those signals from now on,
 * with n counting them from 1 (Go's signal.Notify). fn runs on the signal
 * thread; signals_stop waits for a call in progress. */
void signals_notify(void (*fn)(void *ctx, int n), void *ctx);
/* signals_stop goes back to the default actions (Go's signal.Stop). */
void signals_stop(void);

/* --- the crash handler (crash.c): Go's runtime crash output -------------- */

/* crash_install catches SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT (and so
 * qc_fatal) and SIGQUIT: each writes a backtrace to stderr and to the named
 * error file (crash_to); the faults also log the crash in the mode's error
 * file, put the terminal back, say so there and exit 4 (an internal error),
 * as Go's recovered panic did; SIGQUIT then dies by its default action. */
void crash_install(void);
/* crash_set_term is the terminal for the crash's one line (-1: none). */
void crash_set_term(int fd);
/* crash_tui_active says whether the full-screen display is up, so a crash
 * puts the terminal back first. */
void crash_tui_active(bool on);
/* crash_set_file is the named error file's descriptor (-1: none). */
void crash_set_file(int fd);
/* crash_set_logger is how the running mode logs a crash in its error file
 * (scan_log_panic and the like); NULL: it doesn't. */
void crash_set_logger(void (*log)(void *ctx, const char *msg), void *ctx);

/* --- the modes ----------------------------------------------------------- */

/* The test hook: QCLONE_TEST_HOOK=panic in the environment makes a scan, a
 * copy or --remove-revfs-xattrs stop part way with an internal error, to
 * test exit 4 (Go's -X main.testHook=panic). */
bool test_hook_panic(void);

int run_survey(int term, const flags *f, char *const *pos, size_t npos, const char *layout_flag);
int run_scan(int term, const char *mode, const flags *f, const reading *rd, char *const *pos, size_t npos,
             char *const *args, size_t nargs, int64_t started_wall, int64_t started_mono);
int run_remove(int term, const flags *f, char *const *pos, size_t npos, char *const *args, size_t nargs,
               int64_t started_wall, int64_t started_mono);
/* --make-key, --show-key and --recover-key (keycmd.c; qclone 9.1 W1): no
 * arguments. */
int run_make_key(int term, size_t npos);
int run_show_key(int term, size_t npos);
int run_recover_key(int term, size_t npos);

#endif
