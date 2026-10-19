/* ssdread.c: see ssdread.h.
 *
 * One mutex guards all of the reader's state; reads, opens and the
 * consumer run outside it. A read finishing, a buffer coming back, a file
 * opened or queued each makes room for about one more read, so each wakes
 * one reader (a broadcast to all of them at every event, tens of thousands
 * a second, cost more CPU than the chunking); a change of target, a file
 * finishing, a stop or the end wake them all. Reader threads (as many as the target can reach)
 * pick the next thing to do under the lock by the order in ssdread.h, do it
 * unlocked, and come back. Workers take files from the ready list. A watch
 * thread looks for stalls and slow reads.
 *
 * The pool's accounting: `reserved` counts open files that need a head read
 * (no read outstanding or waiting at the cursor, bytes left). A head read
 * may always take a buffer; anything else (a window's extension, opening a
 * file, which brings a new reservation) only while free buffers outnumber
 * the reservations. So free >= reserved always holds, and every open file
 * can always take its next step. */
#include "ssdread/ssdread.h"

#include <fcntl.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

enum { SL_FLY = 1, SL_DONE = 2 };

typedef struct {
	uint64_t off;
	uint32_t len, got;
	int buf;
	uint8_t state;
	bool failed, slow_told;
	int64_t issued;
	qerr err;
} slot;

enum { F_QUEUED, F_OPENING, F_OPEN, F_ENDING, F_FINISHED };

typedef struct rfile rfile;
struct rfile {
	void *file;
	uint64_t size, seq;
	int fd;
	int state;
	ssr_end end;
	qerr err;
	uint64_t cursor, next_req;
	slot *slots; /* ring of `window` */
	int first, n;
	bool in_worker, ready_queued, stall_told;
	int64_t opened, moved;
	rfile *prev_open, *next_open; /* the open list, oldest-opened first */
	rfile *next;                  /* the queue, or the ready list */
};

struct ssdread {
	ssdread_opts o;
	pthread_mutex_t m;
	pthread_cond_t c_read, c_work, c_done;
	pthread_t *readers, *workers, watcher;
	int nreaders;

	uint8_t *pool_mem;
	int *free_stack, nfree;
	int reserved;

	rfile *q_head, *q_tail; /* queued, not yet opened */
	uint64_t nqueued, seq;
	bool q_closed, quit;
	atomic_bool stopped;
	atomic_bool no_watch;
	rfile *open_head, *open_tail;
	int open, open_peak;
	rfile *ready_head, *ready_tail;

	int target, active;
	int busy_workers; /* workers holding a file right now */
	uint64_t unfinished;
	ssr_short shortfall, shortfall_seen;
	bool shortfall_flag;
	int64_t stalls, busy_ns;
	int stalled_now;
	uint64_t bytes_read, files_done, files_failed;
};

const char *ssdread_short_name(ssr_short s)
{
	switch (s) {
	case SSR_SHORT_NONE:
		return "no shortfall";
	case SSR_SHORT_BUFFER:
		return "no free buffer";
	case SSR_SHORT_CAP:
		return "open-file cap";
	case SSR_SHORT_NOBYTES:
		return "no unread bytes";
	case SSR_SHORT_WORKERS:
		return "workers behind";
	}
	return "?";
}

int ssdread_pcores(void)
{
#if defined(__APPLE__)
	int v = 0;
	size_t len = sizeof v;
	if (sysctlbyname("hw.perflevel0.physicalcpu", &v, &len, NULL, 0) == 0 && v > 0)
		return v;
#endif
	long n = sysconf(_SC_NPROCESSORS_ONLN);
	return n > 0 ? (int)n : 1;
}

/* --- the pool and the reservations (all under r->m) -------------------- */

static uint8_t *buf_of(ssdread *r, int b) { return r->pool_mem + (size_t)b * r->o.read_size; }

static bool needs_head(const rfile *f)
{
	return (f->state == F_OPENING || f->state == F_OPEN) && f->n == 0 && f->next_req < f->size;
}

