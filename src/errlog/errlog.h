/* errlog.h: qclone's error file: one line per error with the operation, the
 * path and the reason, created only at the first error, so a clean run leaves
 * nothing behind. Errors never go to the terminal or stderr. */
#ifndef QCLONE_ERRLOG_H
#define QCLONE_ERRLOG_H

#include "base/base.h"

/* An errlog collects errors in a file instead of on stderr. The file is only
 * created when the first error arrives, so a clean run leaves nothing behind.
 * Every function is safe to call from any thread. */
typedef struct errlog errlog;

/* An opener creates the error file and returns its descriptor, or -1 with
 * err filled. */
typedef int (*errlog_opener)(const char *path, void *ctx, qerr *err);

/* <timestamp>-qclone-errors.txt in the current directory. */
char *errlog_default_path(int64_t now);

/* Prepares (but does not create) the error file. args are the command's
 * arguments, for the header; started is a wall_ns() time. */
errlog *errlog_new(const char *path, char *const *args, size_t nargs, int64_t started);

/* Closes the file if it is still open (without the footer errlog_close
 * writes) and frees l. NULL-safe. */
void errlog_free(errlog *l);

/* Records one error: what qclone was doing, on which path, and why. */
void errlog_log(errlog *l, const char *op, const char *path, const char *err);
/* errlog_log with a qerr's message as the reason. */
void errlog_log_err(errlog *l, const char *op, const char *path, const qerr *e);

/* Records something worth knowing that isn't an error: it isn't counted, and
 * doesn't change the exit status. */
void errlog_note(errlog *l, const char *op, const char *path, const char *msg);

/* Makes the file, at the first error, with open instead of copy mode's way
 * (appending, mode 0644). The scan's opener checks the path again and creates
 * it exclusively, never through a symlink (spec qclone-v7.3 5.4.5-6). Call it
 * before anything is logged. */
void errlog_set_opener(errlog *l, errlog_opener open, void *ctx);

/* Adds a line ("# " + line) to the header the file gets when it's created
 * (v8: the scan's bounds). Has no effect once the file exists. */
void errlog_header_line(errlog *l, const char *line);

/* Creates the file now, with its header, instead of at the first error, and
 * returns its descriptor (borrowed: the log still owns and closes it), or -1
 * with err filled: qclone points its crash output there when the user names
 * an error file, so a crash's traceback lands there too, not only on stderr,
 * which the terminal display can hide. */
int errlog_open_now(errlog *l, qerr *err);

/* The file exists (an error or a note was logged and it opened). */
bool errlog_written(errlog *l);

/* How many errors were logged. */
int64_t errlog_count(errlog *l);

/* The most recent error, in one line ("" when none); the caller frees it. */
char *errlog_last(errlog *l);

/* Where errors go (borrowed). */
const char *errlog_path(errlog *l);

/* Why the error file couldn't be written, if it couldn't: true, with the
 * reason copied to out (NULL allowed). */
bool errlog_write_err(errlog *l, qerr *out);

/* Finishes the file with the stop time. */
void errlog_close(errlog *l);

#endif
