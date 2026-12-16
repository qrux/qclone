/* render.c: one frame of the full-screen display, as lines. */
#include "ui/internal.h"

#include <math.h>

/* Go fuses a*b+c into one rounding on arm64, the macOS build; where it did,
 * the code here calls fma() itself, and nothing else may be fused. */
#pragma STDC FP_CONTRACT OFF

#define LABEL_W UI_LABEL_W

ui_line *ui_nl(renderer *r)
{
	ui_line *l = xcalloc(1, sizeof *l);
	l->color = r->f != NULL && r->f->color;
	vec_push(&r->all, l);
	return l;
}

const char *ui_keep(renderer *r, char *s)
{
	vec_push(&r->keep, s);
	return s;
}

static void renderer_free(renderer *r)
{
	for (size_t i = 0; i < r->all.n; i++) {
		sb_free(&r->all.v[i]->b);
		free(r->all.v[i]);
	}
	vec_free(&r->all);
	strvec_free(&r->keep);
}

static int imax(int a, int b) { return a > b ? a : b; }
static int imin(int a, int b) { return a < b ? a : b; }
static int ilen(const char *s) { return (int)strlen(s); }

/* clip cuts a line with color codes to w visible characters. */
static char *clip(const char *s, int w)
{
	sbuf b = {0};
	sb_add(&b, "");
	size_t len = strlen(s);
	int n = 0;
	bool esc = false;
	for (size_t i = 0; i < len;) {
		if (s[i] == 0x1b) {
			size_t j = i + 1;
			while (j < len && !((s[j] >= 'a' && s[j] <= 'z') || (s[j] >= 'A' && s[j] <= 'Z')))
				j++;
			if (j < len)
				j++;
			sb_addn(&b, s + i, j - i);
			esc = true;
			i = j;
			continue;
		}
		if (n == w)
			break;
		size_t size;
		ui_utf8_decode(s + i, len - i, &size);
		sb_addn(&b, s + i, size);
		n++;
		i += size;
	}
	if (esc)
		sb_add(&b, "\x1b[0m");
	return sb_take(&b);
}

const char *ui_mode_name(const char *m)
{
	if (ui_eq(m, "files-only"))
		return "scan, files only";
	if (ui_eq(m, "study"))
		return "mask study";
	if (ui_eq(m, "remove"))
		return "remove-revfs-xattrs";
	return status_str(m);
}

const char *ui_noun(int64_t n, const char *word, char *buf, size_t size)
{
	snprintf(buf, size, n == 1 ? "%s" : "%ss", word);
	return buf;
}

ui_text ui_plural(int64_t n, const char *word)
{
	ui_text t;
	if (n == 1)
		snprintf(t.s, sizeof t.s, "1 %s", word);
	else
		snprintf(t.s, sizeof t.s, "%lld %ss", (long long)n, word);
	return t;
}

ui_text ui_latency(int64_t d)
{
	ui_text t;
	if (d < NS_MS)
		ui_fmt_float(t.s, sizeof t.s, 0, 0, false, (double)d / 1e3);
	else if (d < 10 * NS_MS)
		ui_fmt_float(t.s, sizeof t.s, 0, 1, false, (double)d / 1e6);
	else if (d < NS_S)
		ui_fmt_float(t.s, sizeof t.s, 0, 0, false, (double)d / 1e6);
	else {
		ui_fmt_float(t.s, sizeof t.s, 0, 1, false, ui_dur_seconds(d));
		strcat(t.s, " s");
		return t;
	}
	strcat(t.s, d < NS_MS ? " us" : " ms");
	return t;
}

/* fl is Go's %.<prec>f of v. */
static ui_text fl(int prec, double v)
{
	ui_text t;
	ui_fmt_float(t.s, sizeof t.s, 0, prec, false, v);
	return t;
}

/* --- the header and totals ------------------------------------------------ */

/* mode_header is the header of a mode that walks folders without copying:
 * what it is, then its folder (or how many). */
static void mode_header(renderer *r, ui_line *l, line_vec *out)
{
	const status_snapshot *s = r->s;
	ui_line_add(l, ST_BOLD, ui_mode_name(s->mode));
	ui_line_add(l, ST_PLAIN, "  ");
	char state[64];
	snprintf(state, sizeof state, "elapsed %s", ui_clock(s->now - s->start).s);
	ui_style st = ST_PLAIN;
	if (s->canceled) {
		snprintf(state, sizeof state, "STOPPED after %s", ui_clock(s->now - s->start).s);
		st = ST_BYELLOW;
	} else if (s->done) {
		snprintf(state, sizeof state, "DONE in %s", ui_clock(s->now - s->start).s);
		st = ST_BGREEN;
	}
	const char *what = r->f->nsources == 1 ? r->f->sources[0] : ui_keep(r, xasprintf("%zu folders", r->f->nsources));
	char *c = ui_clean(what);
	ui_line_add(l, ST_BOLD, ui_keep(r, ui_trunc_left(c, imax(r->W - l->w - ilen(state) - 2, 8))));
	free(c);
	ui_line_right(l, st, state, r->W);
	vec_push(out, l);
	ui_line *rule = ui_nl(r);
	char *eqs = xmalloc((size_t)r->W + 1);
	memset(eqs, '=', (size_t)r->W);
	eqs[r->W] = 0;
	ui_line_add(rule, ST_GRAY, ui_keep(r, eqs));
	vec_push(out, rule);
}

