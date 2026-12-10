/* snapshot.c: the scan as copy mode's full-screen display draws it. */
#include "scan/internal.h"

#include "ui/ui.h"

/* scan_counted adds n bytes just read of r's file to the meters. */
void scan_counted(scan *s, scan_group *g, scan_reading *r, int64_t n)
{
	int64_t now = mono_ns();
	atomic_fetch_add(&g->bytes_read, n);
	atomic_fetch_add(&s->c.bytes_read, n);
	rate_meter_add(g->meter, n, now);
	rate_meter_add(s->meter, n, now);
	atomic_fetch_add(&r->read, n);
	if (r->meter != NULL)
		rate_meter_add(r->meter, n, now);
}

void scan_active_add(scan *s, scan_reading *r)
{
	r->started = mono_ns();
	r->meter = rate_new(r->started);
	pthread_mutex_lock(&s->active_mu);
	r->active_ix = s->active.n;
	vec_push(&s->active, r);
	pthread_mutex_unlock(&s->active_mu);
}

void scan_active_del(scan *s, scan_reading *r)
{
	pthread_mutex_lock(&s->active_mu);
	size_t i = r->active_ix;
	if (i < s->active.n && s->active.v[i] == r) {
		s->active.v[i] = s->active.v[--s->active.n];
		s->active.v[i]->active_ix = i;
		r->active_ix = (size_t)-1;
	}
	pthread_mutex_unlock(&s->active_mu);
}

/* show is how the display names a file: its ROOT's last folder, then the
 * path under it (the terminal may show anything, Q's decision A). */
char *scan_show(scan *s, scan_file *f)
{
	char *p = scan_path_of(s, f->open);
	const char *abs = f->root->abs;
	size_t n = strlen(abs);
	const char *rel = NULL;
	if (strcmp(p, abs) == 0)
		rel = ".";
	else if (strncmp(p, abs, n) == 0 && (p[n] == '/' || (n == 1 && abs[0] == '/')))
		rel = p + n + (p[n] == '/');
	if (rel == NULL)
		return p;
	char *base = path_base(abs);
	char *out = path_join(base, rel);
	free(base);
	free(p);
	return out;
}

static char *extra_mem(scan *s)
{
	sbuf b = {0};
	sb_printf(&b, "memory %s of %s", ui_bytes(scan_mem_now(s)).s, ui_bytes(s->budget - s->hold).s);
	if (s->hold > 0)
		sb_printf(&b, "; hold %s of %s", ui_bytes(atomic_load(&s->held)).s, ui_bytes(s->hold).s);
	return sb_take(&b);
}

/* extra_lines are the scan's own figures, under the totals. */
static void extra_lines(scan *s, strvec *out)
{
	char *mem = extra_mem(s);
	char *l;
	switch (s->opt.mode) {
	case SCAN_FULL:
		l = xasprintf("%s chunks, %s distinct; %s", ui_count(atomic_load(&s->c.chunks)).s,
		              ui_count(atomic_load(&s->idx->distinct)).s, mem);
		break;
	case SCAN_STUDY:
		l = xasprintf("%d mask candidates over every byte; %s", SCAN_CANDIDATES, mem);
		break;
	default:
		l = xstrdup(mem);
		break;
	}
	strvec_push(out, l);
	free(l);
	free(mem);
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		if (!g->hdd)
			continue;
		sbuf b = {0};
		sb_printf(&b, "disk %d (hdd): %s stalls, %s files deferred, %s in more than one extent", g->n,
		          ui_count(atomic_load(&g->stalls)).s, ui_count(atomic_load(&g->deferred)).s,
		          ui_count(atomic_load(&g->fragmented)).s);
		if (atomic_load(&g->sweeping) && s->opt.mode == SCAN_FULL) {
			/* v8: Chk-PHTE's chunks average about 64 KiB (FastCDC's 74,800). */
			int64_t by = atomic_load(&g->bytes_found);
			sb_printf(&b, "; index estimate %s-%s for %s", ui_bytes(by / 65536 * 48).s, ui_bytes(by / 16384 * 48).s,
			          ui_bytes(by).s);
		}
		strvec_push(out, sb_str(&b));
		sb_free(&b);
	}
	int r = scan_stopped(s);
	if (r != STOP_NONE) {
		l = xasprintf("stopping (%s): what was counted will be written, marked partial",
		              r == STOP_INTERRUPT ? "Ctrl-C" : scan_stop_word(r));
		strvec_push(out, l);
		free(l);
	}
}

