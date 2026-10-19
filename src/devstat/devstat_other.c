/* devstat_other.c: no disk counters on this system. */
#if !defined(__APPLE__) && !defined(__linux__)

#include "devstat.h"

/* devstat_for_path is only implemented on macOS (and Linux); elsewhere qclone
 * runs without disk counters. */
int devstat_for_path(const char *path, devstat_source *out, qerr *err)
{
	(void)path;
	(void)out;
	return qerr_set(err, 0, "disk counters are only read on macOS");
}

#endif
