/* fs_darwin.c: the stat fields, statfs and dataless files on macOS. */
#if defined(__APPLE__)
#include "scan/internal.h"

#include "plan/plan.h"

#include <sys/mount.h>
#include <sys/resource.h>

#define SF_DATALESS_FLAG 0x40000000 /* SF_DATALESS in st_flags */

static int64_t ts_ns(struct timespec t) { return (int64_t)t.tv_sec * NS_S + t.tv_nsec; }

scan_meta scan_meta_of(const struct stat *st)
{
	return (scan_meta){.dev = (uint64_t)st->st_dev,
	                   .ino = (uint64_t)st->st_ino,
	                   .nlink = (uint32_t)st->st_nlink,
	                   .size = (int64_t)st->st_size,
	                   .mtime = ts_ns(st->st_mtimespec),
	                   .ctime = ts_ns(st->st_ctimespec),
	                   .flags = (uint32_t)st->st_flags};
}

bool scan_dataless(scan_meta m) { return (m.flags & SF_DATALESS_FLAG) != 0; }

int scan_statfs(const char *path, scan_volume *v, qerr *err)
{
	memset(v, 0, sizeof *v);
	struct statfs fs;
	int r;
	while ((r = statfs(path, &fs)) != 0 && errno == EINTR) {
	}
	if (r != 0)
		return qerr_sys(err, errno, "statfs", path);
	snprintf(v->type, sizeof v->type, "%s", fs.f_fstypename);
	snprintf(v->mount_point, sizeof v->mount_point, "%s", fs.f_mntonname);
	v->no_atime = (fs.f_flags & MNT_NOATIME) != 0;
	v->read_only = (fs.f_flags & MNT_RDONLY) != 0;
	v->can_clone = strcmp(v->type, "apfs") == 0;
	if (v->type[0] == 0)
		plan_fstype(path, v->type);
	return 0;
}

/* scan_no_materialize turns off materializing dataless files (iCloud Drive
 * and other File Provider placeholders) for this process, so reading one
 * can't make macOS download it into the tree (5.2.7). */
int scan_no_materialize(void)
{
	if (setiopolicy_np(IOPOL_TYPE_VFS_MATERIALIZE_DATALESS_FILES, IOPOL_SCOPE_PROCESS,
	                   IOPOL_MATERIALIZE_DATALESS_FILES_OFF) != 0)
		return -1;
	return 0;
}

/* scan_remount_command is how to remount a volume noatime (5.3.4). */
char *scan_remount_command(const char *quoted_mount) { return xasprintf("sudo mount -u -o noatime %s", quoted_mount); }
#endif
