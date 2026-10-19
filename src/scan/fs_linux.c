/* fs_linux.c: the stat fields, statfs and mount points on Linux. */
#if defined(__linux__)
#include "scan/internal.h"

#include "plan/plan.h"

#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>

static int64_t ts_ns(struct timespec t) { return (int64_t)t.tv_sec * NS_S + t.tv_nsec; }

scan_meta scan_meta_of(const struct stat *st)
{
	return (scan_meta){.dev = (uint64_t)st->st_dev,
	                   .ino = (uint64_t)st->st_ino,
	                   .nlink = (uint32_t)st->st_nlink,
	                   .size = (int64_t)st->st_size,
	                   .mtime = ts_ns(st->st_mtim),
	                   .ctime = ts_ns(st->st_ctim)};
}

bool scan_dataless(scan_meta m) { return false; } /* no dataless files on Linux */

/* unescape_mount undoes mountinfo's octal escapes (\040 for a space, ...),
 * in place. */
static void unescape_mount(char *s)
{
	char *w = s;
	for (char *r = s; *r; r++) {
		if (r[0] == '\\' && r[1] >= '0' && r[1] <= '3' && r[2] >= '0' && r[2] <= '7' && r[3] >= '0' && r[3] <= '7') {
			*w++ = (char)((r[1] - '0') * 64 + (r[2] - '0') * 8 + (r[3] - '0'));
			r += 3;
			continue;
		}
		*w++ = *r;
	}
	*w = 0;
}

/* mount_point is the mount point in /proc/self/mountinfo with the longest
 * path that is a prefix of path's absolute, symlink-resolved path and whose
 * major:minor is path's st_dev; if none matches, path's highest ancestor
 * (itself included) on the same device, by lstat (5.3.4). */
static void mount_point(const char *path, char *out, size_t cap)
{
	char *abs = path_abs(path, NULL);
	if (abs == NULL) {
		snprintf(out, cap, "%s", path);
		return;
	}
	char real[4096];
	if (realpath(abs, real) != NULL) {
		free(abs);
		abs = xstrdup(real);
	}
	struct stat st;
	if (stat(abs, &st) != 0) {
		snprintf(out, cap, "%s", abs);
		free(abs);
		return;
	}
	unsigned ma = major(st.st_dev), mi = minor(st.st_dev);
	char *best = NULL;
	FILE *f = fopen("/proc/self/mountinfo", "re");
	if (f != NULL) {
		char *line = NULL;
		size_t lcap = 0;
		while (getline(&line, &lcap, f) > 0) {
			char *fields[6] = {0};
			int nf = 0;
			for (char *save = NULL, *t = strtok_r(line, " \t\n", &save); t && nf < 6;
			     t = strtok_r(NULL, " \t\n", &save))
				fields[nf++] = t;
			if (nf < 5)
				continue;
			unsigned a, b;
			if (sscanf(fields[2], "%u:%u", &a, &b) != 2)
				continue;
			char *mp = fields[4];
			unescape_mount(mp);
			size_t ml = strlen(mp);
			while (ml > 1 && mp[ml - 1] == '/')
				ml--;
			bool prefix = strcmp(abs, mp) == 0 ||
			              (strncmp(abs, mp, ml) == 0 && (abs[ml] == '/' || (ml == 1 && mp[0] == '/')));
			if (a == ma && b == mi && prefix && (best == NULL || strlen(mp) > strlen(best))) {
				free(best);
				best = xstrdup(mp);
			}
		}
		free(line);
		fclose(f);
	}
	if (best != NULL) {
		snprintf(out, cap, "%s", best);
		free(best);
		free(abs);
		return;
	}
	char *top = xstrdup(abs);
	char *cur = xstrdup(abs);
	for (;;) {
		char *parent = path_dir(cur);
		struct stat ps;
		if (strcmp(parent, cur) == 0 || lstat(parent, &ps) != 0 || ps.st_dev != st.st_dev) {
			free(parent);
			break;
		}
		free(top);
		top = xstrdup(parent);
		free(cur);
		cur = parent;
	}
	snprintf(out, cap, "%s", top);
	free(top);
	free(cur);
	free(abs);
}

int scan_statfs(const char *path, scan_volume *v, qerr *err)
{
	memset(v, 0, sizeof *v);
	struct statfs fs;
	struct statvfs vfs;
	int r;
	while ((r = statfs(path, &fs)) != 0 && errno == EINTR) {
	}
	if (r != 0)
		return qerr_sys(err, errno, "statfs", path);
	while ((r = statvfs(path, &vfs)) != 0 && errno == EINTR) {
	}
	if (r != 0)
		return qerr_sys(err, errno, "statfs", path);
	plan_fstype(path, v->type);
	v->no_atime = (vfs.f_flag & ST_NOATIME) != 0;
	v->read_only = (vfs.f_flag & ST_RDONLY) != 0;
	uint32_t t = (uint32_t)fs.f_type;
	v->can_clone = t == 0x9123683EU || t == 0x58465342U; /* Btrfs, XFS */
	mount_point(path, v->mount_point, sizeof v->mount_point);
	return 0;
}

int scan_no_materialize(void) { return 0; }

char *scan_remount_command(const char *quoted_mount)
{
	return xasprintf("sudo mount -o remount,noatime %s", quoted_mount);
}
#endif
