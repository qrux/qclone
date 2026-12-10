/* start.c: everything a scan checks before it reads anything (5.1, 5.3,
 * 5.4, 5.6, 5.7.3, 5.13.7), and the one way it opens anything for writing
 * (5.2.9). */
#include "scan/internal.h"

#include "plan/plan.h"
#include "sysmem/sysmem.h"
#include "ui/ui.h"

#include <unistd.h>

/* scan_hold_for is H for budget b: a quarter of it, between 1 and 4 GiB. */
int64_t scan_hold_for(int64_t b) { return QC_MIN(SCAN_HOLD_CEIL, QC_MAX(SCAN_HOLD_FLOOR, b / 4)); }

/* roots_word is "root 2" or "roots 1 and 3" or "roots 1, 2 and 4". */
static char *roots_word(const int *ns, size_t n)
{
	if (n == 1)
		return xasprintf("root %d", ns[0]);
	sbuf b = {0};
	sb_add(&b, "roots ");
	for (size_t i = 0; i + 1 < n; i++)
		sb_printf(&b, "%s%d", i ? ", " : "", ns[i]);
	sb_printf(&b, " and %d", ns[n - 1]);
	return sb_take(&b);
}

/* named adds the terminal-only line naming root n. */
static exit_refusal *named(scan *s, exit_refusal *r, int n)
{
	char what[32];
	snprintf(what, sizeof what, "root %d", n);
	char *q = ui_shell_quote(s->opt.roots[n - 1]);
	exit_refusal_name(r, what, q);
	free(q);
	return r;
}

/* scan_inside is the first ROOT whose tree holds dir (a real folder), or 0.
 * Each ROOT's own stat (followed: a ROOT may be a link to the folder meant)
 * is taken again for the identity check. */
int scan_inside(scan *s, const char *dir)
{
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		struct stat fi;
		if (s->fsys.stat(s->fsys.ctx, r->arg, &fi, NULL) == 0 && plan_under(dir, &fi))
			return r->n;
	}
	return 0;
}

/* check_roots: each ROOT is a folder that opens (else 15), and none is
 * inside another (14), compared by identity (5.1.2-3). */
static exit_refusal *check_roots(scan *s)
{
	size_t n = s->opt.nroots;
	struct stat *infos = xcalloc(n, sizeof *infos);
	exit_refusal *ref = NULL;
	char buf[128];
	for (size_t i = 0; i < n && ref == NULL; i++) {
		const char *arg = s->opt.roots[i];
		int k = (int)i + 1;
		if (arg[0] == 0) {
			ref = exit_new(EXIT_USAGE, "root %d is empty", k);
			break;
		}
		qerr err = {0};
		if (s->fsys.stat(s->fsys.ctx, arg, &infos[i], &err) != 0) {
			if (err.code == ENOENT)
				ref = named(s, exit_new(EXIT_NOTDIR, "root %d doesn't exist", k), k);
			else
				ref = named(s, exit_new(EXIT_NOTDIR, "root %d can't be opened: %s", k, scan_why(&err, buf)), k);
			break;
		}
		if (!S_ISDIR(infos[i].st_mode)) {
			ref = named(s, exit_new(EXIT_NOTDIR, "root %d isn't a folder", k), k);
			break;
		}
		size_t l = strlen(arg);
		if (arg[l - 1] == '/') /* Go's TrimSuffix: one slash */
			l--;
		char *dot = xasprintf("%.*s/.", (int)l, arg);
		int fd = s->fsys.open_dir(s->fsys.ctx, dot, &err);
		free(dot);
		if (fd < 0) {
			ref = named(s, exit_new(EXIT_NOTDIR, "root %d can't be opened: %s", k, scan_why(&err, buf)), k);
			break;
		}
		close(fd);
		char *abs = path_abs(arg, &err);
		if (abs == NULL) {
			ref = named(s, exit_new(EXIT_NOTDIR, "root %d can't be opened: %s", k, scan_why(&err, buf)), k);
			break;
		}
		scan_root *r = xcalloc(1, sizeof *r);
		r->n = k;
		r->arg = xstrdup(arg);
		r->abs = abs;
		r->dev = scan_meta_of(&infos[i]).dev;
		r->atime = "";
		r->clone_check = "skipped";
		vec_push(&s->roots, r);
	}
	for (size_t i = 0; ref == NULL && i < s->roots.n; i++)
		for (size_t j = 0; j < s->roots.n; j++) {
			scan_root *a = s->roots.v[i];
			if (i != j && plan_under(a->abs, &infos[j])) {
				ref = named(s, exit_new(EXIT_NESTED, "root %d is inside root %zu", a->n, j + 1), a->n);
				named(s, ref, (int)j + 1);
				break;
			}
		}
	free(infos);
	return ref;
}

