/* sim.c: the simulated solid-state drive (see sim.h), its profiles and its
 * model, and the sim_drive helpers. */
#include "sim/internal.h"

#include <unistd.h>

/* --- FNV-1a 32 (Go's hash/fnv New32a), written to in pieces ------------- */

static uint32_t fnv32a_add(uint32_t h, const void *p, size_t n)
{
	const unsigned char *b = p;
	for (size_t i = 0; i < n; i++) {
		h ^= b[i];
		h *= 16777619u;
	}
	return h;
}

#define FNV32A_INIT 2166136261u

/* The 8 bytes of x, least significant first, as the Go code writes them. */
static void le64(unsigned char b[8], int64_t x)
{
	for (int k = 0; k < 8; k++)
		b[k] = (unsigned char)((uint64_t)x >> (8 * k));
}

/* --- profiles ----------------------------------------------------------- */

sim_profile sim_degraded(void)
{
	sim_profile p = {
	    .fast = {.op_rate = 300e6, .bandwidth = 500e6, .overhead = 100 * NS_US},
	    .slow = {.op_rate = 0.6e6, .bandwidth = 8e6, .overhead = 2 * NS_MS},
	    .region_size = 32 << 20,
	    .slow_share = 0.3,
	    .old_marker = "old",
	};
	return p;
}

sim_profile sim_failing(void)
{
	sim_profile p = sim_degraded();
	p.bad_every = 6000;
	p.fail_delay = 200 * NS_MS;
	return p;
}

sim_profile sim_bridged(void)
{
	sim_profile p = {
	    .fast = {.op_rate = 300e6, .bandwidth = 400e6, .overhead = 150 * NS_US},
	    .slow = {.op_rate = 4e6, .bandwidth = 4e6, .overhead = 60 * NS_MS},
	    .region_size = 32 << 20,
	    .slow_share = 0.3,
	    .old_marker = "old",
	    .max_transfer = 64 << 10,
	    .slots = 32,
	    .apart = true,
	};
	return p;
}

/* Whether the path component s[0:n], lowercased, starts with marker. */
static bool part_has_marker(const char *s, size_t n, const char *marker)
{
	size_t m = strlen(marker);
	if (m > n)
		return false;
	for (size_t i = 0; i < m; i++) {
		char c = s[i];
		if (c >= 'A' && c <= 'Z')
			c = (char)(c + ('a' - 'A'));
		if (c != marker[i])
			return false;
	}
	return true;
}

sim_region sim_profile_region_for(const sim_profile *p, const char *key, int64_t size, int64_t off)
{
	if (p->old_marker[0] != 0) {
		/* filepath.ToSlash is the identity on Unix; split on "/". */
		for (const char *s = key;;) {
			const char *e = strchr(s, '/');
			size_t n = e ? (size_t)(e - s) : strlen(s);
			if (part_has_marker(s, n, p->old_marker))
				return p->slow;
			if (e == NULL)
				break;
			s = e + 1;
		}
	}
	if (p->region_size > 0 && size >= 2 * p->region_size) {
		uint32_t h = fnv32a_add(FNV32A_INIT, key, strlen(key));
		unsigned char b[8];
		le64(b, off / p->region_size);
		h = fnv32a_add(h, b, sizeof b);
		if ((double)(h % 1000) < p->slow_share * 1000)
			return p->slow;
	}
	return p->fast;
}

bool sim_profile_bad_sector(const sim_profile *p, const char *key, int64_t size, int64_t i)
{
	if (p->bad_every <= 0 || !sim_region_eq(sim_profile_region_for(p, key, size, i * 4096), p->slow))
		return false;
	uint32_t h = fnv32a_add(FNV32A_INIT, key, strlen(key));
	unsigned char b[8];
	le64(b, i);
	h = fnv32a_add(h, b, sizeof b);
	h = fnv32a_add(h, "bad", 3);
	return h % (uint32_t)p->bad_every == 0;
}