/* Around every change to a file's state or slots: the reservation follows. */
#define RES_BEGIN(f) bool res_before_ = needs_head(f)
#define RES_END(r, f) ((r)->reserved += (int)needs_head(f) - (int)res_before_)

static int spare(const ssdread *r) { return r->nfree - r->reserved; }

static slot *slot_at(rfile *f, int k, int window) { return &f->slots[(f->first + k) % window]; }

/* --- lists --------------------------------------------------------------- */

static void open_append(ssdread *r, rfile *f)
{
	f->prev_open = r->open_tail;
	f->next_open = NULL;
	if (r->open_tail)
		r->open_tail->next_open = f;
	else
		r->open_head = f;
	r->open_tail = f;
}

static void open_remove(ssdread *r, rfile *f)
{
	if (f->prev_open)
		f->prev_open->next_open = f->next_open;
	else
		r->open_head = f->next_open;
	if (f->next_open)
		f->next_open->prev_open = f->prev_open;
	else
		r->open_tail = f->prev_open;
	f->prev_open = f->next_open = NULL;
}

static void ready_push(ssdread *r, rfile *f)
{
	if (f->ready_queued || f->in_worker)
		return;
	f->ready_queued = true;
	f->next = NULL;
	if (r->ready_tail)
		r->ready_tail->next = f;
	else
		r->ready_head = f;
	r->ready_tail = f;
	pthread_cond_signal(&r->c_work);
}

static rfile *ready_pop(ssdread *r)
{
	rfile *f = r->ready_head;
	if (f) {
		r->ready_head = f->next;
		if (!r->ready_head)
			r->ready_tail = NULL;
		f->ready_queued = false;
	}
	return f;
}

/* Takes f off the ready list (a file that ends while waiting for a worker). */
static void ready_remove(ssdread *r, rfile *f)
{
	if (!f->ready_queued)
		return;
	rfile *prev = NULL;
	for (rfile *g = r->ready_head; g; prev = g, g = g->next)
		if (g == f) {
			if (prev)
				prev->next = f->next;
			else
				r->ready_head = f->next;
			if (r->ready_tail == f)
				r->ready_tail = prev;
			break;
		}
	f->ready_queued = false;
}

static rfile *queue_pop(ssdread *r)
{
	rfile *f = r->q_head;
	if (f) {
		r->q_head = f->next;
		if (!r->q_head)
			r->q_tail = NULL;
	}
	return f;
}

/* --- finishing ------------------------------------------------------------ */

typedef VEC(rfile *) rfvec;

/* Ends f now if nothing of it is outstanding: buffers back, descriptor
 * closed, off the open list. The finish callback is the caller's to make
 * once unlocked (it's added to done). */
static void try_finish(ssdread *r, rfile *f, rfvec *done)
{
	if (f->state != F_ENDING || f->in_worker)
		return;
	for (int k = 0; k < f->n; k++)
		if (slot_at(f, k, r->o.window)->state == SL_FLY)
			return;
	ready_remove(r, f);
	for (int k = 0; k < f->n; k++)
		r->free_stack[r->nfree++] = slot_at(f, k, r->o.window)->buf;
	f->n = 0;
	if (f->fd >= 0) {
		close(f->fd);
		f->fd = -1;
	}
	if (f->stall_told)
		r->stalled_now--;
	open_remove(r, f);
	r->open--;
	f->state = F_FINISHED;
	if (f->end == SSR_DONE)
		r->files_done++;
	else
		r->files_failed++;
	vec_push(done, f);
	pthread_cond_broadcast(&r->c_read);
}

/* Moves f to ending (if it isn't already) with how. */
static void end_file(ssdread *r, rfile *f, ssr_end how, const qerr *err, rfvec *done)
{
	if (f->state == F_OPEN || f->state == F_OPENING) {
		RES_BEGIN(f);
		f->state = F_ENDING;
		f->end = how;
		if (err)
			f->err = *err;
		RES_END(r, f);
	}
	try_finish(r, f, done);
}

