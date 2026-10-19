/* tui.c: the full-screen display on the terminal, the --plain status line,
 * and the summary printed when qclone ends. */
#include "ui/internal.h"

#include <unistd.h>

/* --- the TUI --------------------------------------------------------------- */

struct ui_tui {
	pthread_mutex_t mu;
	int out;
	ui_frame frame; /* its strings are copies, owned here */
	char **sources;
	char *dst;
	ui_history *hist;
	bool started;
};

ui_tui *ui_tui_new(int fd, const ui_frame *frame, ui_history *hist)
{
	ui_tui *t = xcalloc(1, sizeof *t);
	pthread_mutex_init(&t->mu, NULL);
	t->out = fd;
	t->hist = hist;
	t->frame = *frame;
	t->sources = xcalloc(frame->nsources + 1, sizeof *t->sources);
	for (size_t i = 0; i < frame->nsources; i++)
		t->sources[i] = xstrdup(frame->sources[i]);
	t->dst = xstrdup(status_str(frame->dst));
	t->frame.sources = (const char *const *)t->sources;
	t->frame.dst = t->dst;
	return t;
}

void ui_tui_free(ui_tui *t)
{
	if (t == NULL)
		return;
	for (size_t i = 0; i < t->frame.nsources; i++)
		free(t->sources[i]);
	free(t->sources);
	free(t->dst);
	pthread_mutex_destroy(&t->mu);
	free(t);
}

static void tui_size(ui_tui *t, int *w, int *h)
{
	ui_size(t->out, w, h);
	if (*w <= 0 || *h <= 0) {
		*w = 100;
		*h = 40;
	}
}

static void put(int fd, const char *s) { write_all(fd, s, strlen(s)); }

void ui_tui_start(ui_tui *t)
{
	pthread_mutex_lock(&t->mu);
	put(t->out, "\x1b[?1049h\x1b[?25l\x1b[H\x1b[2J");
	t->started = true;
	pthread_mutex_unlock(&t->mu);
}

void ui_tui_draw(ui_tui *t, const status_snapshot *s)
{
	pthread_mutex_lock(&t->mu);
	if (!t->started) {
		pthread_mutex_unlock(&t->mu);
		return;
	}
	ui_frame f = t->frame;
	tui_size(t, &f.w, &f.h);
	strvec lines = ui_render(&f, s, t->hist);
	sbuf b = {0};
	sb_add(&b, "\x1b[?2026h\x1b[H");
	for (size_t i = 0; i < lines.n; i++) {
		sb_add(&b, lines.v[i]);
		sb_add(&b, "\x1b[K");
		if (i + 1 < lines.n)
			sb_add(&b, "\r\n");
	}
	sb_add(&b, "\x1b[J\x1b[?2026l");
	write_all(t->out, b.s, b.n);
	sb_free(&b);
	strvec_free(&lines);
	pthread_mutex_unlock(&t->mu);
}

void ui_tui_restore(ui_tui *t)
{
	pthread_mutex_lock(&t->mu);
	if (t->started) {
		put(t->out, "\x1b[?25h\x1b[?1049l");
		t->started = false;
	}
	pthread_mutex_unlock(&t->mu);
}

/* is_space is Go's unicode.IsSpace. */
static bool is_space(int32_t r)
{
	switch (r) {
	case '\t': case '\n': case '\v': case '\f': case '\r': case ' ':
	case 0x85: case 0xA0: case 0x1680: case 0x2028: case 0x2029: case 0x202F: case 0x205F: case 0x3000:
		return true;
	}
	return r >= 0x2000 && r <= 0x200A;
}

/* blank reports whether a line shows nothing: Go's
 * strings.TrimSpace(stripANSI(l)) == "". */
static bool blank(const char *l)
{
	char *v = ui_strip_ansi(l);
	size_t n = strlen(v), size;
	bool empty = true;
	for (size_t i = 0; i < n && empty; i += size)
		empty = is_space(ui_utf8_decode(v + i, n - i, &size));
	free(v);
	return empty;
}

void ui_tui_stop(ui_tui *t, const status_snapshot *final)
{
	ui_tui_restore(t);
	ui_frame f = t->frame;
	tui_size(t, &f.w, &f.h);
	if (f.h > 48)
		f.h = 48;
	pthread_mutex_lock(&t->mu); /* the history isn't safe for concurrent use */
	strvec lines = ui_render(&f, final, t->hist);
	pthread_mutex_unlock(&t->mu);
	while (lines.n > 0 && blank(lines.v[lines.n - 1]))
		free(lines.v[--lines.n]);
	char *all = strvec_join(&lines, "\n");
	sbuf b = {0};
	sb_add(&b, all);
	sb_addc(&b, '\n');
	write_all(t->out, b.s, b.n);
	sb_free(&b);
	free(all);
	strvec_free(&lines);
}

