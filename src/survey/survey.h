/* survey.h: `qclone --survey`: how a volume's files sit on its disk, reading
 * metadata only (spec v6.2 5.2): how many extents each file has, the gaps
 * between extents in disk order, and how far the copy's order S is from disk
 * order. It writes nothing, reads no file's data, and reports numbers only,
 * never a name. qfrag uses it too. */
#ifndef QCLONE_SURVEY_H
#define QCLONE_SURVEY_H

#include "base/base.h"
#include "plan/plan.h"

/* SURVEY_LONG_SEEK is where reading through a gap stops paying and a seek is
 * cheaper: about 150 MB/s for 12 ms (spec 5.5.3, Claude's estimate). */
#define SURVEY_LONG_SEEK (2LL << 20)

/* survey_bucket is a histogram bar: values up to max (inclusive), count of
 * them. label is a static string. */
typedef struct {
	const char *label;
	int64_t max;
	int64_t count;
} survey_bucket;

/* How many bars each histogram has. */
#define SURVEY_BUCKETS 8

/* survey_report is what a survey found. It holds no pointers but static
 * strings: copy it freely; survey_report_free frees one survey_run made. */
typedef struct {
	plan_layout layout;
	int64_t walk; /* ns: the walk and the extent lookups */
	int64_t files;
	int64_t bytes;
	int64_t empty;    /* files with no bytes */
	int64_t unmapped; /* files the file system wouldn't map */
	int64_t errors;   /* files or folders that couldn't be read */
	int64_t dirs;

	survey_bucket per_file[SURVEY_BUCKETS]; /* files by their number of extents */
	survey_bucket gaps[SURVEY_BUCKETS];     /* gaps between neighboring extents, in disk order */

	/* Reading every file in S order, extent by extent, against one sweep in
	 * disk order. */
	int64_t s_seeks, s_backward, s_long; /* jumps, of which backward, and of which longer than SURVEY_LONG_SEEK */
	int64_t s_distance;                  /* bytes the head travels between extents */
	int64_t disk_seeks, disk_long;
	int64_t disk_distance;
	int64_t extents;
} survey_report;

/* survey_progress is called after each file with the files and bytes done
 * so far. */
typedef void (*survey_progress)(void *arg, int64_t files, int64_t bytes);

/* survey_run surveys everything under root, in the order layout gives.
 * progress may be NULL; stop may be NULL. Returns the report (the caller's,
 * survey_report_free), or NULL with err filled when the walk was stopped
 * ("context canceled"). */
survey_report *survey_run(stoptok *stop, const char *root, plan_layout layout, survey_progress progress, void *arg,
                          qerr *err);
void survey_report_free(survey_report *r); /* NULL-safe */

/* survey_report_lines is the report, for the terminal: numbers, never names.
 * The caller's (strvec_free). */
strvec survey_report_lines(const survey_report *r);

#endif