/* Calls the finish callbacks, unlocked, then counts the files off. */
static void deliver_finished(ssdread *r, rfvec *done)
{
	if (done->n == 0)
		return;
	pthread_mutex_unlock(&r->m);
	for (size_t i = 0; i < done->n; i++) {
		rfile *f = done->v[i];
		bool err = f->end == SSR_FAIL_OPEN || f->end == SSR_FAIL_READ;
		if (r->o.finish)
			r->o.finish(r->o.ctx, f->file, f->end, err ? &f->err : NULL);
		free(f->slots);
		free(f);
	}
	pthread_mutex_lock(&r->m);
	r->unfinished -= done->n;
	done->n = 0;
	pthread_cond_broadcast(&r->c_done);
}

/* --- choosing the next read -------------------------------------------- */

enum { ACT_NONE, ACT_READ, ACT_OPEN };

static bool work_left(ssdread *r)
{
	if (r->q_head || !r->q_closed)
		return true;
	for (rfile *f = r->open_head; f; f = f->next_open)
		if (f->state == F_OPEN && f->next_req < f->size)
			return true;
	return false;
}

/* Which limit stopped the reader from issuing a read just now. Workers are
 * behind only when every one is busy and files are waiting for one; a file
 * whose bytes just came in, with a worker free, is a moment from being
 * taken. */
static ssr_short why_short(ssdread *r)
{
	bool could_extend = false;
	for (rfile *f = r->open_head; f; f = f->next_open)
		if (f->state == F_OPEN && f->n > 0 && f->n < r->o.window && f->next_req < f->size)
			could_extend = true;
	if (r->ready_head && r->busy_workers >= r->o.workers)
		return SSR_SHORT_WORKERS;
	if (r->q_head && r->open >= r->o.open_cap)
		return SSR_SHORT_CAP;
	if (spare(r) < 1 && (could_extend || r->q_head))
		return SSR_SHORT_BUFFER;
	return SSR_SHORT_NOBYTES;
}

/* What a reader should do next; changes nothing (the caller acts). */
static int pick(ssdread *r, rfile **out)
{
	if (atomic_load(&r->stopped) || r->active >= r->target)
		return ACT_NONE;
	/* (i) a head read */
	for (rfile *f = r->open_head; f; f = f->next_open)
		if (f->state == F_OPEN && needs_head(f)) {
			*out = f;
			return ACT_READ;
		}
	bool can_open = r->q_head && r->open < r->o.open_cap && spare(r) >= 1;
	/* (ii) more files, while there are fewer than workers */
	if (can_open && r->open < r->o.workers) {
		*out = r->q_head;
		return ACT_OPEN;
	}
	/* (iii) a longer window */
	if (spare(r) >= 1)
		for (rfile *f = r->open_head; f; f = f->next_open)
			if (f->state == F_OPEN && f->n > 0 && f->n < r->o.window && f->next_req < f->size) {
				*out = f;
				return ACT_READ;
			}
	/* (iv) another file */
	if (can_open) {
		*out = r->q_head;
		return ACT_OPEN;
	}
	return ACT_NONE;
}

/* --- the reader threads ---------------------------------------------------- */

static ssize_t do_read(ssdread *r, rfile *f, void *buf, size_t n, uint64_t off, qerr *err)
{
	if (r->o.read)
		return r->o.read(r->o.ctx, f->file, f->fd, buf, n, off, err);
	ssize_t got = pread_full(f->fd, buf, n, (off_t)off);
	if (got < 0)
		({ char et_[128]; qerr_set(err, errno, "read: %s", errno_text(errno, et_)); });
	return got;
}

