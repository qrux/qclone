/* run.c: a prepared scan's run: every disk group read at the same time
 * (5.6), the control loop (5.7.2), the memory budget (5.13.8), stopping
 * (5.18.5-6) and the exit status (5.20). */
#include "scan/internal.h"

#include "status/status.h"

#include <stdlib.h>

const char *scan_stop_word(int reason)
{
	switch (reason) {
	case STOP_INTERRUPT:
		return "interrupt";
	case STOP_MEMORY:
		return "memory";
	}
	return "";
}

/* scan_stop stops the scan cleanly (5.18.5-6): nothing more is read, reads
 * in flight finish, and what was counted is written, marked partial. The
 * first reason given stays. */
void scan_stop(scan *s, const char *reason)
{
	int r = strcmp(reason, "memory") == 0 ? STOP_MEMORY : STOP_INTERRUPT;
	int none = STOP_NONE;
	if (atomic_compare_exchange_strong(&s->stop_reason, &none, r))
		stop_cancel(&s->stop);
}

/* scan_abandon is a second Ctrl-C: reads still in flight aren't waited
 * for. */
void scan_abandon(scan *s) { atomic_store(&s->abandoned, true); }

/* What a file, a path and a folder take, for the budget. */
#define FILE_REC_BYTES ((int64_t)sizeof(scan_file) + 16)
#define PATH_REC_BYTES ((int64_t)sizeof(scan_path_rec))
#define DIR_REC_BYTES ((int64_t)sizeof(scan_dir_rec))

/* scan_mem_now is what the index and the tables take now (5.13): the budget
 * less the hold is what they may take. */
int64_t scan_mem_now(scan *s)
{
	int64_t m = 0;
	if (s->idx != NULL)
		m += atomic_load(&s->idx->bytes);
	for (int i = 0; i < SCAN_CANDIDATES; i++)
		if (s->study_idx[i] != NULL)
			m += atomic_load(&s->study_idx[i]->bytes);
	m += (int64_t)ft_len(s->ft) * FILE_REC_BYTES;
	pthread_mutex_lock(&s->paths_mu);
	m += (int64_t)s->paths.n * PATH_REC_BYTES + (int64_t)s->dirs.n * DIR_REC_BYTES;
	pthread_mutex_unlock(&s->paths_mu);
	m += atomic_load(&s->names_bytes) + atomic_load(&s->runs_added) * 16 + atomic_load(&s->set_bytes);
	return m;
}

/* scan_check_memory stops the scan at its budget (5.13.8): no spilling. */
void scan_check_memory(scan *s)
{
	int64_t m = scan_mem_now(s);
	int64_t p = atomic_load(&s->mem_peak);
	while (m > p && !atomic_compare_exchange_weak(&s->mem_peak, &p, m)) {
	}
	if (m > s->budget - s->hold && scan_stopped(s) == STOP_NONE)
		scan_stop(s, "memory");
}

/* scan_all_walked: each group's walk got to its end. */
bool scan_all_walked(scan *s)
{
	for (size_t i = 0; i < s->groups.n; i++)
		if (!atomic_load(&s->groups.v[i]->walk_complete))
			return false;
	return true;
}

/* scan_found takes a file the walk found: an empty one is done at once (it
 * isn't read), a spinning disk's waits for the walk's end. It says whether
 * the file is to be read now. */
bool scan_found(scan *s, scan_file *f, bool hdd)
{
	if (f->m.size == 0) {
		if (s->opt.mode == SCAN_RECORD) {
			scan_record_empty(s, f); /* opened, checked and recorded, not read */
			return false;
		}
		memcpy(f->cid, scan_empty_id, 16);
		atomic_store(&f->state, ST_DONE);
		scan_applied(s);
		if (s->opt.mode == SCAN_STUDY)
			scan_study_empty(s);
		return false;
	}
	if (hdd) {
		vec_push(&f->group->files, f);
		return false;
	}
	return true;
}

/* --- reading every group ------------------------------------------------------ */

static void found_hdd(scan *s, scan_file *f, void *arg) { scan_found(s, f, true); }

/* Each ROOT walked to its end, then read in disk order. */
static void done_hdd(scan *s, scan_group *g, scan_root *r, void *arg)
{
	scan_read_hdd(s, g, g->files.v, g->files.n);
	g->files.n = 0;
}

