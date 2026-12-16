/* history.c: the chart's samples, one per second of the run, and the file
 * list's memory of which files have been quarantined how long. */
#include "ui/internal.h"

#include <math.h>

/* Go fuses a*b+c into one rounding on arm64, the macOS build; where it did,
 * the code here calls fma() itself, and nothing else may be fused. */
#pragma STDC FP_CONTRACT OFF

ui_history *ui_history_new(int64_t start)
{
	ui_history *h = xcalloc(1, sizeof *h);
	h->start = start;
	h->first = -1;
	return h;
}

static void free_streaks(ui_history *h)
{
	for (size_t i = 0; i < h->quarantined.n; i++)
		free(h->quarantined.v[i].show);
	vec_free(&h->quarantined);
}

void ui_history_free(ui_history *h)
{
	if (h == NULL)
		return;
	vec_free(&h->secs);
	free_streaks(h);
	free(h);
}

/* streak_of is the frames in a row show has been quarantined in s (0 if
 * it's not there): Go's map lookup. */
static int streak_of(const ui_streak *s, size_t n, const char *show)
{
	for (size_t i = 0; i < n; i++)
		if (strcmp(s[i].show, show) == 0)
			return s[i].n;
	return 0;
}

static double frac_of(const status_active *a)
{
	if (a->size <= 0)
		return 0;
	return (double)a->done / (double)a->size;
}

/* sort_ctx is what the file list's order compares by. */
typedef struct {
	const status_active *active;
	const ui_streak *streak;
	size_t nstreak;
} sort_ctx;

/* less is sortFiles's comparison: i goes before j. */
static bool less(const sort_ctx *c, size_t i, size_t j)
{
	const status_active *a = &c->active[i], *b = &c->active[j];
	bool si = streak_of(c->streak, c->nstreak, status_str(a->show)) >= UI_SINK_AFTER;
	bool sj = streak_of(c->streak, c->nstreak, status_str(b->show)) >= UI_SINK_AFTER;
	if (si != sj)
		return sj;
	/* Fastest first (Q, December 16th, 2026): the files moving now, not the
	 * ones nearest done, which can sit at 99% for a long time. */
	double ri = a->rate_ok ? a->rate : 0, rj = b->rate_ok ? b->rate : 0;
	if (ri != rj)
		return ri > rj;
	double fi = frac_of(a), fj = frac_of(b);
	if (fi != fj)
		return fi > fj;
	return a->age > b->age;
}

/* merge_sort sorts idx[0..n) stably by less (Go's sort.SliceStable). */
static void merge_sort(const sort_ctx *c, size_t *idx, size_t *tmp, size_t n)
{
	if (n < 2)
		return;
	size_t m = n / 2;
	merge_sort(c, idx, tmp, m);
	merge_sort(c, idx + m, tmp, n - m);
	size_t i = 0, j = m, k = 0;
	while (i < m && j < n) {
		if (less(c, idx[j], idx[i]))
			tmp[k++] = idx[j++];
		else
			tmp[k++] = idx[i++];
	}
	while (i < m)
		tmp[k++] = idx[i++];
	while (j < n)
		tmp[k++] = idx[j++];
	memcpy(idx, tmp, n * sizeof *idx);
}

void ui_history_sort_files(ui_history *h, const status_active *active, size_t n, size_t *order)
{
	VEC(ui_streak) streak = {0};
	for (size_t i = 0; i < n; i++) {
		if (!active[i].quarantined)
			continue;
		const char *show = status_str(active[i].show);
		int v = streak_of(h->quarantined.v, h->quarantined.n, show) + 1;
		bool found = false;
		for (size_t k = 0; k < streak.n; k++) {
			if (strcmp(streak.v[k].show, show) == 0) {
				streak.v[k].n = v;
				found = true;
				break;
			}
		}
		if (!found) {
			ui_streak s = {xstrdup(show), v};
			vec_push(&streak, s);
		}
	}
	free_streaks(h);
	h->quarantined.v = streak.v;
	h->quarantined.n = streak.n;
	h->quarantined.cap = streak.cap;

	for (size_t i = 0; i < n; i++)
		order[i] = i;
	sort_ctx c = {active, h->quarantined.v, h->quarantined.n};
	size_t *tmp = xmalloc((n + 1) * sizeof *tmp);
	merge_sort(&c, order, tmp, n);
	free(tmp);
}

static void flush(ui_history *h)
{
	ui_sample s = h->pending;
	if (h->n > 0)
		s.rate /= (double)h->n;
	if (s.readers == 0 && h->secs.n > 0)
		s.readers = h->secs.v[h->secs.n - 1].readers;
	vec_push(&h->secs, s);
	h->pending = (ui_sample){0};
	h->n = 0;
}

void ui_history_record(ui_history *h, int64_t now, double rate, bool ok, int readers)
{
	int64_t sec = (now - h->start) / NS_S;
	while ((int64_t)h->secs.n < sec)
		flush(h);
	if (ok && rate > 0) {
		h->pending.rate += rate;
		h->n++;
		if (h->first < 0)
			h->first = (int)sec;
	}
	if (readers > h->pending.readers)
		h->pending.readers = readers;
}

double ui_history_window(ui_history *h, int n, ui_column *cols, int *span)
{
	for (int i = 0; i < n; i++)
		cols[i] = (ui_column){0};
	*span = 0;
	if (h->first < 0 || n < 1)
		return 1;
	/* Include the second in progress, so the newest data shows at once. */
	size_t nsecs = h->secs.n;
	ui_sample *secs = xmalloc((nsecs + 1) * sizeof *secs);
	if (nsecs)
		memcpy(secs, h->secs.v, nsecs * sizeof *secs);
	if (h->n > 0) {
		ui_sample cur = h->pending;
		cur.rate /= (double)h->n;
		secs[nsecs++] = cur;
	}
	int end = (int)nsecs;
	int first = QC_MAX(h->first, end - UI_CHART_SPAN);
	int sp = end - first;
	*span = sp;
	if (sp <= n) {
		for (int i = 0; i < sp; i++) {
			ui_sample s = secs[end - sp + i];
			cols[n - sp + i] = (ui_column){s.rate, s.readers};
		}
		free(secs);
		return 1;
	}
	double per = (double)sp / (double)n;
	for (int i = 0; i < n; i++) {
		double lo = fma((double)i, per, (double)first);
		double hi = lo + per;
		double sum = 0, w = 0;
		for (int k = (int)lo; k < end && (double)k < hi; k++) {
			double part = fmin(hi, (double)(k + 1)) - fmax(lo, (double)k);
			ui_sample s = secs[k];
			if (s.rate > 0 && part > 0) {
				sum = fma(s.rate, part, sum);
				w += part;
			}
			cols[i].readers = QC_MAX(cols[i].readers, secs[k].readers);
		}
		if (w > 0)
			cols[i].rate = sum / w;
	}
	free(secs);
	return per;
}