static void issue_and_read(ssdread *r, rfile *f, rfvec *done)
{
	/* under the lock: take a buffer, add the slot */
	RES_BEGIN(f);
	int b = r->free_stack[--r->nfree];
	slot *s = slot_at(f, f->n, r->o.window);
	uint64_t off = f->next_req;
	size_t len = (size_t)QC_MIN((uint64_t)r->o.read_size, f->size - off);
	*s = (slot){.off = off, .len = (uint32_t)len, .buf = b, .state = SL_FLY, .issued = mono_ns()};
	f->n++;
	f->next_req += len;
	RES_END(r, f);
	r->active++;
	if (r->active >= r->target)
		r->shortfall = SSR_SHORT_NONE;
	pthread_mutex_unlock(&r->m);

	qerr err;
	qerr_clear(&err);
	ssize_t got = -1;
	int64_t start = mono_ns();
	for (int attempt = 1;; attempt++) {
		got = do_read(r, f, buf_of(r, b), len, off, &err);
		if (got >= 0 || attempt >= 3 || atomic_load(&r->stopped))
			break;
		sleep_ns((int64_t)attempt * 250 * NS_MS);
	}
	int64_t end = mono_ns();
	if (got > 0 && r->o.read_done)
		r->o.read_done(r->o.ctx, start, end, (size_t)got);

	pthread_mutex_lock(&r->m);
	r->active--;
	/* the slot's place: reads finish only after the ones before them were
	 * issued, and the cursor only passes finished reads */
	int k = (int)((off - f->cursor) / r->o.read_size);
	s = slot_at(f, k, r->o.window);
	s->state = SL_DONE;
	if (got > 0)
		r->bytes_read += (uint64_t)got;
	pthread_cond_signal(&r->c_read);
	if (got < 0) {
		/* End the file before letting go of the lock: another of its reads
		 * may fail meanwhile and finish it, and f is not ours to touch after
		 * end_file. */
		s->failed = true;
		end_file(r, f, SSR_FAIL_READ, &err, done);
		if (r->o.trouble) {
			pthread_mutex_unlock(&r->m);
			r->o.trouble(r->o.ctx, "a read failed");
			pthread_mutex_lock(&r->m);
		}
		return;
	}
	s->got = (uint32_t)got;
	if ((size_t)got < len) {
		end_file(r, f, SSR_SHORT_READ, NULL, done);
		return;
	}
	if (f->state != F_OPEN) {
		try_finish(r, f, done);
		return;
	}
	if (k == 0)
		ready_push(r, f);
}

static void do_open(ssdread *r, rfile *f, rfvec *done)
{
	{
		RES_BEGIN(f);
		f->state = F_OPENING;
		f->opened = f->moved = mono_ns();
		RES_END(r, f);
	}
	open_append(r, f);
	r->open++;
	if (r->open > r->open_peak)
		r->open_peak = r->open;
	pthread_mutex_unlock(&r->m);

	qerr err;
	qerr_clear(&err);
	int fd = r->o.open ? r->o.open(r->o.ctx, f->file, &err) : -1;

	pthread_mutex_lock(&r->m);
	f->fd = fd;
	if (fd < 0) {
		end_file(r, f, SSR_FAIL_OPEN, &err, done);
		return;
	}
	if (atomic_load(&r->stopped)) {
		end_file(r, f, SSR_STOPPED, NULL, done);
		return;
	}
	{
		RES_BEGIN(f);
		f->state = F_OPEN;
		f->moved = mono_ns();
		RES_END(r, f);
	}
	if (f->size == 0) /* opened, recorded and closed without a read */
		end_file(r, f, SSR_DONE, NULL, done);
	pthread_cond_signal(&r->c_read);
}

static void *reader_main(void *arg)
{
	ssdread *r = arg;
	thread_qos_user_initiated();
	rfvec done = {0};
	pthread_mutex_lock(&r->m);
	while (!r->quit) {
		rfile *f = NULL;
		int act = pick(r, &f);
		if (act == ACT_READ) {
			issue_and_read(r, f, &done);
		} else if (act == ACT_OPEN) {
			queue_pop(r);
			do_open(r, f, &done);
		} else {
			if (!atomic_load(&r->stopped) && r->active < r->target && work_left(r)) {
				r->shortfall = why_short(r);
				r->shortfall_seen = r->shortfall;
				r->shortfall_flag = true;
			} else {
				r->shortfall = SSR_SHORT_NONE;
			}
			if (done.n) {
				deliver_finished(r, &done); /* unlocks: look again after */
				continue;
			}
			pthread_cond_wait(&r->c_read, &r->m);
			continue;
		}
		deliver_finished(r, &done);
	}
	pthread_mutex_unlock(&r->m);
	vec_free(&done);
	return NULL;
}

