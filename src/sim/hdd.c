/* hdd.c: the simulated spinning disk (spec v6.2 9.6); see sim.h. */
#include "sim/internal.h"

#include <math.h>

void sim_hdd_profile_add_weak(sim_hdd_profile *p, sim_weak w)
{
	if (p->nweak >= SIM_WEAK_MAX)
		qc_fatal("sim: more than %d weak stretches", SIM_WEAK_MAX);
	p->weak[p->nweak++] = w;
}

sim_hdd_profile sim_spinning(void)
{
	sim_hdd_profile p = {
	    .size = 4000000000000LL, /* 4e12 */
	    .rate = 150e6,
	    .seek_min = 1 * NS_MS,
	    .seek_max = 15 * NS_MS,
	    .rotation = 8333 * NS_US,
	    .near = 2 << 20,
	    .frag_every = 5,
	    .scale = 1,
	};
	return p;
}

sim_hdd_profile sim_weak_spinning(void)
{
	sim_hdd_profile p = sim_spinning();
	p.size = 2LL << 30;
	for (int64_t i = 0; i < 24; i++) {
		int fails = 1;
		if (i % 6 == 0)
			fails = -1;
		sim_weak w = {
		    .at = (i * (p.size / 24) + (1 << 20)) & ~(int64_t)4095,
		    .len = 64 << 10,
		    .stall = 1500 * NS_MS,
		    .fails = fails,
		};
		sim_hdd_profile_add_weak(&p, w);
	}
	return p;
}

sim_hdd *sim_hdd_new(sim_hdd_profile p)
{
	if (p.scale <= 0)
		p.scale = 1;
	if (p.nweak < 0 || p.nweak > SIM_WEAK_MAX)
		qc_fatal("sim: %d weak stretches", p.nweak);
	sim_hdd *d = xcalloc(1, sizeof *d);
	d->p = p;
	pthread_mutex_init(&d->mu, NULL);
	pthread_cond_init(&d->cond, NULL);
	pthread_mutex_init(&d->stats_mu, NULL);
	return d;
}

void sim_hdd_free(sim_hdd *d)
{
	if (d == NULL)
		return;
	pthread_mutex_destroy(&d->mu);
	pthread_cond_destroy(&d->cond);
	pthread_mutex_destroy(&d->stats_mu);
	vec_free(&d->queue);
	free(d);
}

/* next is the queued read the drive serves next: the nearest to the head,
 * either way, as a drive's queue picks the shortest access (of two as near,
 * the one that came first). The caller holds d->mu. */
static const void *next(sim_hdd *d)
{
	const void *best = NULL;
	int64_t best_dist = 0;
	for (size_t i = 0; i < d->queue.n; i++) {
		int64_t dist = d->queue.v[i].at - d->head;
		if (dist < 0)
			dist = -dist;
		if (best == NULL || dist < best_dist) {
			best = d->queue.v[i].id;
			best_dist = dist;
		}
	}
	return best;
}

/* Takes id out of the queue, keeping the others in the order they came. */
static void dequeue(sim_hdd *d, const void *id)
{
	for (size_t i = 0; i < d->queue.n; i++) {
		if (d->queue.v[i].id == id) {
			memmove(d->queue.v + i, d->queue.v + i + 1, (d->queue.n - i - 1) * sizeof *d->queue.v);
			d->queue.n--;
			return;
		}
	}
}

/* FNV-1a 64 (Go's hash/fnv New64a) of key and then the byte salt. */
static uint64_t hash(const char *key, unsigned char salt)
{
	uint64_t h = 14695981039346656037ULL;
	for (const unsigned char *p = (const unsigned char *)key; *p; p++) {
		h ^= *p;
		h *= 1099511628211ULL;
	}
	h ^= salt;
	h *= 1099511628211ULL;
	return h;
}

void sim_hdd_extents(sim_hdd *d, const char *key, int64_t size, extent_vec *out)
{
	out->n = 0;
	if (size <= 0)
		return;
	int64_t room = d->p.size - size;
	if (room / 4096 <= 0)
		qc_fatal("sim: a file of %lld bytes doesn't fit on a disk of %lld", (long long)size,
		         (long long)d->p.size);
	uint64_t slots = (uint64_t)(room / 4096);
	int64_t place1 = (int64_t)(hash(key, 1) % slots) * 4096;
	if (d->p.frag_every > 0 && size >= 8192 && hash(key, 'f') % (uint64_t)d->p.frag_every == 0) {
		int64_t half = (size / 2) & ~(int64_t)4095;
		int64_t place2 = (int64_t)(hash(key, 2) % slots) * 4096;
		vec_push(out, ((extent){.logical = 0, .physical = place1, .length = half}));
		vec_push(out, ((extent){.logical = half, .physical = place2, .length = size - half}));
		return;
	}
	vec_push(out, ((extent){.logical = 0, .physical = place1, .length = size}));
}

/* lba is the device offset of byte off of the file, and (in *run) how many
 * bytes follow it there. */
static int64_t lba(const extent_vec *es, int64_t off, int64_t *run)
{
	for (size_t i = 0; i < es->n; i++) {
		extent e = es->v[i];
		if (off >= e.logical && off < e.logical + e.length) {
			*run = e.logical + e.length - off;
			return e.physical + off - e.logical;
		}
	}
	*run = INT64_MAX;
	return 0;
}