static exit_refusal *check_output(scan *s, const char *flag, const char *path, bool must_be_new)
{
	char *parent = path_dir(path);
	struct stat pfi;
	if (stat(parent, &pfi) != 0 || !S_ISDIR(pfi.st_mode)) {
		free(parent);
		return exit_new(EXIT_CREATE, "%s's folder doesn't exist", flag);
	}
	int n = scan_inside(s, parent);
	free(parent);
	if (n > 0)
		return named(s, exit_new(EXIT_INSIDE, "%s would be inside root %d; put it outside every scanned folder", flag, n),
		             n);
	struct stat fi;
	if (lstat(path, &fi) == 0) {
		if (must_be_new)
			return exit_new(EXIT_EXISTS, "%s names a file that already exists; qclone never overwrites one", flag);
		/* An existing error file: followed too, so a link into a tree is refused. */
		char real[4096];
		if (realpath(path, real) != NULL) {
			char *d = path_dir(real);
			n = scan_inside(s, d);
			free(d);
			if (n > 0)
				return named(
				    s, exit_new(EXIT_INSIDE, "%s would be inside root %d; put it outside every scanned folder", flag, n), n);
		}
	}
	return NULL;
}

/* check_outputs refuses any output inside a scanned tree (11), an output
 * that already exists (12; the dup log and the mask-stats file), and one
 * whose folder is missing (13) (5.4). */
static exit_refusal *check_outputs(scan *s)
{
	if (s->opt.errors != NULL) {
		s->err_path = xstrdup(s->opt.errors);
	} else {
		s->err_path = errlog_default_path(s->opt.started);
		char cwd[4096];
		if (getcwd(cwd, sizeof cwd) != NULL) {
			int n = scan_inside(s, cwd);
			if (n > 0)
				return named(s,
				             exit_new(EXIT_INSIDE,
				                      "the error file would be made in this folder, which is inside root %d; pass "
				                      "--errors with a file outside every scanned folder, or run qclone from elsewhere",
				                      n),
				             n);
		}
	}
	exit_refusal *r = NULL;
	if (s->opt.duplog != NULL && (r = check_output(s, "--duplog", s->opt.duplog, true)) != NULL)
		return r;
	if (s->opt.mask_stats != NULL && (r = check_output(s, "--create-mask-stats", s->opt.mask_stats, true)) != NULL)
		return r;
	if (s->opt.errors != NULL)
		return check_output(s, "--errors", s->opt.errors, false);
	return NULL;
}

static int by_int(const void *a, const void *b) { return *(const int *)a - *(const int *)b; }

/* check_atime refuses a ROOT on a volume that isn't mounted noatime or
 * read-only (10), unless --ignore-noatime (5.3). */
static exit_refusal *check_atime(scan *s)
{
	VEC(char *) mounts = {0};          /* in the order first seen */
	VEC(VEC(int)) by_mount = {0};      /* each mount's ROOTs */
	char buf[128];
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		qerr err = {0};
		if (s->fsys.statfs(s->fsys.ctx, r->arg, &r->vol, &err) != 0) {
			for (size_t k = 0; k < by_mount.n; k++)
				vec_free(&by_mount.v[k]);
			vec_free(&by_mount);
			vec_free(&mounts);
			return named(s, exit_new(EXIT_NOTDIR, "root %d's volume can't be looked at: %s", r->n, scan_why(&err, buf)),
			             r->n);
		}
		r->fs_can_clone = r->vol.can_clone;
		if (r->vol.no_atime) {
			r->atime = "noatime";
		} else if (r->vol.read_only) {
			r->atime = "read-only";
		} else if (s->opt.ignore_noatime) {
			r->atime = "ignored";
		} else {
			size_t k = 0;
			while (k < mounts.n && strcmp(mounts.v[k], r->vol.mount_point) != 0)
				k++;
			if (k == mounts.n) {
				vec_push(&mounts, r->vol.mount_point);
				vec_push(&by_mount, ((typeof(by_mount.v[0])){0}));
			}
			vec_push(&by_mount.v[k], r->n);
		}
	}
	if (mounts.n == 0) {
		vec_free(&mounts);
		vec_free(&by_mount);
		return NULL;
	}
	strvec lines = {0};
	VEC(int) all = {0};
	for (size_t k = 0; k < mounts.n; k++) {
		for (size_t i = 0; i < by_mount.v[k].n; i++)
			vec_push(&all, by_mount.v[k].v[i]);
		char *w = roots_word(by_mount.v[k].v, by_mount.v[k].n);
		char *l = xasprintf("qclone: %s's volume is mounted without noatime, so reading it would change access times.", w);
		strvec_push(&lines, l);
		free(l);
		free(w);
		strvec_push(&lines, "qclone: to keep them, remount it noatime (qclone never does this itself):");
		char *q = ui_shell_quote(mounts.v[k]);
		char *cmd = scan_remount_command(q);
		l = xasprintf("    %s", cmd);
		strvec_push(&lines, l);
		free(l);
		free(cmd);
		free(q);
		vec_free(&by_mount.v[k]);
	}
	char *l = xasprintf("qclone: or pass --ignore-noatime to %s it anyway; access times may then change.", s->verb);
	strvec_push(&lines, l);
	free(l);
	exit_refusal *r = exit_block_v(EXIT_NOATIME, lines.v, lines.n);
	qsort(all.v, all.n, sizeof *all.v, by_int);
	for (size_t i = 0; i < all.n; i++)
		named(s, r, all.v[i]);
	vec_free(&all);
	strvec_free(&lines);
	vec_free(&mounts);
	vec_free(&by_mount);
	return r;
}