/* --- the workers ------------------------------------------------------------ */

static void *worker_main(void *arg)
{
	ssdread *r = arg;
	thread_qos_user_initiated();
	rfvec done = {0};
	pthread_mutex_lock(&r->m);
	for (;;) {
		while (!r->ready_head && !r->quit)
			pthread_cond_wait(&r->c_work, &r->m);
		if (r->quit)
			break;
		rfile *f = ready_pop(r);
		f->in_worker = true;
		r->busy_workers++;
		while (f->state == F_OPEN && !atomic_load(&r->stopped) && f->n > 0 &&
		       slot_at(f, 0, r->o.window)->state == SL_DONE) {
			slot *s = slot_at(f, 0, r->o.window);
			uint8_t *b = buf_of(r, s->buf);
			uint32_t len = s->got;
			uint64_t off = s->off;
			pthread_mutex_unlock(&r->m);
			int64_t t0 = mono_ns();
			bool ok = r->o.consume ? r->o.consume(r->o.ctx, f->file, b, len, off) : true;
			int64_t t1 = mono_ns();
			pthread_mutex_lock(&r->m);
			r->busy_ns += t1 - t0;
			RES_BEGIN(f);
			r->free_stack[r->nfree++] = s->buf;
			f->first = (f->first + 1) % r->o.window;
			f->n--;
			f->cursor += len;
			f->moved = t1;
			RES_END(r, f);
			if (f->stall_told) {
				f->stall_told = false;
				r->stalled_now--;
			}
			pthread_cond_signal(&r->c_read);
			if (!ok) {
				f->in_worker = false;
				end_file(r, f, SSR_DROPPED, NULL, &done);
				f = NULL;
				break;
			}
		}
		r->busy_workers--;
		if (f) {
			f->in_worker = false;
			if (f->state == F_OPEN && f->cursor == f->size)
				end_file(r, f, SSR_DONE, NULL, &done);
			else if (atomic_load(&r->stopped) && f->state == F_OPEN)
				end_file(r, f, SSR_STOPPED, NULL, &done);
			else if (f->state == F_ENDING)
				try_finish(r, f, &done);
			else if (f->n > 0 && slot_at(f, 0, r->o.window)->state == SL_DONE)
				ready_push(r, f);
		}
		deliver_finished(r, &done);
	}
	pthread_mutex_unlock(&r->m);
	vec_free(&done);
	return NULL;
}

/* --- the watch: stalls and slow reads ------------------------------------ */

typedef struct {
	void *file; /* the caller's pointer: passed on, never dereferenced here */
	char *name; /* from describe, taken under the lock */
	char *text;
} stall_note;

static char *stall_record(ssdread *r, rfile *f, int64_t now)
{
	sbuf b = {0};
	double pct = f->size ? 100.0 * (double)f->cursor / (double)f->size : 100.0;
	sb_printf(&b, "size %llu, cursor %llu (%.1f%%), still for %.1fs; ", (unsigned long long)f->size,
	          (unsigned long long)f->cursor, pct, (double)(now - f->moved) / 1e9);
	const char *head = "missing";
	if (f->n > 0) {
		slot *s0 = slot_at(f, 0, r->o.window);
		head = s0->state == SL_FLY ? "issued" : "queued";
	}
	sb_printf(&b, "head read %s; reads outstanding:", head);
	int fly = 0;
	for (int k = 0; k < f->n; k++) {
		slot *s = slot_at(f, k, r->o.window);
		if (s->state != SL_FLY)
			continue;
		sb_printf(&b, " %llu+%u (lane fly, age %.1fs)", (unsigned long long)s->off, s->len,
		          (double)(now - s->issued) / 1e9);
		fly++;
	}
	if (!fly)
		sb_add(&b, " none");
	sb_add(&b, "; held:");
	int held = 0;
	for (int k = 0; k < f->n; k++) {
		slot *s = slot_at(f, k, r->o.window);
		if (s->state != SL_DONE)
			continue;
		sb_printf(&b, " %llu-%llu", (unsigned long long)s->off, (unsigned long long)(s->off + s->got));
		held++;
	}
	if (!held)
		sb_add(&b, " none");
	sb_printf(&b, "; next request at %llu; %s", (unsigned long long)f->next_req,
	          f->in_worker ? "a worker has it" : f->ready_queued ? "waiting for a worker" : "no worker");
	return sb_take(&b);
}

