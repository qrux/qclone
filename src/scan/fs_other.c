/* fs_other.c: the stat fields elsewhere than macOS and Linux. */
#if !defined(__APPLE__) && !defined(__linux__)
#include "scan/internal.h"

scan_meta scan_meta_of(const struct stat *st) { return (scan_meta){.nlink = 1}; }
bool scan_dataless(scan_meta m) { return false; }
int scan_statfs(const char *path, scan_volume *v, qerr *err)
{
	memset(v, 0, sizeof *v);
	return qerr_set(err, 0, "not supported here");
}
int scan_no_materialize(void) { return 0; }
char *scan_remount_command(const char *quoted_mount) { return xasprintf("mount -o noatime %s", quoted_mount); }
#endif