/* --- --plain ----------------------------------------------------------------- */

struct ui_plain {
	int fd;
	int64_t every;
	int64_t last;
	bool printed; /* Go's zero time.Time: the first line always prints */
};

ui_plain *ui_plain_new(int fd, int64_t every)
{
	ui_plain *p = xcalloc(1, sizeof *p);
	p->fd = fd;
	p->every = every;
	return p;
}

void ui_plain_free(ui_plain *p) { free(p); }

void ui_plain_maybe(ui_plain *p, const status_snapshot *s)
{
	if (p->printed && s->now - p->last < p->every)
		return;
	p->printed = true;
	p->last = s->now;
	char *l = ui_status_line(s);
	dprintf_all(p->fd, "%s\n", l);
	free(l);
}

/* --- the status line ------------------------------------------------------------ */

char *ui_status_line(const status_snapshot *s)
{
	double frac = 0;
	if (s->bytes_total > 0)
		frac = (double)(s->bytes_done + s->bytes_failed) / (double)s->bytes_total;
	char speed[2 * UI_TEXT + 16] = "starting";
	if (s->rate_ok)
		snprintf(speed, sizeof speed, "%s now  %s avg", ui_rate_in(s, s->rate).s, ui_rate_in(s, s->avg).s);
	strvec parts = {0};
	char *t;
	if (ui_eq(s->unit, "entries")) {
		vec_push(&parts, xasprintf("qclone %s %s", ui_mode_name(s->mode), ui_clock(s->now - s->start).s));
		vec_push(&parts, xasprintf("%s entries", ui_count(s->files_done).s));
		strvec_push(&parts, speed);
		for (size_t i = 0; i < s->extra.n; i++)
			strvec_push(&parts, s->extra.v[i]);
		vec_push(&parts, xasprintf("%s errors", ui_count(s->errors).s));
		t = strvec_join(&parts, "  ");
		strvec_free(&parts);
		return t;
	}
	vec_push(&parts, xasprintf("qclone %s", ui_clock(s->now - s->start).s));
	strvec_push(&parts, ui_percent(frac).s);
	vec_push(&parts, xasprintf("%s of %s", ui_bytes(s->bytes_done).s, ui_bytes(s->bytes_total).s));
	vec_push(&parts, xasprintf("%s of %s files", ui_count(s->files_done).s, ui_count(s->files_total).s));
	strvec_push(&parts, speed);
	vec_push(&parts, ui_readers_text(s));
	vec_push(&parts, xasprintf("%s errors", ui_count(s->errors).s));
	if (s->bytes_resumed > 0)
		vec_push(&parts, xasprintf("%s resumed", ui_bytes(s->bytes_resumed).s));
	if (s->bad_ranges > 0)
		vec_push(&parts, xasprintf("%s unreadable in %s", ui_bytes(s->bad_bytes).s, ui_plural(s->bad_ranges, "spot").s));
	if (s->ordered)
		vec_push(&parts, xasprintf("%s read ahead", ui_bytes(s->buffer_held).s));
	if (status_str(s->phase)[0] != 0) {
		vec_push(&parts, xasprintf("phase %s", s->phase));
		if (s->skipped_ranges > 0)
			vec_push(&parts, xasprintf("%s skipped", ui_count(s->skipped_ranges).s));
	}
	for (size_t i = 0; i < s->extra.n; i++)
		strvec_push(&parts, s->extra.v[i]);
	if (s->scanning) {
		strvec_push(&parts, "scanning");
	} else if (s->avg > 0 && !s->done) {
		int64_t rem = s->bytes_total - s->bytes_done - s->bytes_failed;
		vec_push(&parts, xasprintf("ETA %s", ui_clock(ui_f2i((double)rem / s->avg * (double)NS_S)).s));
	}
	t = strvec_join(&parts, "  ");
	strvec_free(&parts);
	return t;
}

/* --- the summary -------------------------------------------------------------------- */