static void *watch_main(void *arg)
{
	ssdread *r = arg;
	int64_t tick = QC_MAX(10 * NS_MS, QC_MIN(250 * NS_MS, r->o.stall_ns / 10));
	VEC(stall_note) notes = {0};
	pthread_mutex_lock(&r->m);
	while (!r->quit) {
		cond_wait_ns(&r->c_done, &r->m, tick);
		if (r->quit)
			break;
		int64_t now = mono_ns();
		int nslow = 0;
		for (rfile *f = r->open_head; f; f = f->next_open) {
			if (f->state != F_OPEN)
				continue;
			for (int k = 0; k < f->n; k++) {
				slot *s = slot_at(f, k, r->o.window);
				if (s->state == SL_FLY && !s->slow_told && now - s->issued > r->o.slow_ns) {
					s->slow_told = true;
					nslow++;
				}
			}
			if (!f->stall_told && now - f->moved > r->o.stall_ns && !atomic_load(&r->stopped) &&
			    !atomic_load(&r->no_watch)) {
				f->stall_told = true;
				r->stalled_now++;
				r->stalls++;
				stall_note n = {f->file, r->o.describe ? r->o.describe(r->o.ctx, f->file) : NULL,
				                stall_record(r, f, now)};
				vec_push(&notes, n);
			}
		}
		if (notes.n == 0 && nslow == 0)
			continue;
		/* the callbacks run unlocked, with the caller's own file pointers */
		pthread_mutex_unlock(&r->m);
		for (size_t i = 0; i < notes.n; i++) {
			if (r->o.stall)
				r->o.stall(r->o.ctx, notes.v[i].file, notes.v[i].name, notes.v[i].text);
			free(notes.v[i].name);
			free(notes.v[i].text);
		}
		if (nslow && r->o.trouble)
			r->o.trouble(r->o.ctx, "a read took longer than the stall line");
		pthread_mutex_lock(&r->m);
		notes.n = 0;
	}
	pthread_mutex_unlock(&r->m);
	vec_free(&notes);
	return NULL;
}

/* --- the public calls ---------------------------------------------------- */

ssdread *ssdread_new(const ssdread_opts *o)
{
	ssdread *r = xcalloc(1, sizeof *r);
	r->o = *o;
	if (r->o.workers <= 0)
		r->o.workers = ssdread_pcores();
	if (r->o.max_target <= 0)
		r->o.max_target = 128;
	if (r->o.window <= 0)
		r->o.window = 8;
	/* 512 KiB reads: on the M2 Max's internal SSD a scan reaches 95% (Toeplitz)
	 * and 97% (Goldilocks) of the CPU ceiling with them, against 82% and 90%
	 * with 128 KiB, where the readers' system calls and wakeups take cycles
	 * from the workers; 1 MiB gains nothing and doubles the pool. */
	if (r->o.read_size == 0)
		r->o.read_size = 512 << 10;
	if (r->o.open_cap <= 0)
		r->o.open_cap = QC_MIN(256, QC_MAX(4 * r->o.workers, r->o.max_target));
	if (r->o.pool <= 0)
		r->o.pool = r->o.open_cap * r->o.window + r->o.workers;
	if (r->o.stall_ns <= 0)
		r->o.stall_ns = 5 * NS_S;
	if (r->o.slow_ns <= 0)
		r->o.slow_ns = 500 * NS_MS;
	r->target = QC_MAX(1, QC_MIN(r->o.target > 0 ? r->o.target : 8, r->o.max_target));

	if (posix_memalign((void **)&r->pool_mem, 16384, (size_t)r->o.pool * r->o.read_size) != 0)
		qc_fatal("can't allocate the read pool (%d x %zu bytes)", r->o.pool, r->o.read_size);
	r->free_stack = xcalloc((size_t)r->o.pool, sizeof(int));
	for (int i = 0; i < r->o.pool; i++)
		r->free_stack[r->nfree++] = r->o.pool - 1 - i;

	pthread_mutex_init(&r->m, NULL);
	pthread_cond_init(&r->c_read, NULL);
	pthread_cond_init(&r->c_work, NULL);
	pthread_cond_init(&r->c_done, NULL);
	r->nreaders = r->o.max_target;
	r->readers = xcalloc((size_t)r->nreaders, sizeof(pthread_t));
	r->workers = xcalloc((size_t)r->o.workers, sizeof(pthread_t));
	for (int i = 0; i < r->nreaders; i++)
		r->readers[i] = thread_start(reader_main, r);
	for (int i = 0; i < r->o.workers; i++)
		r->workers[i] = thread_start(worker_main, r);
	r->watcher = thread_start(watch_main, r);
	return r;
}