static void header(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	ui_line *l = ui_nl(r);
	ui_line_add(l, ST_INVERSE, " qclone ");
	if (s->rescue)
		ui_line_add(l, ST_BRED, " rescue");
	ui_line_add(l, ST_PLAIN, "  ");
	if (status_str(s->mode)[0] != 0) {
		mode_header(r, l, out);
		return;
	}
	const char *src;
	if (r->f->nsources == 1)
		src = r->f->sources[0];
	else
		src = ui_keep(r, xasprintf("%zu sources", r->f->nsources));
	char state[64];
	snprintf(state, sizeof state, "elapsed %s", ui_clock(s->now - s->start).s);
	ui_style st = ST_PLAIN;
	if (s->canceled) {
		snprintf(state, sizeof state, "CANCELED after %s", ui_clock(s->now - s->start).s);
		st = ST_BYELLOW;
	} else if (s->done) {
		snprintf(state, sizeof state, "DONE in %s", ui_clock(s->now - s->start).s);
		st = ST_BGREEN;
	}
	int room = r->W - l->w - ilen(state) - 2 - ilen(" -> ");
	const char *a = ui_keep(r, ui_clean(src));
	const char *b = ui_keep(r, ui_clean(status_str(r->f->dst)));
	int la = ilen(a), lb = ilen(b);
	if (la + lb > room) {
		int half = room / 2;
		if (la <= half) {
			b = ui_keep(r, ui_trunc_left(b, room - la));
		} else if (lb <= half) {
			a = ui_keep(r, ui_trunc_left(a, room - lb));
		} else {
			a = ui_keep(r, ui_trunc_left(a, half));
			b = ui_keep(r, ui_trunc_left(b, room - half));
		}
	}
	ui_line_add(l, ST_BOLD, a);
	ui_line_add(l, ST_GRAY, " -> ");
	ui_line_add(l, ST_BOLD, b);
	ui_line_right(l, st, state, r->W);
	ui_line *rule = ui_nl(r);
	char *eqs = xmalloc((size_t)r->W + 1);
	memset(eqs, '=', (size_t)r->W);
	eqs[r->W] = 0;
	ui_line_add(rule, ST_GRAY, ui_keep(r, eqs));
	vec_push(out, l);
	vec_push(out, rule);
}

/* extra is the mode's own lines, under the totals: the first labeled. */
static void extra(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	const char *label = "";
	if (ui_eq(s->mode, "scan") || ui_eq(s->mode, "files-only"))
		label = " SCAN   ";
	else if (ui_eq(s->mode, "study"))
		label = " STUDY  ";
	else if (ui_eq(s->mode, "remove"))
		label = " XATTRS ";
	else if (ui_eq(s->mode, "survey"))
		label = " SURVEY ";
	for (size_t i = 0; i < s->extra.n; i++) {
		ui_line *l = ui_nl(r);
		if (i == 0)
			ui_line_add(l, ST_BCYAN, label);
		else
			ui_line_pad(l, LABEL_W);
		char *c = ui_clean(s->extra.v[i]);
		ui_line_add(l, ST_PLAIN, ui_keep(r, ui_trunc_right(c, imax(r->W - LABEL_W, 8))));
		free(c);
		vec_push(out, l);
	}
}

ui_text ui_rate_in(const status_snapshot *s, double v)
{
	if (ui_eq(s->unit, "entries")) {
		ui_text t;
		snprintf(t.s, sizeof t.s, "%s entries/s", ui_count(ui_f2i(v + 0.5)).s);
		return t;
	}
	return ui_rate(v);
}

/* total_entries is the totals of a mode that counts entries, not bytes: how
 * many it has done of how many there are, once the walk has found them all. */
static void total_entries(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	double frac = 0;
	if (s->done && !s->canceled)
		frac = 1;
	else if (!s->scanning && s->files_total > 0)
		frac = (double)s->files_done / (double)s->files_total;
	ui_line *l = ui_nl(r);
	ui_line_add(l, ST_BCYAN, " TOTAL  ");
	ui_bar(l, r->W - LABEL_W - 10, frac, ST_BGREEN, "#");
	ui_line_addf(l, ST_BOLD, "  %6s", ui_percent(frac).s);
	ui_line *st = ui_nl(r);
	ui_line_pad(st, LABEL_W);
	ui_line_add(st, ST_BOLD, ui_count(s->files_done).s);
	ui_line_add(st, ST_PLAIN, " entries");
	if (!s->scanning && s->files_total > 0)
		ui_line_addf(st, ST_PLAIN, " of %s", ui_count(s->files_total).s);
	if (s->scanning && !s->done) {
		ui_line_add(st, ST_GRAY, "   ");
		ui_line_add(st, ST_YELLOW, "walking...");
	}
	vec_push(out, l);
	vec_push(out, st);
}

static void total(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	if (ui_eq(s->unit, "entries")) {
		total_entries(r, out);
		return;
	}
	double frac = 0;
	if (s->bytes_total > 0)
		frac = (double)(s->bytes_done + s->bytes_failed) / (double)s->bytes_total;
	else if (s->done && !s->canceled)
		frac = 1;
	char eta[400] = "";
	if (s->done) {
	} else if (s->scanning) {
		snprintf(eta, sizeof eta, "ETA after scan");
	} else if (s->avg > 0) {
		int64_t rem = s->bytes_total - s->bytes_done - s->bytes_failed;
		snprintf(eta, sizeof eta, "ETA %s", ui_clock(ui_f2i((double)rem / s->avg * (double)NS_S)).s);
	} else {
		snprintf(eta, sizeof eta, "ETA --:--");
	}
	ui_line *l = ui_nl(r);
	ui_line_add(l, ST_BCYAN, " TOTAL  ");
	int tail = 2 + 6 + 2 + ilen(eta);
	ui_style fill = s->files_failed > 0 ? ST_BYELLOW : ST_BGREEN;
	ui_bar(l, r->W - LABEL_W - tail, frac, fill, "#");
	ui_line_addf(l, ST_BOLD, "  %6s", ui_percent(frac).s);
	if (eta[0] != 0) {
		ui_line_add(l, ST_PLAIN, "  ");
		ui_line_add(l, ST_PLAIN, eta);
	}

	ui_line *st = ui_nl(r);
	ui_line_pad(st, LABEL_W);
	ui_line_add(st, ST_BOLD, ui_bytes(s->bytes_done).s);
	ui_line_add(st, ST_PLAIN, " of ");
	ui_line_add(st, ST_PLAIN, ui_bytes(s->bytes_total).s);
	ui_line_add(st, ST_GRAY, "   ");
	ui_line_add(st, ST_BOLD, ui_count(s->files_done).s);
	ui_line_add(st, ST_PLAIN, " of ");
	ui_line_addf(st, ST_PLAIN, "%s files", ui_count(s->files_total).s);
	bool moded = status_str(s->mode)[0] != 0;
	if (s->files_skipped > 0) {
		const char *skipped = moded ? " unique sizes, not read" : " unchanged";
		ui_line_add(st, ST_GRAY, "   ");
		ui_line_addf(st, ST_PLAIN, "%s%s", ui_count(s->files_skipped).s, skipped);
		if (s->bytes_skipped > 0)
			ui_line_addf(st, ST_GRAY, " (%s)", ui_bytes(s->bytes_skipped).s);
	}
	if (s->files_failed > 0) {
		const char *failed = moded ? " unreadable or changed" : " failed";
		ui_line_add(st, ST_GRAY, "   ");
		ui_line_addf(st, ST_BRED, "%s%s", ui_count(s->files_failed).s, failed);
	}
	if (s->links > 0) {
		ui_line_add(st, ST_GRAY, "   ");
		ui_line_addf(st, ST_PLAIN, "%s links", ui_count(s->links).s);
	}
	if (s->scanning) {
		ui_line_add(st, ST_GRAY, "   ");
		ui_line_add(st, ST_YELLOW, moded ? "walking..." : "scanning...");
	}
	vec_push(out, l);
	vec_push(out, st);
	/* Rescue news gets its own line so it is never clipped off the end. */
	if (s->bytes_resumed > 0 || s->bad_ranges > 0) {
		ui_line *rl = ui_nl(r);
		ui_line_pad(rl, LABEL_W);
		if (s->bytes_resumed > 0)
			ui_line_addf(rl, ST_PLAIN, "%s resumed from an earlier run", ui_bytes(s->bytes_resumed).s);
		if (s->bad_ranges > 0) {
			if (s->bytes_resumed > 0)
				ui_line_add(rl, ST_GRAY, "   ");
			ui_line_addf(rl, ST_BRED, "%s unreadable (%s in %s)", ui_bytes(s->bad_bytes).s,
			             ui_plural(s->bad_ranges, "spot").s, ui_plural(s->bad_files, "file").s);
			if (s->rescue)
				ui_line_add(rl, ST_RED, ", zero-filled");
			else
				ui_line_add(rl, ST_RED, ", those files kept for a rerun");
		}
		vec_push(out, rl);
	}
}

