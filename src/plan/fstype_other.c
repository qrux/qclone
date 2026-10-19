/* fstype_other.c: the file system's type, where it isn't known. */
#if !defined(__APPLE__) && !defined(__linux__)

#include "plan/plan.h"

/* plan_fstype: not known here. */
void plan_fstype(const char *path, char out[PLAN_FSTYPE_MAX])
{
	(void)path;
	out[0] = 0;
}

#endif
