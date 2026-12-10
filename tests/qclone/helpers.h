/* helpers.h: what the tests that run the built qclone binary share (spec
 * qclone-v7.3 10.7, 10.13, 10.15, 10.16, 10.19, 10.21; Go's
 * helpers_test.go): the binary, running it with no terminal or with a
 * pseudo-terminal, small trees to work on, and the checks every refusal must
 * pass. The strings these return are the caller's; tests let them go with
 * the test's process. */
#ifndef QCLONE_TEST_QCLONE_HELPERS_H
#define QCLONE_TEST_QCLONE_HELPERS_H

#include "t.h"

#include "exit/exit.h"
#include "scan/json.h"

#include <sys/types.h>

/* P is xasprintf, for paths in tests. */
#define P(...) xasprintf(__VA_ARGS__)
/* ARGS makes a NULL-terminated argument list. */
#define ARGS(...) ((char *const[]){__VA_ARGS__, NULL})

/* qclone_bin is the binary under test: $QCLONE_BIN, or build/qclone built
 * now with make. The test stops if there's none. */
const char *qclone_bin(void);

/* result is one run of the binary. */
typedef struct {
	int code; /* the exit status; 128+signal when killed */
	char *out, *err;
	char *tty; /* what it wrote on the pseudo-terminal, \r removed */
} result;

/* A running child, its stdout and stderr read as it goes. */
typedef struct spawned spawned;

/* spawn_notty starts the binary in a new session with no controlling
 * terminal, so /dev/tty can't be opened, in dir, with stdin from /dev/null
 * and stdout and stderr captured; env is extra NAME=value settings (NULL:
 * none). TERM is set and NO_COLOR unset, so a run looks like a real one. */
spawned *spawn_notty(const char *dir, char *const env[], char *const args[]);
pid_t spawned_pid(const spawned *s);
/* spawned_wait waits for the child (killed after secs seconds: the test
 * fails) and frees s. */
result spawned_wait(spawned *s, int secs);
/* spawned_done says whether the child has exited (it isn't reaped). */
bool spawned_done(spawned *s);

/* run_notty is spawn_notty and spawned_wait, with a 60 second limit. */
result run_notty(const char *dir, char *const args[]);
result run_notty_env(const char *dir, char *const env[], char *const args[]);

/* run_pty runs the binary in dir in a new session whose controlling
 * terminal is a fresh pseudo-terminal (its stdin), with stdout and stderr
 * captured as pipes, or with stdout the terminal too when stdout_tty is set.
 * It reads the terminal until the child has exited and every copy of the
 * slave is closed. Skips the test when no pseudo-terminal opens. */
result run_pty(const char *dir, bool stdout_tty, char *const env[], char *const args[]);
/* run_pty_answer is run_pty that types answer on the terminal once it has
 * shown when (stdout a pipe). */
result run_pty_answer(const char *dir, char *const env[], char *const args[], const char *when, const char *answer);

/* write_tree writes files of pseudo-random bytes under root, names[i] of
 * sizes[i] bytes, with one duplicate of the first (by name order) as
 * copy-of-first, so a scan has something to count. */
void write_tree(const char *root, const char *const *names, const int *sizes, size_t n);
/* small_tree is a few files in two folders. */
void small_tree(const char *root);

/* listing is every path under dir, relative, sorted: what a refusal must
 * leave unchanged (it creates nothing). Joined by newlines. */
char *listing(const char *dir);

/* lines splits s into lines, dropping a last empty one. */
strvec lines_of(const char *s);

/* check_refusal checks a refusal made with no terminal (5.1.8, 5.20.4):
 * the status, nothing on stdout, and on stderr the short lines, the
 * reason's ending in "(exit N)", then the --help line, and nothing after:
 * no usage text, and none of the strings in forbid (NULL-terminated). what
 * names the case in failures. */
void check_refusal(const char *what, const result *r, int code, char *const forbid[]);

/* paths_of is a temporary folder's path in both spellings, for forbid
 * lists: as given, and without macOS's /private. NULL-terminated, with room
 * for more after it (extra slots are NULL). */
char **paths_of(const char *p);

/* noatime_or_read_only reports whether path's volume is mounted noatime or
 * read-only, as the scan's statfs seam reads it. */
bool noatime_or_read_only(const char *path);

/* dup_header is the dup log's first record (the test stops if it isn't
 * there, or isn't the header). */
jv *dup_header(const char *path);

/* strip_csi removes the display's own escape sequences: ESC [ parameters
 * intermediates final. */
char *strip_csi(const char *s);

/* contains is strstr(s, sub) != NULL, for s that may be NULL. */
bool contains(const char *s, const char *sub);

/* itoa3 is i as three digits. */
char *itoa3(int i);

#endif