/* --- the speed chart --------------------------------------------------------- */

static int chart_cols(renderer *r) { return r->W - LABEL_W - 1; }

static ui_line *speed_header(renderer *r)
{
	const status_snapshot *s = r->s;
	ui_line *l = ui_nl(r);
	ui_line_add(l, ST_BCYAN, " SPEED  ");
	bool moded = status_str(s->mode)[0] != 0;
	if (!s->rate_ok && s->done && s->bad_ranges > 0) {
		ui_line_add(l, ST_BYELLOW, "nothing new could be read");
	} else if (!s->rate_ok && s->done) {
		ui_line_add(l, ST_PLAIN, moded ? "nothing read" : "nothing to copy");
	} else if (s->done) {
		ui_line_add(l, ST_BOLD, ui_rate_in(s, s->avg).s);
		ui_line_add(l, ST_PLAIN, " avg");
		if (s->peak > 0) {
			ui_line_add(l, ST_GRAY, "   ");
			ui_line_addf(l, ST_PLAIN, "%s peak", ui_rate_in(s, s->peak).s);
		}
	} else if (!s->rate_ok) {
		ui_line_add(l, ST_BYELLOW, "starting...");
	} else {
		ui_line_add(l, ST_BGREEN, ui_rate_in(s, s->rate).s);
		ui_line_add(l, ST_PLAIN, " now");
		if (s->idle > 5 * NS_S && !s->done)
			ui_line_addf(l, ST_YELLOW, " (no read finished for %s)", ui_ago(s->idle).s);
		ui_line_add(l, ST_GRAY, "   ");
		ui_line_add(l, ST_BOLD, ui_rate_in(s, s->avg).s);
		ui_line_add(l, ST_PLAIN, " avg");
		if (s->peak > 0) {
			ui_line_add(l, ST_GRAY, "   ");
			ui_line_addf(l, ST_PLAIN, "%s peak", ui_rate_in(s, s->peak).s);
		}
	}
	int n = chart_cols(r), span;
	ui_column *cols = xcalloc((size_t)n, sizeof *cols);
	double per = ui_history_window(r->h, n, cols, &span);
	free(cols);
	if (span > 0) {
		ui_text each;
		if (per >= 90) {
			each = fl(1, per / 60);
			strcat(each.s, "m");
		} else if (per < 9.95 && per != trunc(per)) {
			each = fl(1, per);
			strcat(each.s, "s");
		} else {
			each = fl(0, per);
			strcat(each.s, "s");
		}
		char *t = xasprintf("log scale, last %s, %s per column", ui_span((int64_t)span * NS_S).s, each.s);
		ui_line_right(l, ST_GRAY, t, r->W);
		free(t);
	}
	return l;
}

char ui_glyph(double f)
{
	if (f >= 1 - 1e-9)
		return ':';
	if (f > 0)
		return '.';
	return ' ';
}

typedef struct {
	ui_style st;
	char ch;
} cell;

static void emit(ui_line *l, const cell *cells, int n)
{
	char *b = xmalloc((size_t)n + 1);
	for (int i = 0; i < n;) {
		int j = i, k = 0;
		while (j < n && strcmp(cells[j].st, cells[i].st) == 0)
			b[k++] = cells[j++].ch;
		b[k] = 0;
		ui_line_add(l, cells[i].st, b);
		i = j;
	}
	free(b);
}

void ui_ladder(double lo, double hi, int rows, double *b)
{
	if (rows < 1)
		rows = 1;
	if (hi < lo * 2) {
		double mid = sqrt(lo * hi);
		lo = mid / M_SQRT2;
		hi = mid * M_SQRT2;
	}
	double step = ui_go_log(hi / lo) / (double)rows;
	for (int i = 0; i <= rows; i++)
		b[i] = lo * ui_go_exp(step * (double)i);
	b[rows] = hi;
}

