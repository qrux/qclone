/* fixtures.h: what ui's test files share: Go's fakeSnapshot and its
 * helpers, and checkFrame. */
#ifndef QCLONE_TESTS_UI_FIXTURES_H
#define QCLONE_TESTS_UI_FIXTURES_H

#include "t.h"

#include "ui/internal.h"

/* fake_snapshot is Go's fakeSnapshot: a copy well under way, at now. The
 * caller frees it (status_snapshot_free). */
status_snapshot fake_snapshot(int64_t now);
/* set_actives replaces s's files in flight with copies of a[0..n) (each
 * show is copied). */
void set_actives(status_snapshot *s, const status_active *a, size_t n);
void push_active(status_snapshot *s, status_active a);
devstat_info dev_info(const char *name, const char *model, const char *link, const char *medium);
devstat_rates rates(double r, double w, double iops, int64_t lat, double q);
/* decision fills a one-entry tuner history. */
void one_decision(tuner_status *st, int64_t at, int from, int to, double gain, bool kept, const char *note);
/* set_extra replaces s's extra lines. */
void set_extra(status_snapshot *s, const char *a, const char *b);

/* fit_history is TestFramesFitEveryTerminal's history: fast and slow
 * stretches of 20 seconds each. */
ui_history *fit_history(const status_snapshot *s);

/* check_frame is Go's checkFrame: at most h lines, none wider than w, only
 * printable ASCII once the color codes are gone. */
#define check_frame(lines, w, h, ...) check_frame_at(__FILE__, __LINE__, lines, w, h, __VA_ARGS__)
void check_frame_at(const char *file, int line, const strvec *lines, int w, int h, const char *fmt, ...) QC_PRINTF(6, 7);

/* joined is the lines joined with \n, color codes stripped when strip. */
char *joined(const strvec *lines, bool strip);
/* contains is strstr != NULL. */
static inline bool contains(const char *s, const char *sub) { return strstr(s, sub) != NULL; }

/* frame is a ui_frame on sources[0..n). */
ui_frame mkframe(int w, int h, bool color, const char *const *sources, size_t n, const char *dst);

/* NOW is the fixed instant the golden frames and the fixtures use. */
#define NOW (1000000LL * NS_S)

#endif