static void found_ssd(scan *s, scan_file *f, void *arg)
{
	if (scan_found(s, f, false))
		ssd_push(s, f);
}

/* Reading starts while the walk goes on; the next ROOT's walk waits until
 * this one's files are all read. */
static void done_ssd(scan *s, scan_group *g, scan_root *r, void *arg) { ssd_idle(s, g); }

typedef struct {
	scan *s;
	scan_group *g;
} group_arg;

static void *read_group(void *arg)
{
	scan *s = ((group_arg *)arg)->s;
	scan_group *g = ((group_arg *)arg)->g;
	if (g->hdd) {
		scan_walk_group(s, g, found_hdd, done_hdd, NULL);
		return NULL;
	}
	ssd_start(s, g);
	scan_walk_group(s, g, found_ssd, done_ssd, NULL);
	ssd_finish(s, g);
	return NULL;
}

static void read_files_only(scan *s);

/* read runs every disk group at the same time, each reading its ROOTs one
 * after another (5.6), and returns once all have stopped. */
static void read_all(scan *s)
{
	if (s->opt.mode == SCAN_FILES_ONLY) {
		read_files_only(s);
		return;
	}
	size_t n = s->groups.n;
	pthread_t *t = xcalloc(n, sizeof *t);
	group_arg *a = xcalloc(n, sizeof *a);
	for (size_t i = 0; i < n; i++) {
		a[i] = (group_arg){s, s->groups.v[i]};
		t[i] = thread_start(read_group, &a[i]);
	}
	for (size_t i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	free(t);
	free(a);
	atomic_store(&s->walk_done, scan_all_walked(s));
}

static void found_fo(scan *s, scan_file *f, void *arg)
{
	if (f->m.size == 0) {
		scan_found(s, f, false);
		return;
	}
	vec_push(&f->group->files, f);
}

static void *walk_fo(void *arg)
{
	group_arg *a = arg;
	scan_walk_group(a->s, a->g, found_fo, NULL, NULL);
	return NULL;
}

typedef struct {
	scan *s;
	scan_group *g;
	u64map *by_size;
} fo_arg;

static void *read_fo(void *arg)
{
	fo_arg *a = arg;
	scan *s = a->s;
	scan_group *g = a->g;
	/* ROOT by ROOT, as in a full scan (5.6.1). */
	size_t nr = g->roots.n;
	VEC(scan_file *) *by_root = xcalloc(nr, sizeof *by_root);
	for (size_t i = 0; i < g->files.n; i++) {
		scan_file *f = g->files.v[i];
		bool found;
		intptr_t c = (intptr_t)u64map_get(a->by_size, (uint64_t)f->m.size, &found);
		if (c == 1) {
			atomic_store(&f->state, ST_UNIQUE);
			atomic_fetch_add(&s->c.bytes_skipped, f->m.size);
			continue;
		}
		for (size_t k = 0; k < nr; k++)
			if (g->roots.v[k] == f->root) {
				vec_push(&by_root[k], f);
				break;
			}
	}
	if (g->hdd) {
		for (size_t k = 0; k < nr; k++) {
			bool stop = false;
			for (size_t i = 0; i < by_root[k].n; i++) {
				if (scan_ctx_done(s)) {
					stop = true;
					break;
				}
				scan_file *f = by_root[k].v[i];
				char *p = scan_path_of(s, f->open);
				scan_look_extents(s, f, p);
				free(p);
			}
			if (stop)
				break;
			scan_read_hdd(s, g, by_root[k].v, by_root[k].n);
		}
	} else {
		ssd_start(s, g);
		for (size_t k = 0; k < nr; k++) {
			for (size_t i = 0; i < by_root[k].n; i++)
				ssd_push(s, by_root[k].v[i]);
			ssd_idle(s, g);
		}
		ssd_finish(s, g);
	}
	for (size_t k = 0; k < nr; k++)
		vec_free(&by_root[k]);
	free(by_root);
	return NULL;
}

/* read_files_only walks everything first, then reads only the files whose
 * size another file shares (5.12.2). */
static void read_files_only(scan *s)
{
	size_t n = s->groups.n;
	pthread_t *t = xcalloc(n, sizeof *t);
	group_arg *a = xcalloc(n, sizeof *a);
	for (size_t i = 0; i < n; i++) {
		a[i] = (group_arg){s, s->groups.v[i]};
		t[i] = thread_start(walk_fo, &a[i]);
	}
	for (size_t i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	atomic_store(&s->walk_done, scan_all_walked(s));
	if (!atomic_load(&s->walk_done)) { /* stopped during the walk: nothing read */
		free(t);
		free(a);
		return;
	}
	u64map by_size;
	u64map_init(&by_size);
	for (size_t i = 0; i < n; i++) {
		scan_group *g = s->groups.v[i];
		for (size_t k = 0; k < g->files.n; k++) {
			uint64_t key = (uint64_t)g->files.v[k]->m.size;
			bool found;
			intptr_t c = (intptr_t)u64map_get(&by_size, key, &found);
			u64map_put(&by_size, key, (void *)(c + 1));
		}
	}
	fo_arg *fa = xcalloc(n, sizeof *fa);
	for (size_t i = 0; i < n; i++) {
		fa[i] = (fo_arg){s, s->groups.v[i], &by_size};
		t[i] = thread_start(read_fo, &fa[i]);
	}
	for (size_t i = 0; i < n; i++)
		pthread_join(t[i], NULL);
	u64map_free(&by_size);
	free(fa);
	free(t);
	free(a);
}

/* scan_code is the scan's exit status (5.20). */
int scan_code(scan *s)
{
	switch (scan_stopped(s)) {
	case STOP_INTERRUPT:
		return EXIT_STOPPED;
	case STOP_MEMORY:
		return EXIT_MEMORY;
	}
	if (errlog_count(s->errs) > 0)
		return EXIT_ERRORS;
	return EXIT_OK;
}

/* scan_log_panic puts a crash's text in the error file, which is kept. */
void scan_log_panic(scan *s, const char *msg)
{
	errlog_log(s->errs, "panic", "qclone", msg);
	errlog_close(s->errs);
}

/* --- the control loop ----------------------------------------------------------- */

/* near_end: under 10 s of reading left on g, too little to measure by. */
static bool near_end(scan_group *g, int64_t now)
{
	if (!atomic_load(&g->walked))
		return false;
	int64_t left = atomic_load(&g->bytes_found) - atomic_load(&g->bytes_read);
	double r;
	return rate_meter_rate(g->meter, now, &r) && (double)left < r * 10;
}

typedef struct {
	scan *s;
	stoptok quit;
	pthread_t t;
} control;

static void *control_loop(void *arg)
{
	control *c = arg;
	scan *s = c->s;
	int64_t polled = 0;
	bool first = true;
	while (!stop_sleep(&c->quit, 20 * NS_MS)) {
		int64_t now = mono_ns();
		if (first || now - polled >= NS_S) { /* the disks' own counters (5.7.2) */
			first = false;
			polled = now;
			scan_poll_disks(s, now);
			double r;
			if (rate_meter_rate(s->meter, now, &r))
				status_peak_see(&s->peak, r);
		}
		for (size_t i = 0; i < s->groups.n; i++) {
			scan_group *g = s->groups.v[i];
			if (g->hdd)
				continue;
			bool ne = near_end(g, now);
			healthy_tick(s, g, now, ne);
			if (g->d != NULL && g->d_started)
				dispatch_tick(g->d, now, ne);
		}
		const scan_hooks *h = scan_hooks_of(s);
		if (h != NULL && h->tick != NULL)
			h->tick(s, h->ctx);
	}
	return NULL;
}

/* control marks stuck reads, measures split reads and steps the tuners of
 * every SSD group's dispatcher every 20 ms, as copy mode's control loop does
 * (5.7.2). */
static control *control_start(scan *s)
{
	control *c = xcalloc(1, sizeof *c);
	c->s = s;
	stop_init(&c->quit);
	c->t = thread_start(control_loop, c);
	return c;
}

static void control_stop(control *c)
{
	stop_cancel(&c->quit);
	pthread_join(c->t, NULL);
	stop_destroy(&c->quit);
	free(c);
}

/* scan_run reads every ROOT, counts, writes the dup log (or the mask-stats
 * file), and shows the summary on the terminal. */
int scan_run(scan *s)
{
	if (s->opt.mode == SCAN_RECORD && s->rk == NULL)
		qc_fatal("--record-hashes ran without the file key");
	scan_no_materialize(); /* dataless files: not downloaded by reading (5.2.7); skipped anyway */
	control *c = control_start(s);
	read_all(s);
	control_stop(c);
	const scan_hooks *h = scan_hooks_of(s);
	if (h != NULL && h->panic)
		qc_fatal("a test hook's panic");
	s->read_end = mono_ns();
	return scan_finish(s);
}

/* The chunker's hash: the option, else QCLONE_CHUNKER=toeplitz, else
 * Goldilocks (v8). */
static qac_hash chunker_hash(const scan_options *o)
{
	if (o->chunker_hash == QAC_GOLDILOCKS || o->chunker_hash == QAC_TOEPLITZ)
		return o->chunker_hash;
	const char *e = getenv("QCLONE_CHUNKER");
	if (e != NULL && strcmp(e, "toeplitz") == 0)
		return QAC_TOEPLITZ;
	return QAC_GOLDILOCKS;
}

/* scan_bounds_header puts the run's bounds, computed now, in the log's
 * header (v8: open files, the hold, resident memory; nothing grows with the
 * number of files but the index, which the budget caps). The healthy
 * reader's pool is open-file cap x 8 reads + workers, of the read size. */
void scan_bounds_header(scan *s, int ssds)
{
	int w = scan_workers(s);
	int cap = QC_MIN(256, QC_MAX(4 * w, 64));
	int64_t rs = s->opt.chunk > 0 ? s->opt.chunk : (512 << 10);
	int64_t pool = (int64_t)(cap * 8 + w) * rs;
	int64_t bound = s->budget + (int64_t)ssds * pool + SCAN_MIN_BESIDE;
	char *l = xasprintf("bounds: %d workers; per SSD, open files %d and hold %lld bytes (%d x 8 reads + %d, "
	                    "of %lld bytes); resident memory bound %lld bytes (the budget %lld + the holds + 256 MiB)",
	                    w, cap, (long long)pool, cap, w, (long long)rs, (long long)bound, (long long)s->budget);
	errlog_header_line(s->errs, l);
	free(l);
}

/* scan_ready makes what the run and the display need, at the end of
 * prepare: the chunker's key, the index, the meters, the dispatchers, the
 * disks' watchers. */
void scan_ready(scan *s)
{
	s->started = mono_ns();
	s->meter = rate_new(s->started);
	/* One fresh key per run (v8 Behavior 8), never written anywhere. */
	s->hash = chunker_hash(&s->opt);
	s->params = qac_params_default();
	uint8_t key[QAC_KEY_BYTES];
	const scan_hooks *h = scan_hooks_of(s);
	if (h != NULL && h->key != NULL)
		memcpy(key, h->key, sizeof key);
	else
		qac_random_key(key);
	s->key = qac_key_new(s->hash, key, QAC_KERNEL_AUTO);
	volatile uint8_t *v = key;
	for (size_t i = 0; i < sizeof key; i++)
		v[i] = 0;
	if (s->key == NULL)
		qc_fatal("the chunker's key couldn't be made");
	switch (s->opt.mode) {
	case SCAN_FULL:
		s->idx = index_new();
		break;
	case SCAN_STUDY:
		scan_init_study(s);
		break;
	case SCAN_FILES_ONLY:
	case SCAN_RECORD:
		break;
	}
	int ssds = 0;
	for (size_t i = 0; i < s->groups.n; i++) {
		scan_group *g = s->groups.v[i];
		g->meter = rate_new(s->started);
		if (!g->hdd) {
			scan_new_dispatcher(s, g);
			healthy_init(s, g);
			ssds++;
		}
		if (devstat_source_ok(&g->src))
			g->watch = status_watcher_new("source", g->src);
	}
	scan_bounds_header(s, ssds);
}

/* scan_error_file creates the error file now and returns it (for the crash
 * output, when the user named one). */
int scan_error_file(scan *s, qerr *err) { return errlog_open_now(s->errs, err); }