static void chart(renderer *r, int rows, int reader_rows, line_vec *out)
{
	int ncols = chart_cols(r), span;
	ui_column *cs = xcalloc((size_t)ncols, sizeof *cs);
	ui_history_window(r->h, ncols, cs, &span);
	/* The scale follows the columns on screen: as fast and slow stretches
	 * scroll in and out (or are averaged into wider columns), the axis and
	 * the bars change with them. Only the chart's height is kept (render). */
	double lo = INFINITY, hi = 0;
	int max_r = 1;
	for (int i = 0; i < ncols; i++) {
		if (cs[i].rate > 0) {
			lo = fmin(lo, cs[i].rate);
			hi = fmax(hi, cs[i].rate);
		}
		if (cs[i].readers > max_r)
			max_r = cs[i].readers;
	}
	cell *cells = xcalloc((size_t)ncols, sizeof *cells);
	ui_text bottom = {""};
	if (hi == 0) {
		for (int i = 0; i < rows; i++) {
			ui_line *l = ui_nl(r);
			ui_line_addf(l, ST_GRAY, "%6s |", "");
			if (i == rows / 2) {
				if (r->s->done)
					ui_line_add(l, ST_GRAY, "  no data was read");
				else
					ui_line_add(l, ST_GRAY, "  waiting for the first chunk to land");
			}
			vec_push(out, l);
		}
	} else {
		double *b = xcalloc((size_t)QC_MAX(rows, 1) + 1, sizeof *b);
		ui_ladder(lo / 1.2, hi * 1.02, rows, b);
		int nb = QC_MAX(rows, 1) + 1;
		bottom = ui_short(b[0]);
		for (int row = nb - 2; row >= 0; row--) {
			double rlo = ui_go_log(b[row]), rhi = ui_go_log(b[row + 1]);
			ui_line *l = ui_nl(r);
			ui_line_addf(l, ST_GRAY, "%6s |", ui_short(b[row + 1]).s);
			for (int i = 0; i < ncols; i++) {
				cells[i] = (cell){ST_PLAIN, ' '};
				if (cs[i].rate <= 0)
					continue;
				double f = (ui_go_log(cs[i].rate) - rlo) / (rhi - rlo);
				if (f > 1)
					f = 1;
				ui_style st = ST_BGREEN;
				double ratio = cs[i].rate / hi;
				if (ratio < 0.02)
					st = ST_BRED;
				else if (ratio < 0.25)
					st = ST_BYELLOW;
				cells[i] = (cell){st, ui_glyph(f)};
			}
			emit(l, cells, ncols);
			vec_push(out, l);
		}
		free(b);
	}
	sbuf ax = {0};
	sb_printf(&ax, "%6s +", bottom.s);
	int dashes = reader_rows > 0 ? ncols - 10 : ncols;
	for (int i = 0; i < dashes; i++)
		sb_addc(&ax, '-');
	if (reader_rows > 0)
		sb_add(&ax, " readers -");
	ui_line *axis = ui_nl(r);
	ui_line_add(axis, ST_GRAY, sb_str(&ax));
	sb_free(&ax);
	vec_push(out, axis);
	for (int row = reader_rows - 1; row >= 0; row--) {
		char label[24] = "";
		if (row == reader_rows - 1)
			snprintf(label, sizeof label, "%d", max_r);
		else if (row == 0)
			snprintf(label, sizeof label, "1");
		ui_line *l = ui_nl(r);
		ui_line_addf(l, ST_GRAY, "%6s |", label);
		double per = (double)max_r / (double)reader_rows;
		for (int i = 0; i < ncols; i++) {
			cells[i] = (cell){ST_PLAIN, ' '};
			if (cs[i].readers > 0)
				cells[i] = (cell){ST_CYAN, ui_glyph(fmin(1, fma(-(double)row, per, (double)cs[i].readers) / per))};
		}
		emit(l, cells, ncols);
		vec_push(out, l);
	}
	free(cells);
	free(cs);
}

/* --- the reads and the tuners ------------------------------------------------ */

char *ui_readers_text(const status_snapshot *s)
{
	struct {
		int n;
		const char *what;
	} p[] = {{s->in_fly, "flying"}, {s->in_slow, "slow"}, {s->in_try, "trying"}, {s->in_probe, "probing"}};
	sbuf b = {0};
	for (size_t i = 0; i < QC_LEN(p); i++) {
		if (p[i].n > 0) {
			if (b.n > 0)
				sb_add(&b, " + ");
			sb_printf(&b, "%d %s", p[i].n, p[i].what);
		}
	}
	if (b.n == 0) {
		sb_free(&b);
		return xstrdup("no reads in flight");
	}
	sb_printf(&b, " x %s", ui_chunk(s->chunk).s);
	return sb_take(&b);
}

ui_text ui_queue_text(const status_snapshot *s)
{
	ui_text t;
	if (ui_eq(s->queue_how, "measured"))
		snprintf(t.s, sizeof t.s, "queue %d, measured", s->queue);
	else if (ui_eq(s->queue_how, "default"))
		snprintf(t.s, sizeof t.s, "queue %d, not measured", s->queue);
	else
		snprintf(t.s, sizeof t.s, "queue %d", s->queue);
	return t;
}

static ui_text trial_text(int from, int to, const char *what)
{
	ui_text t;
	snprintf(t.s, sizeof t.s, "%s %s %d -> %d", to < from ? "fewer" : "more", what, from, to);
	return t;
}

static char *decision_text(const tuner_decision *d, const char *what, ui_style *st)
{
	ui_text t = trial_text(d->from, d->to, what);
	const char *wt = t.s;
	*st = ST_PLAIN;
	if (strcmp(d->note, "kept") == 0) {
		*st = ST_GREEN;
		return xasprintf("%s: %s, kept", wt, ui_gain(d->gain).s);
	}
	if (strcmp(d->note, "not kept") == 0) {
		if (d->gain >= 0)
			return xasprintf("%s: %s, not worth it", wt, ui_gain(d->gain).s);
		return xasprintf("%s: %s, slower", wt, ui_gain(d->gain).s);
	}
	if (strcmp(d->note, "too few flying reads") == 0) {
		*st = ST_GRAY;
		return xasprintf("too few reads to test %s", wt);
	}
	if (strcmp(d->note, "starved") == 0) {
		*st = ST_GRAY;
		return xasprintf("not enough work to test %s", wt);
	}
	return xasprintf("%s: %s", wt, d->note);
}

/* arm shows one arm of a test: its number and its rate, or that it's still
 * being measured. */
static void arm(ui_line *l, int n, double rate, bool final)
{
	if (final)
		ui_line_addf(l, ST_PLAIN, " [%d: %s]", n, ui_rate(rate).s);
	else if (rate > 0)
		ui_line_addf(l, ST_BYELLOW, " [%d: measuring, %s]", n, ui_rate(rate).s);
	else
		ui_line_addf(l, ST_BYELLOW, " [%d: measuring]", n);
}