static scan_group *new_group(scan *s, const char *name)
{
	scan_group *g = xcalloc(1, sizeof *g);
	snprintf(g->name, sizeof g->name, "%s", name);
	pthread_mutex_init(&g->problem_mu, NULL);
	pthread_mutex_init(&g->live_mu, NULL);
	pthread_cond_init(&g->d_done, NULL);
	g->s = s;
	g->how = "disk";
	vec_push(&s->groups, g);
	return g;
}

/* group_disks finds each ROOT's disk and profile, groups ROOTs by disk
 * (5.6), and settles the memory budget and the SSD hold (5.7.3, 5.13.7;
 * 17). */
static exit_refusal *group_disks(scan *s)
{
	scan_group *unknown = NULL;
	for (size_t i = 0; i < s->roots.n; i++) {
		scan_root *r = s->roots.v[i];
		scan_group *g = NULL;
		const sim_drive *d = i < s->opt.nsim && sim_drive_ok(&s->opt.sim[i]) ? &s->opt.sim[i] : NULL;
		devstat_source src = {0};
		if (d != NULL) {
			/* A simulated disk is its own disk, whatever it's called. */
			for (size_t k = 0; k < s->groups.n && g == NULL; k++)
				if (s->groups.v[k]->drive.ctx == d->ctx && sim_drive_ok(&s->groups.v[k]->drive))
					g = s->groups.v[k];
			if (g == NULL) {
				devstat_info info = d->info ? d->info(d->ctx) : (devstat_info){0};
				g = new_group(s, info.name);
				g->src = sim_drive_source(d);
				g->drive = *d;
				g->hdd = strcmp(info.medium, "Rotational") == 0;
			}
		} else if (devstat_for_path(r->abs, &src, NULL) == 0) {
			devstat_info info = devstat_source_info(&src);
			for (size_t k = 0; k < s->groups.n && g == NULL; k++)
				if (!sim_drive_ok(&s->groups.v[k]->drive) && devstat_source_ok(&s->groups.v[k]->src) &&
				    strcmp(s->groups.v[k]->name, info.name) == 0)
					g = s->groups.v[k];
			if (g == NULL) {
				g = new_group(s, info.name);
				g->src = src;
				g->hdd = strcmp(info.medium, "Rotational") == 0;
			} else {
				devstat_source_close(&src);
			}
		} else {
			if (unknown == NULL)
				unknown = new_group(s, "unknown");
			g = unknown;
		}
		g->how = "disk";
		if (s->opt.medium_src != NULL) {
			g->hdd = strcmp(s->opt.medium_src, "hdd") == 0;
			g->how = "flag";
		}
		vec_push(&g->roots, r);
		r->group = g;
	}
	bool any_ssd = false;
	for (size_t i = 0; i < s->groups.n; i++) {
		s->groups.v[i]->n = (int)i + 1;
		any_ssd = any_ssd || !s->groups.v[i]->hdd;
	}
	s->budget = s->opt.buffer;
	if (s->budget <= 0)
		s->budget = sysmem_half_available(); /* Q, October 19th: not copy mode's default, which counts free memory */
	if (s->budget <= 0)
		s->budget = 1LL << 30;
	if (any_ssd) {
		s->hold = scan_hold_for(s->budget);
		const scan_hooks *h = scan_hooks_of(s);
		if (h != NULL && h->hold > 0)
			s->hold = h->hold;
		if (s->budget - s->hold < SCAN_MIN_BESIDE) {
			scan_close_disks(s);
			return exit_new(EXIT_HOLD, "--buffer leaves no room for the SSD hold (1 GiB at least); give 1.25G or more");
		}
	}
	return NULL;
}

