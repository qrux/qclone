/* walkfs.c: plan_walkfs, the scan's walk, over the plan_dirfs seam. See
 * plan.h. */
#include "plan/internal.h"

#include <dirent.h>
#include <unistd.h>

#if defined(__APPLE__)
#define OP_OPENDIR "fdopendir"
#define OP_READDIR "readdir"
#else
#define OP_OPENDIR "readdirent"
#define OP_READDIR "readdirent"
#endif

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* read_names lists the directory fd, which it owns and closes, as Go's
 * Readdirnames(-1) does: without "." and "..", skipping deleted entries
 * (inode 0). name is the path it was opened by, for errors. 0, or -1 with
 * err (and nothing listed). The fstat check that it's the directory the
 * walk's lstat saw (info) comes first. */
static int read_names(int fd, const char *name, const struct stat *info, strvec *out, qerr *err)
{
	struct stat fi;
	int r;
	while ((r = fstat(fd, &fi)) != 0 && errno == EINTR) {
	}
	if (r != 0) {
		int e = errno;
		close(fd);
		return qerr_sys(err, e, "stat", name);
	}
	if (!S_ISDIR(fi.st_mode) || fi.st_dev != info->st_dev || fi.st_ino != info->st_ino) {
		close(fd);
		return qerr_set(err, 0, "%s", PLAN_ERR_CHANGED);
	}
	DIR *d = fdopendir(fd);
	if (d == NULL) {
		int e = errno;
		close(fd);
		return qerr_sys(err, e, OP_OPENDIR, name);
	}
	for (;;) {
		errno = 0;
		struct dirent *de = readdir(d);
		if (de == NULL) {
			if (errno == EINTR)
				continue;
			if (errno != 0) {
				qerr_sys(err, errno, OP_READDIR, name);
				closedir(d);
				strvec_free(out);
				return -1;
			}
			break;
		}
		if (de->d_ino == 0 || strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		strvec_push(out, de->d_name);
	}
	closedir(d);
	return 0;
}

typedef struct {
	stoptok *stop;
	const plan_dirfs *fsys;
	plan_walkfs_fn visit;
	void *arg;
} walkfs;

static int walk_fs(walkfs *w, const char *path, const struct stat *info, bool top, qerr *err)
{
	if (w->stop && stop_done(w->stop))
		return qerr_set(err, ECANCELED, "context canceled");
	if (!w->visit(w->arg, path, info, NULL) || !S_ISDIR(info->st_mode))
		return 0;
	char *name = NULL;
	if (top) {
		/* the root may be a link to a directory: open what it names */
		char *c = path_clean(path);
		name = xasprintf("%s/.", c);
		free(c);
	} else {
		name = xstrdup(path);
	}
	qerr e = {0};
	strvec names = {0};
	int fd = w->fsys->open_dir(w->fsys->ctx, name, &e);
	int r = fd < 0 ? -1 : read_names(fd, name, info, &names, &e);
	free(name);
	if (r != 0) {
		w->visit(w->arg, path, info, &e);
		return 0;
	}
	if (names.n > 1)
		qsort(names.v, names.n, sizeof *names.v, by_name); /* byte by byte */
	int rc = 0;
	for (size_t i = 0; i < names.n && rc == 0; i++) {
		char *child = plan_join(path, names.v[i]);
		struct stat fi;
		qerr_clear(&e);
		if (w->fsys->lstat(w->fsys->ctx, child, &fi, &e) != 0)
			w->visit(w->arg, child, NULL, &e);
		else
			rc = walk_fs(w, child, &fi, false, err);
		free(child);
	}
	strvec_free(&names);
	return rc;
}

int plan_walkfs(stoptok *stop, const plan_dirfs *fsys, const char *root, const struct stat *root_info,
                plan_walkfs_fn visit, void *arg, qerr *err)
{
	walkfs w = {stop, fsys, visit, arg};
	return walk_fs(&w, root, root_info, true, err);
}