int64_t sim_hdd_cost(sim_hdd *d, int64_t at, int64_t n)
{
	int64_t t = 0;
	int64_t gap = at - d->head;
	if (gap == 0) {
	} else if (gap > 0 && gap <= d->p.near) {
		t += sim_secs((double)gap / d->p.rate); /* read through it */
	} else {
		double dist = fabs((double)gap);
		t += d->p.seek_min +
		     (int64_t)((double)(d->p.seek_max - d->p.seek_min) * sqrt(dist / (double)d->p.size)) +
		     d->p.rotation / 2;
		d->seeks++;
		d->travel += (int64_t)dist;
	}
	d->head = at + n;
	return t + sim_secs((double)n / d->p.rate);
}

ssize_t sim_hdd_read_at(sim_hdd *d, const char *key, int64_t size, int fd, void *buf, size_t n, int64_t off,
                        qerr *err)
{
	extent_vec es = {0};
	sim_hdd_extents(d, key, size, &es);
	int64_t run;
	int64_t first = lba(&es, off, &run);
	char id; /* this read's identity in the queue: its own address */
	pthread_mutex_lock(&d->mu);
	vec_push(&d->queue, ((sim_hdd_waiter){.id = &id, .at = first}));
	while (d->busy || next(d) != &id)
		pthread_cond_wait(&d->cond, &d->mu);
	dequeue(d, &id);
	d->busy = true;
	int64_t start = mono_ns();
	int64_t t = 0;
	bool fail = false;
	for (int64_t at = off, left = (int64_t)n; left > 0;) {
		int64_t where = lba(&es, at, &run);
		int64_t k = QC_MIN(left, run);
		t += sim_hdd_cost(d, where, k);
		for (int i = 0; i < d->p.nweak; i++) {
			sim_weak w = d->p.weak[i];
			if (where < w.at + w.len && w.at < where + k) {
				t += w.stall;
				d->attempts[i]++;
				if (w.fails < 0 || d->attempts[i] <= w.fails)
					fail = true;
			}
		}
		at += k;
		left -= k;
	}
	pthread_mutex_unlock(&d->mu); /* the actuator stays busy; others may queue meanwhile */
	vec_free(&es);
	ssize_t got = pread_full(fd, buf, n, (off_t)off);
	int perr = errno;
	sleep_ns((int64_t)((double)t * d->p.scale) - (mono_ns() - start));
	pthread_mutex_lock(&d->mu);
	int64_t took = mono_ns() - start;
	pthread_mutex_lock(&d->stats_mu);
	if (fail) {
		d->stats.read_errors++;
	} else {
		d->stats.read_bytes += (uint64_t)(got < 0 ? 0 : got);
		d->stats.read_ops++;
		d->stats.read_time += took;
	}
	pthread_mutex_unlock(&d->stats_mu);
	d->busy = false;
	pthread_mutex_unlock(&d->mu);
	pthread_cond_broadcast(&d->cond);
	if (fail) {
		char text[128];
		return qerr_set(err, EIO, "%s", errno_text(EIO, text));
	}
	if (got < 0)
		return qerr_sys(err, perr, "read", key);
	return got;
}

void sim_hdd_seeks(sim_hdd *d, int64_t *seeks, int64_t *travel)
{
	pthread_mutex_lock(&d->mu);
	if (seeks)
		*seeks = d->seeks;
	if (travel)
		*travel = d->travel;
	pthread_mutex_unlock(&d->mu);
}

devstat_info sim_hdd_info(sim_hdd *d)
{
	(void)d;
	devstat_info i = {0};
	snprintf(i.name, sizeof i.name, "sim0");
	snprintf(i.model, sizeof i.model, "simulated spinning disk");
	snprintf(i.interconnect, sizeof i.interconnect, "simulated");
	snprintf(i.medium, sizeof i.medium, "Rotational");
	i.simulated = true;
	return i;
}

int sim_hdd_stats(sim_hdd *d, devstat_stats *out, qerr *err)
{
	(void)err;
	pthread_mutex_lock(&d->stats_mu);
	*out = d->stats;
	pthread_mutex_unlock(&d->stats_mu);
	return 0;
}

static devstat_info hdd_info(void *ctx) { return sim_hdd_info(ctx); }
static int hdd_stats(void *ctx, devstat_stats *out, qerr *err) { return sim_hdd_stats(ctx, out, err); }
static ssize_t hdd_read_at(void *ctx, const char *key, int64_t size, int fd, void *buf, size_t n, int64_t off,
                           qerr *err)
{
	return sim_hdd_read_at(ctx, key, size, fd, buf, n, off, err);
}
static void hdd_extents(void *ctx, const char *key, int64_t size, extent_vec *out)
{
	sim_hdd_extents(ctx, key, size, out);
}
static void hdd_release(void *ctx) { sim_hdd_free(ctx); }

sim_drive sim_hdd_drive(sim_hdd *d)
{
	sim_drive s = {
	    .ctx = d,
	    .info = hdd_info,
	    .stats = hdd_stats,
	    .read_at = hdd_read_at,
	    .extents = hdd_extents,
	    .release = hdd_release,
	};
	return s;
}
