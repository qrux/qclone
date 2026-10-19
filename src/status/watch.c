/* watch.c: the disk watcher and the peak rate. See status.h. */
#include "status/status.h"

#include <math.h>

/* DEV_HISTORY is how far back a disk's rate may reach to find movement. */
#define DEV_HISTORY (120 * NS_S)

typedef struct {
	int64_t at;
	devstat_stats s;
} sample;

struct status_watcher {
	pthread_mutex_t mu;
	devstat_source src;
	devstat_stats first;
	bool have_first;
	int64_t prev_at;
	bool have_prev; /* prev_at is set (Go's zero time.Time is long ago) */
	VEC(sample) hist;
	status_device_view view;
};

status_watcher *status_watcher_new(const char *role, devstat_source src)
{
	status_watcher *w = xcalloc(1, sizeof *w);
	pthread_mutex_init(&w->mu, NULL);
	w->src = src;
	snprintf(w->view.role, sizeof w->view.role, "%s", role);
	w->view.info = devstat_source_info(&src);
	status_watcher_poll(w, mono_ns(), true);
	return w;
}

static bool moved(const status_watcher *w, const devstat_stats *a, const devstat_stats *b)
{
	if (strcmp(w->view.role, "source") == 0)
		return b->read_bytes != a->read_bytes;
	if (strcmp(w->view.role, "dest") == 0)
		return b->write_bytes != a->write_bytes;
	return b->read_bytes != a->read_bytes || b->write_bytes != a->write_bytes;
}

bool status_watcher_poll(status_watcher *w, int64_t now, bool force)
{
	pthread_mutex_lock(&w->mu);
	bool troubled;
	devstat_stats st;
	if (!force && w->have_prev && now - w->prev_at < NS_S)
		goto out;
	if (devstat_source_stats(&w->src, &st, NULL) != 0) {
		w->view.ok = false;
		pthread_mutex_unlock(&w->mu);
		return false;
	}
	w->prev_at = now;
	w->have_prev = true;
	if (!w->have_first) {
		w->first = st;
		w->have_first = true;
	}
	vec_push(&w->hist, ((sample){now, st}));
	size_t drop = 0;
	while (w->hist.n - drop > 2 && now - w->hist.v[drop + 1].at > DEV_HISTORY)
		drop++;
	if (drop) {
		memmove(w->hist.v, w->hist.v + drop, (w->hist.n - drop) * sizeof *w->hist.v);
		w->hist.n -= drop;
	}
	w->view.errors = (st.read_errors - w->first.read_errors) + (st.write_errors - w->first.write_errors);
	w->view.retries = (st.read_retries - w->first.read_retries) + (st.write_retries - w->first.write_retries);
	if (w->hist.n >= 2) {
		w->view.ok = true;
		w->view.idle = true;
		w->view.window = now - w->hist.v[0].at;
		for (size_t k = w->hist.n - 1; k-- > 0;) {
			const sample *a = &w->hist.v[k];
			if (now - a->at >= NS_S && moved(w, &a->s, &st)) {
				w->view.rates = devstat_diff(a->s, st, now - a->at);
				w->view.window = now - a->at;
				w->view.idle = false;
				break;
			}
		}
	}
out:
	troubled = w->view.errors > 0 || w->view.retries > 0;
	pthread_mutex_unlock(&w->mu);
	return troubled;
}

status_device_view status_watcher_view(status_watcher *w)
{
	pthread_mutex_lock(&w->mu);
	status_device_view v = w->view;
	pthread_mutex_unlock(&w->mu);
	return v;
}

void status_watcher_close(status_watcher *w)
{
	pthread_mutex_lock(&w->mu);
	devstat_source_close(&w->src);
	pthread_mutex_unlock(&w->mu);
}

void status_watcher_free(status_watcher *w)
{
	if (w == NULL)
		return;
	status_watcher_close(w);
	pthread_mutex_destroy(&w->mu);
	vec_free(&w->hist);
	free(w);
}

void status_peak_see(status_peak *p, double r)
{
	double cur = atomic_load(&p->v);
	for (;;) {
		/* Go's max: NaN if either is NaN */
		double v = isnan(cur) || isnan(r) ? NAN : (r > cur ? r : cur);
		if (v == cur || (isnan(v) && isnan(cur)))
			return;
		if (atomic_compare_exchange_weak(&p->v, &cur, v))
			return;
	}
}

double status_peak_get(status_peak *p) { return atomic_load(&p->v); }
