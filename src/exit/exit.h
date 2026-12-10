/* exit.h: qclone's exit statuses (spec qclone-v7.3 5.20) and the refusal
 * that carries one: one code per outcome and per kind of refusal, so a script
 * tells them apart by the status alone, since with no terminal qclone prints
 * nothing. */
#ifndef QCLONE_EXIT_H
#define QCLONE_EXIT_H

#include "base/base.h"

/* The codes. 5 to 9 and 29 to 129 are unused, so later refusals can be added
 * without renumbering. */
enum {
	EXIT_OK = 0,         /* done */
	EXIT_ERRORS = 1,     /* done, with errors (the error file lists them) */
	EXIT_USAGE = 2,      /* bad usage: an unknown flag, a bad value, a missing or extra argument */
	EXIT_MEMORY = 3,     /* --scan or --mask-study stopped at its memory budget */
	EXIT_INTERNAL = 4,   /* stopped by an internal error (a crash) */
	EXIT_NOATIME = 10,   /* a ROOT's volume isn't mounted noatime or read-only */
	EXIT_INSIDE = 11,    /* an output would be inside a folder given */
	EXIT_EXISTS = 12,    /* --duplog or --create-mask-stats names something that exists, or --make-key finds a key file */
	EXIT_CREATE = 13,    /* an output can't be created */
	EXIT_NESTED = 14,    /* one ROOT is inside another */
	EXIT_NOTDIR = 15,    /* a ROOT (or --survey's folder) isn't a folder, or can't be opened */
	EXIT_FLAGS = 16,     /* flags that don't go together */
	EXIT_HOLD = 17,      /* --buffer leaves no room for the SSD hold */
	EXIT_READONLY = 18,  /* --remove-revfs-xattrs on a volume mounted read-only */
	EXIT_SOURCE = 19,    /* a source doesn't exist, or isn't a file, folder or link */
	EXIT_DSTFILE = 20,   /* the destination exists and isn't a folder */
	EXIT_INTO = 21,      /* copying into itself */
	EXIT_COLLIDE = 22,   /* two sources would be copied to the same place */
	EXIT_NOKEY = 23,     /* qclone's key is needed and there's no key file (qclone 9.1 W1) */
	EXIT_CANCELED = 24,  /* Touch ID was canceled or failed: the key wasn't opened */
	EXIT_NOENCLAVE = 25, /* no Secure Enclave to make or load the key (or not a Mac) */
	EXIT_NOSESSION = 26, /* Touch ID can't be asked for here (no login session on screen) */
	EXIT_BADKEY = 27,    /* the key file is damaged or isn't this Mac's, or a recovery code doesn't open it */
	EXIT_NOTERM = 28,    /* --make-key or --recover-key with no terminal to show or ask on */
	EXIT_STOPPED = 130,  /* Ctrl-C, SIGTERM or SIGHUP */
};

/* A refusal is why qclone won't start. It changes nothing and creates
 * nothing. lines name flags, arguments by number, and at most a volume's
 * mount point, never anything inside a volume, so they may go to stderr when
 * there's no terminal; the last ends with the code in parentheses. paths are
 * lines for the terminal only, naming the arguments the reason names
 * ("qclone: root 2 is '/Volumes/Old/Backup'"). */
typedef struct {
	int code;
	strvec lines;
	strvec paths;
} exit_refusal;

/* A one-line refusal: "qclone: " + the reason + " (exit N)". */
exit_refusal *exit_new(int code, const char *fmt, ...) QC_PRINTF(2, 3);

/* A refusal of several lines, given whole (each with its own "qclone: "
 * where it wants one) and ended by NULL; " (exit N)" is added to the last. */
exit_refusal *exit_block(int code, const char *line, ...) __attribute__((sentinel));
/* exit_block with the lines in an array (n >= 1). */
exit_refusal *exit_block_v(int code, char *const *lines, size_t n);

/* Adds a terminal-only line naming one argument by its path, quoted;
 * returns r. */
exit_refusal *exit_refusal_name(exit_refusal *r, const char *what, const char *quoted);

/* The refusal's lines joined by newlines (Go's Error()); the caller frees it. */
char *exit_refusal_error(const exit_refusal *r);

void exit_refusal_free(exit_refusal *r); /* NULL-safe */

/* Follows every refusal: the usage text isn't printed after one. */
#define EXIT_HELP_LINE "qclone --help lists the exit codes"

#endif
