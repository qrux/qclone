/* fs.c: the FS seam (spec qclone-v7.3 5.2.6): every call the scan makes to
 * the file systems it reads goes through a scan_fs, so a test can wrap it
 * with a recorder (10.5) and fake mount flags and file system types (10.6).
 * There is no call here that writes. */
#include "scan/internal.h"

#include "xattrnames/xattrnames.h"

#include <unistd.h>

static int os_lstat(void *ctx, const char *path, struct stat *st, qerr *err)
{
	int r;
	while ((r = lstat(path, st)) != 0 && errno == EINTR) {
	}
	return r == 0 ? 0 : qerr_sys(err, errno, "lstat", path);
}

static int os_stat(void *ctx, const char *path, struct stat *st, qerr *err)
{
	int r;
	while ((r = stat(path, st)) != 0 && errno == EINTR) {
	}
	return r == 0 ? 0 : qerr_sys(err, errno, "stat", path);
}

static int os_open(const char *path, int flags, qerr *err)
{
	int fd;
	while ((fd = open(path, flags)) < 0 && errno == EINTR) {
	}
	if (fd < 0)
		return qerr_sys(err, errno, "open", path);
	return fd;
}

static int os_open_dir(void *ctx, const char *path, qerr *err) { return os_open(path, SCAN_DIR_FLAGS, err); }

/* errNotRead: the seam opens files to read, with SCAN_READ_FLAGS, and
 * nothing else. */
static int os_open_file(void *ctx, const char *path, int flags, qerr *err)
{
	if (flags != SCAN_READ_FLAGS)
		return qerr_set(err, 0, "the scan opens files only to read them");
	return os_open(path, SCAN_READ_FLAGS, err);
}

static int os_list_xattr(void *ctx, const char *path, strvec *out, qerr *err)
{
	return xattrnames_list(path, out, err);
}

static int os_statfs(void *ctx, const char *path, scan_volume *out, qerr *err)
{
	return scan_statfs(path, out, err);
}

scan_fs scan_os(void)
{
	return (scan_fs){
	    .ctx = NULL,
	    .lstat = os_lstat,
	    .stat = os_stat,
	    .open_dir = os_open_dir,
	    .open_file = os_open_file,
	    .list_xattr = os_list_xattr,
	    .get_xattr = scan_os_get_xattr, /* record.c */
	    .statfs = os_statfs,
	};
}

bool scan_not_supported(const qerr *e)
{
	return e != NULL && (xattrnames_not_supported(e) || e->code == ENOTSUP || e->code == EOPNOTSUPP);
}

const char *scan_why(const qerr *e, char buf[128])
{
	if (e == NULL)
		return "";
	if (e->code != 0)
		return errno_text(e->code, buf);
	return e->msg;
}