/* tuner_line shows one tuner: its number and state, the test in progress
 * with each arm's rate, or else its last verdict. */
static ui_line *tuner_line(renderer *r, const char *label, const tuner_status *st, const char *what, const char *off)
{
	ui_line *l = ui_nl(r);
	ui_line_add(l, ST_BCYAN, label);
	const char *mode = st->mode;
	if (r->s->done && strcmp(mode, "fixed") != 0 && strcmp(mode, "off") != 0)
		mode = "done";
	if (strcmp(mode, "off") == 0) {
		ui_line_add(l, ST_GRAY, off);
		return l;
	}
	if (strcmp(mode, "fixed") == 0) {
		ui_line_addf(l, ST_PLAIN, "%d, fixed", st->readers);
		return l;
	}
	if (strcmp(mode, "warming up") == 0) {
		ui_line_addf(l, ST_PLAIN, "%d, warming up", st->readers);
		return l;
	}
	if (strcmp(mode, "measuring") == 0) {
		ui_line_addf(l, ST_PLAIN, "%d, measuring", st->base);
		arm(l, st->base, st->rate, false);
		return l;
	}
	if (strcmp(mode, "testing") == 0) {
		ui_line_add(l, ST_PLAIN, "testing ");
		ui_line_add(l, ST_BYELLOW, trial_text(st->base, st->candidate, what).s);
		arm(l, st->base, st->base_rate, true);
		arm(l, st->candidate, st->rate, false);
		return l;
	}
	if (strcmp(mode, "waiting for work") == 0) {
		ui_line_addf(l, ST_PLAIN, "%d", st->readers);
		ui_line_add(l, ST_GRAY, ", waiting for work");
	} else if (strcmp(mode, "done") == 0) {
		ui_line_addf(l, ST_PLAIN, "%d, after %s", st->readers, ui_plural(st->changes, "change").s);
	} else {
		ui_line_addf(l, ST_PLAIN, "%d, holding", st->readers);
		if (st->next_check > NS_S)
			ui_line_addf(l, ST_GRAY, " (next check in %s)", ui_ago(st->next_check).s);
	}
	if (st->nhistory > 0) {
		const tuner_decision *d = &st->history[st->nhistory - 1];
		ui_style sty;
		char *txt = decision_text(d, what, &sty);
		ui_line_add(l, ST_GRAY, "   last: ");
		ui_line_add(l, sty, txt);
		ui_line_addf(l, ST_GRAY, ", %s ago", ui_ago(r->s->now - r->s->start - d->at).s);
		free(txt);
	}
	return l;
}

/* probes: how many are out, how far the current pass over the slow regions
 * has got, and what they've found. */
static ui_line *probes(renderer *r)
{
	const status_snapshot *s = r->s;
	ui_line *l = ui_nl(r);
	char nb[32];
	ui_line_add(l, ST_BCYAN, " PROBES ");
	ui_line_addf(l, ST_PLAIN, "%d out", s->in_probe);
	if (s->sweep_of > 0) {
		ui_line_addf(l, ST_PLAIN, "   pass %d: ", s->sweep);
		ui_line_add(l, ST_BOLD, ui_percent((double)s->sweep_done / (double)s->sweep_of).s);
		ui_line_addf(l, ST_PLAIN, " of %s slow %s", ui_count(s->sweep_of).s, ui_noun(s->sweep_of, "region", nb, sizeof nb));
	}
	ui_line_addf(l, ST_GRAY, "   %s probed, ", ui_count(s->probed).s);
	if (s->probed_fresh > 0)
		ui_line_addf(l, ST_BGREEN, "%s fresh", ui_count(s->probed_fresh).s);
	else
		ui_line_add(l, ST_GRAY, "none fresh");
	return l;
}

/* tuner is three lines, four once probing has begun: what's in flight and
 * the queue; the flying reads' tuner (W); the slow lane's (R), or while slow
 * work fills the queue, how much of it; the probes. */
static void tuner_lines(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	ui_line *head = ui_nl(r);
	ui_line_add(head, ST_BCYAN, " READS  ");
	ui_line_add(head, ST_BOLD, ui_keep(r, ui_readers_text(s)));
	if (s->stuck > 0)
		ui_line_addf(head, ST_PLAIN, ", %d stuck", s->stuck);
	char right[UI_TEXT + 64];
	snprintf(right, sizeof right, "%s", ui_queue_text(s).s);
	if (s->quarantined > 0) {
		char nb[32];
		char q[UI_TEXT + 64];
		snprintf(q, sizeof q, "%s %s quarantined, %s", ui_count(s->quarantined).s,
		         ui_noun(s->quarantined, "region", nb, sizeof nb), right);
		snprintf(right, sizeof right, "%s", q);
	}
	if (head->w + 3 + ilen(right) <= r->W)
		ui_line_right(head, ST_GRAY, right, r->W);
	ui_line *fly = tuner_line(r, " FLYING ", &s->tuner, "flying reads", "");
	ui_line *slow;
	if (s->filling) {
		slow = ui_nl(r);
		ui_line_add(slow, ST_BCYAN, " SLOW   ");
		ui_line_add(slow, ST_PLAIN, "filling the queue");
		ui_line_addf(slow, ST_GRAY, ": everything's been tried and nothing is fresh; probes first on %d slots", s->reserve);
	} else {
		slow = tuner_line(r, " SLOW   ", &s->slow_tuner, "slow reads", "no slow lane: the queue is too short to keep one");
	}
	vec_push(out, head);
	vec_push(out, fly);
	vec_push(out, slow);
	if (s->sweep > 0)
		vec_push(out, probes(r));
}

/* v8_lines are the scan's healthy-drive reader (qclone v8, Figure 3): the
 * reads in flight against the target and, when short, which limit; R's
 * tuner, which holds while there's a shortfall (Behavior 5, tuner honesty);
 * the workers, their busy share and the hold. */