/* --- the model ---------------------------------------------------------- */

void sim_model_init(sim_model *m)
{
	memset(m, 0, sizeof *m);
	pthread_mutex_init(&m->mu, NULL);
}

void sim_model_destroy(sim_model *m)
{
	pthread_mutex_destroy(&m->mu);
	vec_free(&m->slots);
}

/* The min-heap of slot times (Go's container/heap over durations). Only its
 * least element is ever read, so any correct heap gives the same answers. */
static void heap_down(int64_t *h, size_t n, size_t i)
{
	for (;;) {
		size_t l = 2 * i + 1, s = i;
		if (l < n && h[l] < h[s])
			s = l;
		if (l + 1 < n && h[l + 1] < h[s])
			s = l + 1;
		if (s == i)
			return;
		int64_t t = h[i];
		h[i] = h[s];
		h[s] = t;
		i = s;
	}
}

static void heap_push(sim_model *m, int64_t x)
{
	vec_push(&m->slots, x);
	int64_t *h = m->slots.v;
	for (size_t i = m->slots.n - 1; i > 0;) {
		size_t up = (i - 1) / 2;
		if (!(h[i] < h[up]))
			break;
		int64_t t = h[i];
		h[i] = h[up];
		h[up] = t;
		i = up;
	}
}

/* command schedules one command; the caller holds m->mu. */
static int64_t command(sim_model *m, const sim_profile *p, int64_t start, sim_region r, int64_t n)
{
	if (p->slots > 0) {
		start = sim_max(start, m->admit);
		if (m->slots.n >= (size_t)p->slots)
			start = sim_max(start, m->slots.v[0]);
		m->admit = start;
	}
	int k = 0;
	if (p->apart && sim_region_eq(r, p->slow))
		k = 1;
	m->free[k] = sim_max(m->free[k], start) + sim_secs((double)n / r.bandwidth);
	int64_t end = sim_max(start + r.overhead + sim_secs((double)n / r.op_rate), m->free[k]);
	if (p->slots > 0) {
		if (m->slots.n >= (size_t)p->slots) {
			m->slots.v[0] = end;
			heap_down(m->slots.v, m->slots.n, 0);
		} else {
			heap_push(m, end);
		}
	}
	return end;
}

int64_t sim_model_read(sim_model *m, const sim_profile *p, int64_t start, sim_region r, int64_t n)
{
	pthread_mutex_lock(&m->mu);
	int64_t end = start;
	for (int64_t left = n;;) {
		int64_t k = left;
		if (p->max_transfer > 0 && k > p->max_transfer)
			k = p->max_transfer;
		end = sim_max(end, command(m, p, start, r, k));
		if ((left -= k) <= 0)
			break;
	}
	pthread_mutex_unlock(&m->mu);
	return end;
}

/* --- the drive interface ------------------------------------------------ */

devstat_source sim_drive_source(const sim_drive *d)
{
	devstat_source s = {0};
	if (d != NULL) {
		s.ctx = d->ctx;
		s.info = d->info;
		s.stats = d->stats;
		s.close = d->close;
	}
	return s;
}

ssize_t sim_drive_read_at(const sim_drive *d, const char *key, int64_t size, int fd, void *buf, size_t n,
                          int64_t off, qerr *err)
{
	return d->read_at(d->ctx, key, size, fd, buf, n, off, err);
}

bool sim_drive_mapper(const sim_drive *d, sim_mapper *out)
{
	sim_mapper m = {0};
	bool ok = sim_drive_ok(d) && d->extents != NULL;
	if (ok) {
		m.ctx = d->ctx;
		m.extents = d->extents;
	}
	if (out)
		*out = m;
	return ok;
}

void sim_drive_release(sim_drive *d)
{
	if (d == NULL)
		return;
	if (d->release)
		d->release(d->ctx);
	memset(d, 0, sizeof *d);
}

