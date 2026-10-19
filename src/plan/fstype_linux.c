/* fstype_linux.c: the file system's type, from its magic number. */
#if defined(__linux__)

#include "plan/plan.h"

#include <sys/vfs.h>

/* plan_fstype names the file system holding path, from its magic number. */
void plan_fstype(const char *path, char out[PLAN_FSTYPE_MAX])
{
	struct statfs fs;
	out[0] = 0;
	if (statfs(path, &fs) != 0)
		return;
	const char *name = "other";
	switch ((uint32_t)fs.f_type) {
	case 0xEF53:
		name = "ext4"; /* ext2, ext3 and ext4 share it */
		break;
	case 0x58465342:
		name = "xfs";
		break;
	case 0x9123683E:
		name = "btrfs";
		break;
	case 0x482b:
		name = "hfsplus";
		break;
	case 0x2011BAB0:
		name = "exfat";
		break;
	case 0x4d44:
		name = "vfat";
		break;
	case 0x01021994:
		name = "tmpfs";
		break;
	}
	snprintf(out, PLAN_FSTYPE_MAX, "%s", name);
}

#endif