void scan_snapshot(scan *s, status_snapshot *sn)
{
	int64_t now = mono_ns();
	static const char *const modes[] = {"scan", "files-only", "study", "record"};
	sn->now = now;
	sn->start = s->started;
	status_set(&sn->mode, modes[s->opt.mode]);
	sn->scanning = !scan_all_walked(s);
	int64_t uniq = 0;
	if (s->opt.mode == SCAN_FILES_ONLY && atomic_load(&s->walk_done)) {
		size_t n = ft_len(s->ft);
		for (size_t i = 0; i < n; i++)
			if (atomic_load(&ft_get(s->ft, (uint32_t)i)->state) == ST_UNIQUE)
				uniq++;
	}
	sn->files_total = atomic_load(&s->c.inodes);
	sn->files_done = atomic_load(&s->c.applied);
	sn->files_skipped = uniq;
	sn->files_failed = atomic_load(&s->c.unreadable) + atomic_load(&s->c.changed);
	sn->bytes_total = atomic_load(&s->c.bytes_found) - atomic_load(&s->c.bytes_skipped);
	sn->bytes_done = atomic_load(&s->c.bytes_read);
	sn->bytes_skipped = atomic_load(&s->c.bytes_skipped);
	sn->rate_ok = rate_meter_rate(s->meter, now, &sn->rate);
	sn->rate_settled = rate_meter_settled(s->meter);
	rate_meter_average(s->meter, now, &sn->avg);
	sn->peak = QC_MAX(status_peak_get(&s->peak), QC_MAX(sn->rate, sn->avg));
	sn->idle = rate_meter_idle(s->meter, now);
	sn->done = atomic_load(&s->finished);
	sn->canceled = scan_stopped(s) != STOP_NONE;
	sn->errors = errlog_count(s->errs);
	status_set(&sn->error_file, errlog_path(s->errs));
	char *last = errlog_last(s->errs);
	status_set(&sn->last_error, last);
	free(last);
	/* v8: the first SSD on the healthy reader gives the v8 lines and its
	 * files, oldest-opened first; the first SSD fallen back to the
	 * dispatcher gives its lanes and tuners. */
	scan_group *ssd = NULL, *healthy = NULL;
	bool hdd = false;
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		if (!g->hdd && healthy == NULL && healthy_view(s, g, now, &sn->v8, &sn->active))
			healthy = g;
		else if (g->d != NULL && g->d_started && ssd == NULL)
			ssd = g;
		hdd = hdd || g->hdd;
		if (g->watch != NULL) {
			status_device_view v = status_watcher_view(g->watch);
			vec_push(&sn->devices, v);
		}
		char *p = scan_group_problem(g);
		if (p[0] != 0 && status_str(sn->src_problem)[0] == 0)
			status_set(&sn->src_problem, p);
		free(p);
	}
	if (ssd != NULL) {
		dispatch_stats ds;
		dispatch_get_stats(ssd->d, now, &ds);
		sn->tuner = ds.tuner;
		sn->slow_tuner = ds.slow_tuner;
		sn->queue = ds.queue;
		status_set(&sn->queue_how, ds.queue_how);
		sn->slow_lane = ds.slow_lane;
		sn->in_fly = ds.in_fly;
		sn->in_slow = ds.in_slow;
		sn->in_try = ds.in_try;
		sn->in_probe = ds.in_probe;
		sn->reserve = ds.reserve;
		sn->filling = ds.filling;
		sn->probed = ds.probed;
		sn->probed_fresh = ds.probed_fresh;
		sn->sweep = ds.sweep;
		sn->sweep_done = ds.sweep_done;
		sn->sweep_of = ds.sweep_of;
		status_set(&sn->chunk_how, ds.chunk_how);
		sn->reading = ds.reading;
		sn->stuck = ds.stuck;
		sn->peak_stuck = ds.peak_stuck;
		sn->quarantined = ds.quarantined;
		sn->chunk = ds.chunk;
	} else if (hdd) {
		status_set(&sn->phase, "disk order");
		for (size_t i = 0; i < s->groups.n; i++) {
			scan_group *g = s->groups.v[i];
			if (atomic_load(&g->deferred) > 0 && atomic_load(&g->walked))
				status_set(&sn->phase, "disk order, then the deferred files");
		}
	}
	if (healthy != NULL)
		sn->reading += sn->v8.actual;
	pthread_mutex_lock(&s->active_mu);
	for (size_t i = 0; i < s->active.n; i++) {
		scan_reading *r = s->active.v[i];
		if (healthy != NULL && r->f->group == healthy)
			continue; /* listed by the healthy reader, in its order */
		status_active a = {0};
		char *sh = scan_show(s, r->f);
		status_set(&a.show, sh);
		free(sh);
		a.size = r->f->m.size;
		a.done = atomic_load(&r->read);
		a.age = now - r->started;
		if (r->meter != NULL)
			a.rate_ok = rate_meter_rate(r->meter, now, &a.rate);
		pthread_mutex_lock(&r->mu);
		a.reading = r->inflight > 0;
		pthread_mutex_unlock(&r->mu);
		dispatch_file *dp = r->f->dp;
		if (dp != NULL) {
			a.reading = dispatch_file_reading(dp);
			a.quarantined = dispatch_file_quarantined(dp);
			a.recovered = dispatch_file_recovered(dp);
			a.slow_lane = dispatch_file_in_slow_lane(dp);
		}
		if (ssd == NULL)
			sn->reading += a.reading;
		vec_push(&sn->active, a);
	}
	pthread_mutex_unlock(&s->active_mu);
	extra_lines(s, &sn->extra);
}
