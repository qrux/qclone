/* display.c: copy mode's full-screen display (or with --plain a status
 * line every 10 seconds) for a mode that walks folders without copying:
 * --scan, --mask-study, --remove-revfs-xattrs, --survey. It draws on the
 * terminal only; with none it does nothing. */
#include "cmd/qclone/qclone.h"

#include "ui/ui.h"

struct display {
	ui_tui *tui;
	ui_plain *plain;
	ui_history *hist;
	snap_fn snap;
	void *ctx;
	stoptok quit;
	pthread_t thread;
	bool running; /* the drawing thread was started */
	pthread_mutex_t once_mu;
	bool stopped;
};

static void record(ui_history *h, const status_snapshot *s)
{
	ui_history_record(h, s->now, s->rate, s->rate_ok && s->rate_settled, s->reading);
}

/* draw_thread draws a snapshot four times a second until quit. */
static void *draw_thread(void *arg)
{
	display *d = arg;
	const int64_t tick = 250 * NS_MS;
	int64_t next = mono_ns() + tick;
	for (;;) {
		if (stop_sleep(&d->quit, next - mono_ns()))
			return NULL;
		int64_t now = mono_ns();
		while (next <= now) /* a ticker drops the ticks it can't deliver */
			next += tick;
		status_snapshot s = {0};
		d->snap(d->ctx, &s);
		record(d->hist, &s);
		if (d->tui != NULL)
			ui_tui_draw(d->tui, &s);
		if (d->plain != NULL)
			ui_plain_maybe(d->plain, &s);
		status_snapshot_free(&s);
	}
}

display *display_start(int term, const flags *f, char *const *roots, size_t nroots, int64_t start, snap_fn snap,
                       void *ctx)
{
	display *d = xcalloc(1, sizeof *d);
	d->snap = snap;
	d->ctx = ctx;
	d->hist = ui_history_new(start);
	stop_init(&d->quit);
	pthread_mutex_init(&d->once_mu, NULL);
	if (term < 0)
		return d;
	if (f->plain) {
		d->plain = ui_plain_new(term, 10 * NS_S);
	} else {
		const char *nc = getenv("NO_COLOR"), *tm = getenv("TERM");
		bool color = !f->no_color && (nc == NULL || nc[0] == 0) && (tm == NULL || strcmp(tm, "dumb") != 0);
		ui_frame fr = {.color = color, .sources = (const char *const *)roots, .nsources = nroots};
		d->tui = ui_tui_new(term, &fr, d->hist);
		ui_tui_start(d->tui);
		crash_tui_active(true);
	}
	d->thread = thread_start(draw_thread, d);
	d->running = true;
	return d;
}

/* display_stop takes the display down, leaving its last frame on screen (the
 * full-screen display) so what's printed next follows it. */
void display_stop(display *d)
{
	if (d == NULL)
		return;
	pthread_mutex_lock(&d->once_mu);
	if (!d->stopped) {
		d->stopped = true;
		stop_cancel(&d->quit);
		if (d->running)
			pthread_join(d->thread, NULL);
		if (d->tui != NULL) {
			status_snapshot s = {0};
			d->snap(d->ctx, &s);
			record(d->hist, &s);
			ui_tui_stop(d->tui, &s);
			crash_tui_active(false);
			status_snapshot_free(&s);
		}
	}
	pthread_mutex_unlock(&d->once_mu);
}

/* display_restore puts the terminal back without a last frame. */
void display_restore(display *d)
{
	if (d != NULL && d->tui != NULL)
		ui_tui_restore(d->tui);
}

void display_free(display *d)
{
	if (d == NULL)
		return;
	display_stop(d);
	ui_tui_free(d->tui);
	ui_plain_free(d->plain);
	ui_history_free(d->hist);
	stop_destroy(&d->quit);
	pthread_mutex_destroy(&d->once_mu);
	free(d);
}
