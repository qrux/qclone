/* fstype_darwin.c: the file system's type, from statfs. */
#if defined(__APPLE__)

#include "plan/plan.h"

#include <sys/mount.h>
#include <sys/param.h>

/* plan_fstype names the file system holding path: "apfs", "hfs", "exfat", ... */
void plan_fstype(const char *path, char out[PLAN_FSTYPE_MAX])
{
	struct statfs fs;
	out[0] = 0;
	if (statfs(path, &fs) != 0)
		return;
	snprintf(out, PLAN_FSTYPE_MAX, "%.*s", (int)sizeof fs.f_fstypename, fs.f_fstypename);
}

#endif