static void v8_lines(renderer *r, line_vec *out)
{
	const status_v8 *v = &r->s->v8;
	ui_line *head = ui_nl(r);
	ui_line_add(head, ST_BCYAN, " READS   ");
	ui_line_addf(head, ST_BOLD, "%d flying of %d x %s", v->actual, v->target, ui_chunk(v->read_size).s);
	if (v->shortfall[0] != 0 && !r->s->done)
		ui_line_addf(head, ST_YELLOW, "   short: %s", v->shortfall);
	else
		ui_line_add(head, ST_GRAY, "   no shortfall");
	vec_push(out, head);
	ui_line *fly;
	if (v->shortfall[0] != 0 && !r->s->done && strcmp(v->tuner.mode, "fixed") != 0) {
		fly = ui_nl(r);
		ui_line_add(fly, ST_BCYAN, " FLYING  ");
		ui_line_addf(fly, ST_PLAIN, "%d", v->tuner.readers);
		ui_line_addf(fly, ST_GRAY, ", waiting: shortfall (%s)", v->shortfall);
	} else {
		fly = tuner_line(r, " FLYING  ", &v->tuner, "flying reads", "");
	}
	vec_push(out, fly);
	ui_line *w = ui_nl(r);
	ui_line_add(w, ST_BCYAN, " WORKERS ");
	if (v->pcores)
		ui_line_addf(w, ST_PLAIN, "%d on P-cores", v->workers);
	else
		ui_line_addf(w, ST_PLAIN, "%d", v->workers);
	ui_line_addf(w, ST_PLAIN, "   busy %s", ui_percent(v->busy).s);
	ui_line_addf(w, ST_GRAY, "   hold %s / %s", ui_bytes(v->hold).s, ui_bytes(v->hold_cap).s);
	vec_push(out, w);
}

/* --- the disks ------------------------------------------------------------------ */

static const char *medium(const char *m)
{
	if (strcmp(m, "Solid State") == 0)
		return "SSD";
	if (strcmp(m, "Rotational") == 0)
		return "HDD";
	return m;
}

static void disk_name(ui_line *l, const status_device_view *d)
{
	const char *role = "";
	if (strcmp(d->role, "source") == 0)
		role = " SOURCE ";
	else if (strcmp(d->role, "dest") == 0)
		role = " DEST   ";
	else if (strcmp(d->role, "source+dest") == 0)
		role = " DISK   ";
	ui_line_add(l, ST_BCYAN, role);
	ui_line_add(l, ST_BOLD, d->info.name);
	const char *parts[] = {d->info.model, d->info.interconnect, medium(d->info.medium)};
	sbuf b = {0};
	sb_add(&b, "  ");
	bool any = false;
	for (size_t i = 0; i < QC_LEN(parts); i++) {
		if (parts[i][0] != 0) {
			if (any)
				sb_add(&b, ", ");
			sb_add(&b, parts[i]);
			any = true;
		}
	}
	ui_line_add(l, ST_PLAIN, sb_str(&b));
	sb_free(&b);
	/* An SSD written to without TRIM slows to a crawl once its spare
	 * blocks run out; macOS sends it to non-Apple SSDs only after
	 * `sudo trimforce enable` and a restart. */
	if (strcmp(d->role, "source") != 0 && strcmp(d->info.medium, "Solid State") == 0 && d->info.trim_known &&
	    !d->info.trim)
		ui_line_add(l, ST_BYELLOW, ", no TRIM (sudo trimforce enable)");
}

static void disk_stats(ui_line *m, const status_device_view *d, const status_v8 *v8)
{
	/* v8 (Behavior 5.6): qclone's own reads beside the whole device's */
	if (v8 != NULL && v8->on && strcmp(d->role, "source") == 0 && v8->own_rate_ok) {
		ui_line_add(m, ST_PLAIN, "qclone ");
		ui_line_add(m, ST_BOLD, ui_rate(v8->own_rate).s);
		ui_line_add(m, ST_PLAIN, "   device ");
	}
	if (!d->ok) {
		ui_line_add(m, ST_GRAY, "measuring...");
		return;
	}
	if (d->idle) {
		ui_line_addf(m, ST_GRAY, "idle for %s", ui_ago(d->window).s);
		if (d->errors > 0 || d->retries > 0)
			ui_line_addf(m, ST_BRED, "  errors %llu  retries %llu", (unsigned long long)d->errors,
			             (unsigned long long)d->retries);
		return;
	}
	const devstat_rates *rt = &d->rates;
	bool dest = strcmp(d->role, "dest") == 0, source = strcmp(d->role, "source") == 0;
	if (!dest) {
		ui_line_add(m, ST_PLAIN, "read ");
		ui_line_add(m, ST_BOLD, ui_rate(rt->read_bps).s);
		ui_line_addf(m, ST_PLAIN, ", %s ops/s", fl(0, rt->read_iops).s);
		if (rt->read_iops >= 1) /* bytes per command: what macOS cut the reads to */
			ui_line_addf(m, ST_PLAIN, " of %s", ui_op_size(rt->read_bps / rt->read_iops).s);
		if (rt->read_latency > 0)
			ui_line_addf(m, ST_PLAIN, "  %s each", ui_latency(rt->read_latency).s);
	}
	if (!source) {
		if (!dest)
			ui_line_add(m, ST_GRAY, "   ");
		ui_line_add(m, ST_PLAIN, "write ");
		ui_line_add(m, ST_BOLD, ui_rate(rt->write_bps).s);
		ui_line_addf(m, ST_PLAIN, ", %s ops/s", fl(0, rt->write_iops).s);
	}
	ui_line_addf(m, ST_PLAIN, "  queue %s", fl(1, rt->queue_depth).s);
	ui_style es = (d->errors > 0 || d->retries > 0) ? ST_BRED : ST_GRAY;
	ui_line_addf(m, es, "  errors %llu  retries %llu", (unsigned long long)d->errors, (unsigned long long)d->retries);
}

static void disks(renderer *r, line_vec *out)
{
	const status_device_vec *dv = &r->s->devices;
	line_vec single = {0};
	bool fits = true;
	for (size_t i = 0; i < dv->n; i++) {
		ui_line *one = ui_nl(r);
		disk_name(one, &dv->v[i]);
		ui_line_add(one, ST_PLAIN, "   ");
		disk_stats(one, &dv->v[i], &r->s->v8);
		fits = fits && one->w <= r->W;
		vec_push(&single, one);
	}
	if (fits) {
		for (size_t i = 0; i < single.n; i++)
			vec_push(out, single.v[i]);
		vec_free(&single);
		return;
	}
	vec_free(&single);
	for (size_t i = 0; i < dv->n; i++) {
		ui_line *l = ui_nl(r), *m = ui_nl(r);
		ui_line_pad(m, LABEL_W);
		disk_name(l, &dv->v[i]);
		disk_stats(m, &dv->v[i], &r->s->v8);
		vec_push(out, l);
		vec_push(out, m);
	}
}

