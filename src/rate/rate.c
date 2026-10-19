/* rate.c: see rate.h. */
#include "rate/internal.h"

/* Go's time.Duration.Seconds, to the same rounding. */
static double secs(int64_t d)
{
	int64_t sec = d / NS_S, nsec = d % NS_S;
	return (double)sec + (double)nsec / 1e9;
}

rate_meter *rate_new(int64_t start)
{
	return rate_new_with(start, RATE_DEFAULT_MIN_WINDOW, RATE_DEFAULT_MIN_EVENTS);
}

rate_meter *rate_new_with(int64_t start, int64_t min_window, int min_events)
{
	if (min_events < 1)
		min_events = 1;
	rate_meter *m = xcalloc(1, sizeof *m);
	pthread_mutex_init(&m->mu, NULL);
	m->start = start;
	m->floor.t = start;
	m->min_window = min_window;
	m->min_events = min_events;
	return m;
}

void rate_meter_free(rate_meter *m)
{
	if (m == NULL)
		return;
	pthread_mutex_destroy(&m->mu);
	vec_free(&m->ev);
	free(m);
}

/* prune drops events that can no longer be a baseline. The baseline is the
 * newest event at or before now-min_window, but never one of the last
 * min_events, so ev[head] can go once ev[head+1] is old enough to replace it. */
static void prune(rate_meter *m, int64_t now)
{
	int64_t cut = now - m->min_window;
	while (m->ev.n - m->head > (size_t)m->min_events + 1 && !(m->ev.v[m->head + 1].t > cut)) {
		m->floor = m->ev.v[m->head];
		m->head++;
	}
	if (m->head > 1024 && m->head * 2 > m->ev.n) {
		memmove(m->ev.v, m->ev.v + m->head, (m->ev.n - m->head) * sizeof *m->ev.v);
		m->ev.n -= m->head;
		m->head = 0;
	}
}

void rate_meter_add(rate_meter *m, int64_t n, int64_t now)
{
	if (n <= 0)
		return;
	pthread_mutex_lock(&m->mu);
	if (m->total == 0)
		m->first = now;
	m->total += n;
	m->count++;
	vec_push(&m->ev, ((rate_event){.t = now, .cum = m->total}));
	prune(m, now);
	pthread_mutex_unlock(&m->mu);
}

bool rate_meter_settled(rate_meter *m)
{
	pthread_mutex_lock(&m->mu);
	bool s = m->count > m->min_events;
	pthread_mutex_unlock(&m->mu);
	return s;
}

bool rate_meter_rate(rate_meter *m, int64_t now, double *bps)
{
	pthread_mutex_lock(&m->mu);
	if (m->total == 0) {
		pthread_mutex_unlock(&m->mu);
		if (bps)
			*bps = 0;
		return false;
	}
	const rate_event *ev = m->ev.v + m->head;
	long n = (long)(m->ev.n - m->head);
	int64_t cut = now - m->min_window;
	/* i: newest event at or before cut (-1 means the floor). */
	long lo = 0, hi = n;
	while (lo < hi) {
		long mid = lo + (hi - lo) / 2;
		if (ev[mid].t > cut)
			hi = mid;
		else
			lo = mid + 1;
	}
	long i = lo - 1;
	/* Keep at least min_events completions after the baseline. */
	long j = n - 1 - m->min_events;
	if (j < i)
		i = j;
	rate_event base = m->floor;
	if (i >= 0)
		base = ev[i];
	double span = secs(now - base.t);
	double bytes = (double)(m->total - base.cum);
	if (bytes <= 0) {
		/* Every recorded event is the baseline itself (only possible when the
		 * floor is the last event); fall back to the whole run. */
		bytes = (double)m->total;
		span = secs(now - m->start);
	}
	if (span < 1e-3)
		span = 1e-3;
	pthread_mutex_unlock(&m->mu);
	if (bps)
		*bps = bytes / span;
	return true;
}

bool rate_meter_average(rate_meter *m, int64_t now, double *bps)
{
	pthread_mutex_lock(&m->mu);
	bool ok = m->total != 0;
	double r = 0;
	if (ok) {
		double span = secs(now - m->start);
		if (span < 1e-3)
			span = 1e-3;
		r = (double)m->total / span;
	}
	pthread_mutex_unlock(&m->mu);
	if (bps)
		*bps = r;
	return ok;
}

int64_t rate_meter_total(rate_meter *m)
{
	pthread_mutex_lock(&m->mu);
	int64_t t = m->total;
	pthread_mutex_unlock(&m->mu);
	return t;
}

int64_t rate_meter_idle(rate_meter *m, int64_t now)
{
	pthread_mutex_lock(&m->mu);
	int64_t d;
	if (m->ev.n == m->head)
		d = m->total == 0 ? 0 : now - m->floor.t;
	else
		d = now - m->ev.v[m->ev.n - 1].t;
	pthread_mutex_unlock(&m->mu);
	return d;
}