/* finish_summary adds what every run's summary ends with. */
static void finish_summary(strvec *out, const status_snapshot *s)
{
	if (s->bytes_resumed > 0)
		vec_push(out, xasprintf("qclone: %s carried over from an earlier run (partial or zero-filled copies), not read again.",
		                        ui_bytes(s->bytes_resumed).s));
	if (s->bad_ranges > 0) {
		sbuf l = {0};
		sb_printf(&l, "qclone: %s unreadable in %s, in %s", ui_bytes(s->bad_bytes).s, ui_plural(s->bad_ranges, "spot").s,
		          ui_plural(s->bad_files, "file").s);
		if (s->files_rescued > 0)
			sb_printf(&l, "; %s installed with zeros there (a later run tries those spots again)",
			          ui_plural(s->files_rescued, "file").s);
		int64_t n = s->bad_files - s->files_rescued;
		if (n > 0)
			sb_printf(&l, "; %s not installed: rerun to retry just those spots, or add --rescue", ui_plural(n, "file").s);
		sb_add(&l, ".");
		vec_push(out, sb_take(&l));
	}
	ui_summary_v6(s, out);
	if (s->errors > 0) {
		char *base = path_base(status_str(s->error_file));
		vec_push(out, xasprintf("qclone: %s errors, written to %s", ui_count(s->errors).s, base));
		free(base);
	} else {
		strvec_push(out, "qclone: no errors.");
	}
}

strvec ui_summary(const status_snapshot *s)
{
	char head[64];
	snprintf(head, sizeof head, "qclone: %s %s", s->canceled ? "canceled after" : "done in",
	         ui_clock(s->now - s->start).s);
	char files[64];
	if (s->files_done == 1)
		snprintf(files, sizeof files, "1 file");
	else
		snprintf(files, sizeof files, "%s files", ui_count(s->files_done).s);
	/* Bytes carried over from an earlier run, and zeros standing in for
	 * unreadable ones, weren't copied by this run. */
	int64_t copied = s->bytes_done - s->bytes_resumed - s->bytes_zeroed;
	sbuf l1 = {0};
	if (copied == 0 && s->files_done > 0)
		sb_printf(&l1, "%s. Finished %s; no new bytes could be read", head, files);
	else
		sb_printf(&l1, "%s. Copied %s in %s", head, ui_bytes(copied).s, files);
	if (s->avg > 0)
		sb_printf(&l1, " (avg %s, peak %s)", ui_rate(s->avg).s, ui_rate(s->peak).s);
	if (s->files_skipped > 0)
		sb_printf(&l1, "; %s unchanged", ui_count(s->files_skipped).s);
	if (s->files_failed > 0)
		sb_printf(&l1, "; %s failed", ui_count(s->files_failed).s);
	sb_add(&l1, ".");
	strvec out = {0};
	vec_push(&out, sb_take(&l1));
	if (status_str(s->phase)[0] != 0) { /* a spinning source: none of v5's readers ran */
		vec_push(&out, xasprintf("qclone: read in disk order, %s at a time, 3 in flight.", ui_chunk(1 << 20).s));
		finish_summary(&out, s);
		return out;
	}
	const tuner_status *st = &s->tuner;
	sbuf l2 = {0};
	sb_printf(&l2, "qclone: ended at %s", ui_plural(st->readers, "flying read").s);
	if (strcmp(s->slow_tuner.mode, "off") != 0)
		sb_printf(&l2, " and a slow lane of %d", s->slow_tuner.readers);
	sb_printf(&l2, ", x %s", ui_chunk(s->chunk).s);
	if (ui_eq(s->chunk_how, "disk"))
		sb_add(&l2, " (one command each)");
	else if (ui_eq(s->chunk_how, "measured"))
		sb_add(&l2, " (one command each, measured)");
	sb_printf(&l2, ", %s", ui_queue_text(s).s);
	int changes = st->changes + s->slow_tuner.changes;
	if (strcmp(st->mode, "fixed") == 0)
		sb_add(&l2, " (fixed)");
	else
		sb_printf(&l2, ", after %s", ui_plural(changes, "change").s);
	if (s->peak_stuck > 0)
		sb_printf(&l2, "; up to %d reads stuck at once", s->peak_stuck);
	if (s->probed > 0) {
		char nb[32];
		sb_printf(&l2, "; %s %s of slow regions, %s came back fresh", ui_count(s->probed).s,
		          ui_noun(s->probed, "probe", nb, sizeof nb), ui_count(s->probed_fresh).s);
	}
	sb_add(&l2, ".");
	vec_push(&out, sb_take(&l2));
	finish_summary(&out, s);
	return out;
}