/* --- the files ------------------------------------------------------------------ */

typedef struct {
	const status_active *a;
	double frac;
	ui_text rate, left, size;
	ui_style rate_st, num, name, fill;
} file_row;

static void files(renderer *r, int room, line_vec *out)
{
	const status_snapshot *s = r->s;
	ui_line *head = ui_nl(r);
	ui_line_add(head, ST_BCYAN, " FILES  ");
	size_t n = s->active.n;
	bool entries = ui_eq(s->unit, "entries");
	if (n > 0 && entries) {
		ui_line_add(head, ST_PLAIN, "working on");
	} else if (s->v8.on) {
		ui_line_addf(head, ST_PLAIN, "%d open of %d, oldest first", s->v8.open, s->v8.open_cap);
	} else if (n > 0) {
		ui_line_addf(head, ST_PLAIN, "%s on %s", ui_plural(s->reading, "read").s, ui_plural((int64_t)n, "file").s);
		int q = 0;
		for (size_t i = 0; i < n; i++)
			if (s->active.v[i].quarantined)
				q++;
		if (q > 0)
			ui_line_addf(head, ST_GRAY, ", %d quarantined", q);
	} else if (s->done) {
		ui_line_add(head, ST_PLAIN, "finished");
	} else if (s->scanning) {
		ui_line_add(head, ST_YELLOW, "scanning...");
	} else {
		ui_line_add(head, ST_GRAY, "idle");
	}
	vec_push(out, head);
	if (room < 2)
		return;
	if (entries) { /* the entry in hand: no bytes, no bar */
		for (size_t i = 0; i < n; i++) {
			if ((int)i >= room - 1)
				break;
			ui_line *l = ui_nl(r);
			char *c = ui_clean(status_str(s->active.v[i].show));
			char *fp = ui_fit_path(c, r->W - 2);
			ui_line_addf(l, ST_PLAIN, "  %s", fp);
			free(fp);
			free(c);
			vec_push(out, l);
		}
		return;
	}
	size_t show = n;
	if ((long)show > room - 1) {
		long sh = room - 2;
		if (sh < 1)
			sh = 1;
		show = (size_t)sh;
	}
	int bar_w = r->W < 90 ? 12 : 22;
	/* Furthest along first; quarantined files sink after a while. A file
	 * that's quarantined, or has no read in flight (parked behind others),
	 * is grayed out; one that was slow and is reading fresh data again is
	 * green, until it's quarantined again.
	 *
	 * The rate and size columns are right-aligned to the widest value on
	 * screen: rates with one decimal and units of one width; the bytes each
	 * file has left to copy (what the slow lane picks by) in MB with
	 * thousands commas (kB under 1 MB), as wide as 99 TB; then "/" and its
	 * size, short. */
	size_t *order = xmalloc((n + 1) * sizeof *order);
	if (s->v8.on) { /* oldest-opened first, as given, so a stall sits at the top */
		for (size_t i = 0; i < n; i++)
			order[i] = i;
	} else {
		ui_history_sort_files(r->h, s->active.v, n, order);
	}
	file_row *rows = xcalloc(show + 1, sizeof *rows);
	/* the rate column is as wide as a rate even when none shows, so it never moves */
	int w_rate = ilen(ui_rate_col(0).s), w_left = 0, w_size = 0;
	for (size_t i = 0; i < show; i++) {
		const status_active *a = &s->active.v[order[i]];
		file_row *w = &rows[i];
		w->a = a;
		if (s->v8.on) /* how much is in flight or waiting, not what's left */
			snprintf(w->left.s, sizeof w->left.s, "window %s", ui_bytes(a->window).s);
		else
			w->left = ui_left_col(a->size - a->done > 0 ? a->size - a->done : 0);
		w->size = ui_size_col(a->size);
		if (a->size > 0)
			w->frac = (double)a->done / (double)a->size;
		bool idle = a->quarantined || !a->reading;
		w->fill = ST_GREEN;
		w->num = ST_BOLD;
		w->name = ST_PLAIN;
		if (a->recovered) {
			w->fill = ST_GREEN;
			w->num = ST_BGREEN;
			w->name = ST_GREEN;
		} else if (idle) {
			w->fill = w->num = w->name = ST_GRAY;
		}
		if (a->rate_ok) {
			w->rate = ui_rate_col(a->rate);
			w->rate_st = w->num;
		} else if (a->age < 1500 * NS_MS) {
			snprintf(w->rate.s, sizeof w->rate.s, "starting");
			w->rate_st = ST_GRAY;
		} else {
			snprintf(w->rate.s, sizeof w->rate.s, "wait %s", ui_ago(a->age).s);
			w->rate_st = idle ? ST_GRAY : ST_YELLOW;
		}
		w_rate = imax(w_rate, ilen(w->rate.s));
		w_left = imax(w_left, ilen(w->left.s));
		w_size = imax(w_size, ilen(w->size.s));
	}
	for (size_t i = 0; i < show; i++) {
		file_row *w = &rows[i];
		ui_line *l = ui_nl(r);
		ui_line_add(l, ST_PLAIN, "  ");
		ui_bar(l, bar_w, w->frac, w->fill, "-");
		ui_line_addf(l, w->name, " %6s  ", ui_percent(w->frac).s);
		ui_line_addf(l, w->rate_st, "%*s", w_rate, w->rate.s);
		if (s->v8.on)
			ui_line_addf(l, ST_GRAY, "  %*s   %*s  ", w_left, w->left.s, w_size, w->size.s);
		else
			ui_line_addf(l, ST_GRAY, "  %*s / %*s  ", w_left, w->left.s, w_size, w->size.s);
		char *c = ui_clean(status_str(w->a->show));
		ui_line_add(l, w->name, ui_keep(r, ui_fit_path(c, r->W - l->w)));
		free(c);
		vec_push(out, l);
	}
	if (show < n) {
		ui_line *l = ui_nl(r);
		ui_line_addf(l, ST_GRAY, "  ... and %zu more", n - show);
		vec_push(out, l);
	}
	free(rows);
	free(order);
}

