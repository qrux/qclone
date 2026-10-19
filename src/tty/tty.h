/* tty.h: opens the terminal that qclone writes its own output to. qclone
 * never writes to standard output (spec qclone-v7.3 5.17.1, 8.5): its
 * display, summaries and reports go to /dev/tty, and only when that's a
 * terminal, so they reach a pair of eyes and never a pipe or a log. With no
 * terminal (a script, cron, no controlling terminal) nothing is shown; the
 * exit status and the error file say how it went. */
#ifndef QCLONE_TTY_H
#define QCLONE_TTY_H

/* Returns /dev/tty opened O_WRONLY | O_NOCTTY | O_CLOEXEC, if it opens and
 * is a terminal; otherwise -1. The caller closes it. */
int tty_open(void);

#endif