/* scan_close_disks lets each disk's counters go (a simulated disk's close
 * does nothing). */
void scan_close_disks(scan *s)
{
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		if (g->watch != NULL)
			status_watcher_close(g->watch);
		else
			devstat_source_close(&g->src);
	}
}

/* scan_create_output is the one way the scan opens anything for writing
 * (5.2.9): it checks the path against every scanned tree again, right
 * before it opens it, and creates it exclusively, never through a symlink,
 * mode 0600. The scan never removes a file, its own outputs included.
 * Returns the descriptor, or -1 with err. */
int scan_create_output(scan *s, const char *path, qerr *err)
{
	char *parent = path_dir(path);
	int n = scan_inside(s, parent);
	char real[4096];
	if (n == 0 && realpath(parent, real) != NULL)
		n = scan_inside(s, real);
	free(parent);
	if (n > 0)
		return qerr_set(err, 0, "it would be inside root %d", n);
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		return qerr_sys(err, errno, "open", path);
	return fd;
}

/* The error file's opener: scan_create_output too. */
static int err_opener(const char *path, void *ctx, qerr *err) { return scan_create_output(ctx, path, err); }

/* create_outputs creates the dup log and the mask-stats file now, before
 * anything is read, so a scan of hours can't find at the end that it can't
 * write them (5.4.4); they stay empty until the scan ends or stops. The
 * error file is made at the first error, through scan_create_output too. */
static exit_refusal *create_outputs(scan *s)
{
	struct {
		const char *flag, *path;
		scan_output **dst;
	} outs[] = {{"--duplog", s->opt.duplog, &s->duplog}, {"--create-mask-stats", s->opt.mask_stats, &s->stats}};
	for (size_t i = 0; i < QC_LEN(outs); i++) {
		if (outs[i].path == NULL)
			continue;
		qerr err = {0};
		int fd = scan_create_output(s, outs[i].path, &err);
		if (fd < 0) {
			scan_close_outputs(s);
			scan_close_disks(s);
			char buf[128];
			return exit_new(EXIT_CREATE, "%s can't be created: %s", outs[i].flag, scan_why(&err, buf));
		}
		scan_output *o = xcalloc(1, sizeof *o);
		o->path = xstrdup(outs[i].path);
		o->fd = fd;
		*outs[i].dst = o;
	}
	/* newErrLog: copy mode's convention (5.18.1), created at the first error
	 * through scan_create_output, so it's checked against every tree again
	 * and never written through a symlink. */
	s->errs = errlog_new(s->err_path, s->opt.args, s->opt.nargs, s->opt.started);
	errlog_set_opener(s->errs, err_opener, s);
	return NULL;
}

void scan_close_outputs(scan *s)
{
	scan_output *outs[] = {s->duplog, s->stats};
	for (size_t i = 0; i < QC_LEN(outs); i++)
		if (outs[i] != NULL && outs[i]->fd >= 0) {
			close(outs[i]->fd);
			outs[i]->fd = -1;
		}
}

scan *scan_new(const scan_options *o); /* scan.c */

scan *scan_prepare(const scan_options *o, exit_refusal **refusal)
{
	if (refusal)
		*refusal = NULL;
	scan *s = scan_new(o);
	const char *flag = s->opt.mode == SCAN_STUDY ? "--mask-study" : s->opt.mode == SCAN_RECORD ? "--record-hashes" : "--scan";
	exit_refusal *r = NULL;
	if (s->opt.nroots == 0)
		r = exit_new(EXIT_USAGE, "%s needs at least one folder", flag);
	if (r == NULL)
		r = check_roots(s);
	if (r == NULL)
		r = check_outputs(s);
	if (r == NULL)
		r = s->opt.mode == SCAN_RECORD ? scan_record_volumes(s) : check_atime(s);
	if (r == NULL)
		r = group_disks(s);
	if (r == NULL)
		r = create_outputs(s);
	if (r != NULL) {
		if (refusal)
			*refusal = r;
		else
			exit_refusal_free(r);
		scan_free(s);
		return NULL;
	}
	scan_ready(s);
	return s;
}