static void errors_lines(renderer *r, line_vec *out)
{
	const status_snapshot *s = r->s;
	if (s->v8.on) { /* v8: any stall on a healthy drive is a failure in the tests */
		ui_line *st = ui_nl(r);
		ui_line_add(st, ST_BCYAN, " STALLS ");
		if (s->v8.stalls == 0)
			ui_line_add(st, ST_GRAY, "0");
		else
			ui_line_addf(st, ST_BRED, "%s (%d now): records in the error file", ui_count(s->v8.stalls).s,
			             s->v8.stalled_now);
		vec_push(out, st);
	}
	ui_line *l = ui_nl(r);
	ui_line_add(l, ST_BCYAN, " ERRORS ");
	vec_push(out, l);
	if (s->errors == 0) {
		ui_line_add(l, ST_GRAY, "none");
		return;
	}
	ui_line_add(l, ST_BRED, ui_count(s->errors).s);
	ui_line_add(l, ST_PLAIN, " -> ");
	char *c = ui_clean(status_str(s->error_file));
	ui_line_add(l, ST_BOLD, ui_keep(r, ui_trunc_left(c, r->W - l->w - 4)));
	free(c);
	ui_line *m = ui_nl(r);
	ui_line_pad(m, LABEL_W);
	ui_line_add(m, ST_GRAY, "last: ");
	c = ui_clean(status_str(s->last_error));
	ui_line_add(m, ST_RED, ui_keep(r, ui_trunc_right(c, r->W - m->w)));
	free(c);
	vec_push(out, m);
}

static ui_line *footer(renderer *r)
{
	ui_line *l = ui_nl(r);
	if (r->s->done)
		return l;
	const char *text = " Ctrl-C stops cleanly (reads in flight finish, partial files are removed); twice quits now";
	const char *m = status_str(r->s->mode);
	if (strcmp(m, "scan") == 0 || strcmp(m, "files-only") == 0 || strcmp(m, "study") == 0)
		text = " Ctrl-C stops cleanly and writes what was counted, marked partial; twice stops waiting for reads; three times quits now";
	else if (strcmp(m, "remove") == 0)
		text = " Ctrl-C stops after the entry in hand; what was removed stays removed, and a rerun finishes";
	else if (strcmp(m, "survey") == 0)
		text = " Ctrl-C stops";
	ui_line_add(l, ST_GRAY, ui_keep(r, ui_trunc_right(text, r->W)));
	return l;
}

/* --- the frame -------------------------------------------------------------------- */

static void append(line_vec *out, const line_vec *ls)
{
	for (size_t i = 0; i < ls->n; i++)
		vec_push(out, ls->v[i]);
}

strvec ui_render(const ui_frame *f, const status_snapshot *s, ui_history *h)
{
	int W = f->w;
	if (W > 160)
		W = 160;
	if (W < 20)
		W = 20;
	ui_history *own = NULL;
	if (h == NULL)
		h = own = ui_history_new(s->start);
	renderer rr = {.f = f, .s = s, .h = h, .W = W}, *r = &rr;

	line_vec top = {0}, tun = {0}, dsk = {0}, errs = {0}, out = {0};
	header(r, &top);
	total(r, &top);
	extra(r, &top);
	if (s->v8.on)
		v8_lines(r, &tun);
	else
		tuner_lines(r, &tun);
	if (ui_eq(s->mode, "remove") || ui_eq(s->mode, "survey")) {
		tun.n = 0; /* no file data is read */
	} else if (status_str(s->phase)[0] != 0) {
		tun.n = 0; /* a spinning source: v5's lanes don't run */
		ui_spinner(r, &tun);
	}
	ui_v6(r, &tun);
	disks(r, &dsk);
	errors_lines(r, &errs);
	int n_active = (int)QC_MIN(s->active.n, (size_t)4);

	/* Height: the chart gets what's left after everything else and a few
	 * file lines, and keeps it: its height only grows during a run, so it
	 * doesn't jump as files come and go. The file list gives up lines
	 * instead, down to one; only a terminal too small for that shrinks the
	 * chart. */
	int H = f->h;
	int fixed = (int)top.n + 1 + 1 + 1 + (int)tun.n + 1 + (int)dsk.n + 1 + 1 + n_active + 1 + (int)errs.n + 1;
	if (tun.n == 0)
		fixed--;
	int tall = H - fixed - 1; /* the chart's rows and the readers strip's */
	int most = tall + imax(n_active - 1, 0);
	tall = imax(tall, h->chart_room);
	tall = imin(imin(tall, most), 12 + 3);
	h->chart_room = tall;
	int reader_rows = 3;
	int chart_rows = tall - reader_rows;
	if (chart_rows < 4) {
		reader_rows = 0;
		chart_rows = tall;
	}

	append(&out, &top);
	vec_push(&out, ui_nl(r));
	vec_push(&out, speed_header(r));
	if (chart_rows >= 2)
		chart(r, chart_rows, reader_rows, &out);
	vec_push(&out, ui_nl(r));
	if (tun.n > 0) {
		append(&out, &tun);
		vec_push(&out, ui_nl(r));
	}
	append(&out, &dsk);
	vec_push(&out, ui_nl(r));
	int room = H - (int)out.n - 1 - (int)errs.n - 1;
	files(r, room, &out);
	vec_push(&out, ui_nl(r));
	append(&out, &errs);
	if ((int)out.n < H)
		vec_push(&out, footer(r));
	if ((int)out.n > H && H > 0)
		out.n = (size_t)H;

	strvec lines = {0};
	for (size_t i = 0; i < out.n; i++) {
		const char *t = sb_str(&out.v[i]->b);
		if (out.v[i]->w > W)
			vec_push(&lines, clip(t, W));
		else
			strvec_push(&lines, t);
	}
	vec_free(&top);
	vec_free(&tun);
	vec_free(&dsk);
	vec_free(&errs);
	vec_free(&out);
	renderer_free(r);
	ui_history_free(own);
	return lines;
}