void ssdread_push(ssdread *r, void *file, uint64_t size)
{
	rfile *f = xcalloc(1, sizeof *f);
	f->file = file;
	f->size = size;
	f->fd = -1;
	f->state = F_QUEUED;
	f->slots = xcalloc((size_t)r->o.window, sizeof(slot));
	pthread_mutex_lock(&r->m);
	f->seq = r->seq++;
	r->unfinished++;
	r->nqueued++;
	if (atomic_load(&r->stopped)) {
		rfvec done = {0};
		f->state = F_FINISHED;
		f->end = SSR_STOPPED;
		r->files_failed++;
		vec_push(&done, f);
		deliver_finished(r, &done);
		vec_free(&done);
	} else {
		if (r->q_tail)
			r->q_tail->next = f;
		else
			r->q_head = f;
		r->q_tail = f;
		pthread_cond_signal(&r->c_read);
	}
	pthread_mutex_unlock(&r->m);
}

void ssdread_close_queue(ssdread *r)
{
	pthread_mutex_lock(&r->m);
	r->q_closed = true;
	pthread_cond_broadcast(&r->c_read);
	pthread_cond_broadcast(&r->c_done);
	pthread_mutex_unlock(&r->m);
}

void ssdread_set_target(ssdread *r, int target)
{
	pthread_mutex_lock(&r->m);
	r->target = QC_MAX(1, QC_MIN(target, r->o.max_target));
	pthread_cond_broadcast(&r->c_read);
	pthread_mutex_unlock(&r->m);
}

void ssdread_watch_stalls(ssdread *r, bool on) { atomic_store(&r->no_watch, !on); }

size_t ssdread_take_queued(ssdread *r, void ***out)
{
	VEC(void *) v = {0};
	pthread_mutex_lock(&r->m);
	rfile *f;
	while ((f = queue_pop(r)) != NULL) {
		vec_push(&v, f->file);
		r->unfinished--;
		r->nqueued--;
		free(f->slots);
		free(f);
	}
	pthread_cond_broadcast(&r->c_done);
	pthread_mutex_unlock(&r->m);
	*out = v.v;
	return v.n;
}

void ssdread_stop(ssdread *r)
{
	rfvec done = {0};
	pthread_mutex_lock(&r->m);
	atomic_store(&r->stopped, true);
	rfile *f;
	while ((f = queue_pop(r)) != NULL) {
		f->state = F_FINISHED;
		f->end = SSR_STOPPED;
		r->files_failed++;
		vec_push(&done, f);
	}
	for (f = r->open_head; f;) {
		rfile *next = f->next_open;
		if (f->state == F_OPEN)
			end_file(r, f, SSR_STOPPED, NULL, &done);
		f = next;
	}
	pthread_cond_broadcast(&r->c_read);
	pthread_cond_broadcast(&r->c_work);
	deliver_finished(r, &done);
	pthread_mutex_unlock(&r->m);
	vec_free(&done);
}