/* --- the device --------------------------------------------------------- */

sim_device *sim_device_new(sim_profile p)
{
	sim_device *d = xcalloc(1, sizeof *d);
	d->p = p;
	sim_model_init(&d->m);
	pthread_mutex_init(&d->mu, NULL);
	d->start = mono_ns();
	return d;
}

void sim_device_free(sim_device *d)
{
	if (d == NULL)
		return;
	sim_model_destroy(&d->m);
	pthread_mutex_destroy(&d->mu);
	free(d);
}

/* The simulated drive's failure: Go's syscall.EIO. */
static ssize_t fail_eio(qerr *err)
{
	char t[128];
	qerr_set(err, EIO, "%s", errno_text(EIO, t));
	return -1;
}

ssize_t sim_device_read_at(sim_device *d, const char *key, int64_t size, int fd, void *buf, size_t n,
                           int64_t off, qerr *err)
{
	for (int64_t i = off / 4096; i * 4096 < off + (int64_t)n; i++) {
		if (sim_profile_bad_sector(&d->p, key, size, i)) {
			sleep_ns(d->p.fail_delay);
			pthread_mutex_lock(&d->mu);
			d->stats.read_errors++;
			pthread_mutex_unlock(&d->mu);
			return fail_eio(err);
		}
	}
	sim_region r = sim_profile_region_for(&d->p, key, size, off);
	int64_t issued = mono_ns();
	int64_t end = sim_model_read(&d->m, &d->p, issued - d->start, r, (int64_t)n);
	ssize_t got = pread_full(fd, buf, n, (off_t)off);
	int perr = errno;
	int64_t wait = d->start + end - mono_ns();
	if (wait > 0)
		sleep_ns(wait);
	int64_t took = mono_ns() - issued;
	int64_t nread = got < 0 ? 0 : (int64_t)got;
	pthread_mutex_lock(&d->mu);
	d->stats.read_bytes += (uint64_t)nread;
	int64_t ops = 1;
	int64_t t = d->p.max_transfer;
	if (t > 0 && nread > 0)
		ops = (nread + t - 1) / t;
	d->stats.read_ops += (uint64_t)ops;
	d->stats.read_time += took * ops;
	pthread_mutex_unlock(&d->mu);
	if (got < 0)
		return qerr_sys(err, perr, "read", key);
	return got;
}

devstat_info sim_device_info(sim_device *d)
{
	devstat_info i = {0};
	snprintf(i.name, sizeof i.name, "sim0");
	snprintf(i.model, sizeof i.model, "simulated degraded SSD");
	snprintf(i.interconnect, sizeof i.interconnect, "simulated");
	snprintf(i.medium, sizeof i.medium, "Solid State");
	i.max_read = d->p.unpublished ? 0 : d->p.max_transfer;
	i.simulated = true;
	return i;
}

int sim_device_stats(sim_device *d, devstat_stats *out, qerr *err)
{
	(void)err;
	pthread_mutex_lock(&d->mu);
	*out = d->stats;
	pthread_mutex_unlock(&d->mu);
	return 0;
}

static devstat_info dev_info(void *ctx) { return sim_device_info(ctx); }
static int dev_stats(void *ctx, devstat_stats *out, qerr *err) { return sim_device_stats(ctx, out, err); }
static ssize_t dev_read_at(void *ctx, const char *key, int64_t size, int fd, void *buf, size_t n, int64_t off,
                           qerr *err)
{
	return sim_device_read_at(ctx, key, size, fd, buf, n, off, err);
}
static void dev_release(void *ctx) { sim_device_free(ctx); }

sim_drive sim_device_drive(sim_device *d)
{
	sim_drive s = {
	    .ctx = d,
	    .info = dev_info,
	    .stats = dev_stats,
	    .read_at = dev_read_at,
	    .release = dev_release,
	};
	return s;
}
