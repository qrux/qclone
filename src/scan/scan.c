/* scan.c: a scan's making and unmaking. See scan.h for what a scan is. */
#include "scan/internal.h"

#include <unistd.h>

static char *dup_or_null(const char *s) { return s != NULL && s[0] != 0 ? xstrdup(s) : NULL; }

static char **dup_strs(char *const *v, size_t n)
{
	char **out = xcalloc(n + 1, sizeof *out);
	for (size_t i = 0; i < n; i++)
		out[i] = xstrdup(v[i] ? v[i] : "");
	return out;
}

static void free_strs(char *const *v, size_t n)
{
	if (v == NULL)
		return;
	for (size_t i = 0; i < n; i++)
		free(v[i]);
	free((void *)v);
}

static void empty_id_once(void) { scan_content_id(0, NULL, scan_empty_id); }

/* scan_new is a scan with its options copied and its locks made, before any
 * check (scan_prepare). */
scan *scan_new(const scan_options *o)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, empty_id_once);
	scan *s = xcalloc(1, sizeof *s);
	s->opt = *o;
	s->opt.roots = dup_strs(o->roots, o->nroots);
	s->opt.args = dup_strs(o->args, o->nargs);
	s->opt.duplog = dup_or_null(o->duplog);
	s->opt.mask_stats = dup_or_null(o->mask_stats);
	s->opt.errors = dup_or_null(o->errors);
	s->opt.version = xstrdup(o->version ? o->version : "");
	s->opt.medium_src = dup_or_null(o->medium_src);
	if (o->nsim > 0) {
		sim_drive *d = xcalloc(o->nsim, sizeof *d);
		memcpy(d, o->sim, o->nsim * sizeof *d);
		s->opt.sim = d;
	}
	s->fsys = o->fs != NULL ? *o->fs : scan_os();
	if (s->fsys.get_xattr == NULL)
		s->fsys.get_xattr = scan_os().get_xattr;
	s->verb = o->mode == SCAN_STUDY ? "study" : "scan";
	s->ft = xcalloc(1, sizeof *s->ft);
	pthread_mutex_init(&s->ft->mu, NULL);
	pthread_mutex_init(&s->files_mu, NULL);
	pthread_mutex_init(&s->paths_mu, NULL);
	pthread_mutex_init(&s->active_mu, NULL);
	pthread_mutex_init(&s->term_mu, NULL);
	for (int i = 0; i < 256; i++)
		pthread_mutex_init(&s->run_locks[i], NULL);
	pthread_rwlock_init(&s->apply_mu, NULL);
	stop_init(&s->stop);
	kmap_init(&s->by_inode);
	kmap_init(&s->exts);
	return s;
}

static void free_output(scan_output *o)
{
	if (o == NULL)
		return;
	if (o->fd >= 0)
		close(o->fd);
	free(o->path);
	free(o);
}

void scan_free(scan *s)
{
	if (s == NULL)
		return;
	/* Readers a second Ctrl-C stopped waiting for: they end once their reads
	 * are back (the stop token is cancelled). */
	stop_cancel(&s->stop);
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		if (g->d_started && !g->d_joined) {
			pthread_join(g->d_thread, NULL);
			g->d_joined = true;
		}
	}
	/* The healthy readers first (v8): stopping one finishes its files. */
	for (size_t i = 0; i < s->groups.n; i++)
		healthy_free(s->groups.v[i]);
	/* Then the files the dispatchers never started: freeing one gives back
	 * what it held, which pokes every dispatcher. */
	for (size_t i = 0; i < s->groups.n; i++)
		ssd_free_group(s->groups.v[i]);
	for (size_t i = 0; i < s->groups.n; i++) {
		dispatch_free(s->groups.v[i]->d);
		s->groups.v[i]->d = NULL;
	}
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		if (g->watch != NULL)
			status_watcher_free(g->watch);
		else
			devstat_source_close(&g->src);
		rate_meter_free(g->meter);
		vec_free(&g->roots);
		vec_free(&g->files);
		free(g->problem);
		pthread_mutex_destroy(&g->problem_mu);
		pthread_mutex_destroy(&g->live_mu);
		pthread_cond_destroy(&g->d_done);
		free(g);
	}
	vec_free(&s->groups);
	size_t n = ft_len(s->ft);
	for (size_t i = 0; i < n; i++) {
		scan_file *f = ft_get(s->ft, (uint32_t)i);
		vec_free(&f->runs);
		vec_free(&f->extents);
		free(f);
	}
	for (size_t i = 0; i < QC_LEN(s->ft->blocks); i++)
		free((void *)atomic_load(&s->ft->blocks[i]));
	pthread_mutex_destroy(&s->ft->mu);
	free(s->ft);
	for (size_t i = 0; i < s->paths.n; i++)
		free(s->paths.v[i].name);
	vec_free(&s->paths);
	for (size_t i = 0; i < s->dirs.n; i++)
		free(s->dirs.v[i].name);
	vec_free(&s->dirs);
	kmap_free(&s->by_inode);
	kmap_free(&s->exts);
	strvec_free(&s->ext_names);
	index_free(s->idx);
	scan_free_study(s);
	for (size_t i = 0; i < s->roots.n; i++) {
		free(s->roots.v[i]->arg);
		free(s->roots.v[i]->abs);
		free(s->roots.v[i]);
	}
	vec_free(&s->roots);
	free_output(s->duplog);
	free_output(s->stats);
	errlog_free(s->errs);
	free(s->err_path);
	qac_key_free(s->key);
	rate_meter_free(s->meter);
	vec_free(&s->active);
	free_strs(s->opt.roots, s->opt.nroots);
	free_strs(s->opt.args, s->opt.nargs);
	free((void *)s->opt.duplog);
	free((void *)s->opt.mask_stats);
	free((void *)s->opt.errors);
	free((void *)s->opt.version);
	free((void *)s->opt.medium_src);
	free((void *)s->opt.sim);
	pthread_mutex_destroy(&s->files_mu);
	pthread_mutex_destroy(&s->paths_mu);
	pthread_mutex_destroy(&s->active_mu);
	pthread_mutex_destroy(&s->term_mu);
	for (int i = 0; i < 256; i++)
		pthread_mutex_destroy(&s->run_locks[i]);
	pthread_rwlock_destroy(&s->apply_mu);
	stop_destroy(&s->stop);
	if (s->rk != NULL) {
		hashrec_keys_wipe(s->rk);
		free(s->rk);
	}
	free(s);
}
