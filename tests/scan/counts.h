/* counts.h: the slow reimplementation's counts (test_counts.c), shared with
 * the study's and the simulated disks' tests. */
#ifndef QCLONE_TEST_SCAN_COUNTS_H
#define QCLONE_TEST_SCAN_COUNTS_H

#include "helpers.h"

typedef struct {
	char name[16];
	int64_t files, bytes, wasted_files, wasted_chunks;
} ext_row;

/* ref_counts is what a scan of a root must report (10.11). */
typedef struct {
	int64_t paths, inodes, contents, groups, extra_copies, bytes, wasted_files;
	int64_t link_paths, clones, edited_clones, clone_bytes, clone_unknown;
	int64_t empty_paths;
	int64_t chunks, distinct, chunk_bytes, distinct_bytes, wasted_chunks;
	VEC(ext_row) ext; /* sorted by name */
} ref_counts;

/* reference computes them the slow way, on its own, under test_key. */
ref_counts reference(const char *root, bool can_clone);
/* footer_counts is the same numbers, from a dup log's footer. */
ref_counts footer_counts(const char *path);
/* counts_text is all of them as text, for comparing and printing. */
char *counts_text(const ref_counts *c);

#endif