void ssdread_wait(ssdread *r)
{
	pthread_mutex_lock(&r->m);
	while (!((r->q_closed || atomic_load(&r->stopped)) && r->unfinished == 0))
		pthread_cond_wait(&r->c_done, &r->m);
	pthread_mutex_unlock(&r->m);
}

void ssdread_free(ssdread *r)
{
	if (r == NULL)
		return;
	pthread_mutex_lock(&r->m);
	r->quit = true;
	pthread_cond_broadcast(&r->c_read);
	pthread_cond_broadcast(&r->c_work);
	pthread_cond_broadcast(&r->c_done);
	pthread_mutex_unlock(&r->m);
	for (int i = 0; i < r->nreaders; i++)
		pthread_join(r->readers[i], NULL);
	for (int i = 0; i < r->o.workers; i++)
		pthread_join(r->workers[i], NULL);
	pthread_join(r->watcher, NULL);
	pthread_mutex_destroy(&r->m);
	pthread_cond_destroy(&r->c_read);
	pthread_cond_destroy(&r->c_work);
	pthread_cond_destroy(&r->c_done);
	free(r->readers);
	free(r->workers);
	free(r->free_stack);
	free(r->pool_mem);
	free(r);
}

void ssdread_stats_get(ssdread *r, ssdread_stats *s, size_t max_files)
{
	memset(s, 0, sizeof *s);
	pthread_mutex_lock(&r->m);
	s->target = r->target;
	s->actual = r->active;
	s->open = r->open;
	s->open_cap = r->o.open_cap;
	s->open_peak = r->open_peak;
	s->workers = r->o.workers;
	s->window = r->o.window;
	s->pool = r->o.pool;
	s->pool_free = r->nfree;
	s->read_size = r->o.read_size;
	s->pool_bytes = (uint64_t)r->o.pool * r->o.read_size;
	s->shortfall = r->active < r->target ? r->shortfall : SSR_SHORT_NONE;
	s->stalls = r->stalls;
	s->stalled_now = r->stalled_now;
	s->busy_ns = r->busy_ns;
	s->bytes_read = r->bytes_read;
	s->files_done = r->files_done;
	s->files_failed = r->files_failed;
	s->files_queued = r->nqueued;
	if (max_files)
		s->files = xcalloc(QC_MIN(max_files, (size_t)QC_MAX(r->open, 1)), sizeof(ssdread_fileview));
	for (rfile *f = r->open_head; f; f = f->next_open) {
		uint64_t held = 0, furthest = f->cursor;
		for (int k = 0; k < f->n; k++) {
			slot *sl = slot_at(f, k, r->o.window);
			if (sl->state == SL_DONE)
				held += sl->got;
			furthest = sl->off + sl->len;
		}
		s->hold_bytes += held;
		if (s->nfiles < max_files && s->nfiles < (size_t)QC_MAX(r->open, 1))
			s->files[s->nfiles++] = (ssdread_fileview){f->file, r->o.show ? r->o.show(r->o.ctx, f->file) : NULL,
			                                           f->size, f->cursor, furthest - f->cursor, held,
			                                           f->opened, f->moved};
	}
	pthread_mutex_unlock(&r->m);
}

void ssdread_stats_free(ssdread_stats *s)
{
	for (size_t i = 0; i < s->nfiles; i++)
		free(s->files[i].name);
	free(s->files);
	s->files = NULL;
	s->nfiles = 0;
}

bool ssdread_take_shortfall(ssdread *r, ssr_short *why)
{
	pthread_mutex_lock(&r->m);
	bool was = r->shortfall_flag;
	if (why)
		*why = r->shortfall_seen;
	r->shortfall_flag = false;
	/* a shortfall still going on counts against the next interval too */
	if (r->active < r->target && r->shortfall != SSR_SHORT_NONE) {
		r->shortfall_flag = true;
		r->shortfall_seen = r->shortfall;
	}
	pthread_mutex_unlock(&r->m);
	return was;
}
