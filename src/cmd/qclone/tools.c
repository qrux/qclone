/* tools.c: --survey. */
#include "cmd/qclone/qclone.h"

#include "devstat/devstat.h"
#include "plan/plan.h"
#include "rate/rate.h"
#include "survey/survey.h"
#include "ui/ui.h"

#include <sys/stat.h>

static const char *or_unknown(const char *s) { return s[0] == 0 ? "unknown" : s; }

/* What the survey's display reads. */
typedef struct {
	int64_t start;
	rate_meter *meter;
	atomic_llong files, nbytes;
	atomic_bool finished;
	status_watcher *watch;
	char *what;
} survey_view;

static void progress(void *arg, int64_t n, int64_t b)
{
	survey_view *v = arg;
	atomic_store(&v->files, n);
	atomic_store(&v->nbytes, b);
	rate_meter_add(v->meter, 1, mono_ns());
}

/* The display: files surveyed and their rate, the disk, what it is. */
static void snap(void *ctx, status_snapshot *s)
{
	survey_view *v = ctx;
	int64_t now = mono_ns();
	bool done = atomic_load(&v->finished);
	s->now = now;
	s->start = v->start;
	status_set(&s->mode, "survey");
	status_set(&s->unit, "entries");
	s->scanning = !done;
	s->files_done = atomic_load(&v->files);
	s->done = done;
	strvec_push(&s->extra, v->what);
	char *line = xasprintf("%s in the files surveyed; metadata only, no data read", ui_bytes(atomic_load(&v->nbytes)).s);
	vec_push(&s->extra, line);
	if (s->done)
		s->files_total = s->files_done;
	s->rate_ok = rate_meter_rate(v->meter, now, &s->rate);
	s->rate_settled = rate_meter_settled(v->meter);
	rate_meter_average(v->meter, now, &s->avg);
	s->peak = QC_MAX(s->rate, s->avg);
	if (v->watch != NULL) {
		status_watcher_poll(v->watch, now, false);
		vec_push(&s->devices, status_watcher_view(v->watch));
	}
}

static void on_signal(void *ctx, int n)
{
	if (n == 1)
		stop_cancel(ctx); /* the ones after it are ignored */
}

/* run_survey is --survey PATH: how the files under PATH sit on their disk
 * (spec v6.2 5.2). Read-only; numbers only, never a name. Everything it shows
 * goes to the terminal; with no terminal it shows nothing (qclone-v7.3 6.10). */
int run_survey(int term, const flags *fl, char *const *pos, size_t npos, const char *layout_flag)
{
	if (npos != 1)
		return refuse(term, exit_new(EXIT_USAGE, "--survey takes one folder"));
	char *root = path_clean(pos[0]);
	struct stat st;
	if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode)) {
		free(root);
		exit_refusal *r = exit_new(EXIT_NOTDIR, "the folder given to --survey isn't a folder, or can't be opened");
		char *q = quote(pos[0]);
		exit_refusal_name(r, "the folder given", q);
		free(q);
		return refuse(term, r);
	}
	char fstype[PLAN_FSTYPE_MAX];
	plan_fstype(root, fstype);
	plan_layout layout = plan_default_layout(fstype);
	if (layout_flag[0] != 0)
		plan_parse_layout(layout_flag, &layout, NULL); /* checked with the other flags */
	char *disk = xstrdup("disk not known");
	devstat_source d;
	if (devstat_for_path(root, &d, NULL) == 0) {
		devstat_info i = devstat_source_info(&d);
		free(disk);
		disk = xasprintf("%s, %s", or_unknown(i.medium), or_unknown(i.interconnect));
		devstat_source_close(&d);
	}
	survey_view v = {.start = mono_ns()};
	v.meter = rate_new(v.start);
	devstat_source src;
	if (devstat_for_path(root, &src, NULL) == 0)
		v.watch = status_watcher_new("source", src);
	v.what = xasprintf("file system %s, on a disk that says: %s", or_unknown(fstype), disk);
	free(disk);
	display *disp = display_start(term, fl, pos, 1, v.start, snap, &v);
	stoptok stop;
	stop_init(&stop);
	signals_notify(on_signal, &stop);
	qerr err = {0};
	survey_report *r = survey_run(&stop, root, layout, progress, &v, &err);
	atomic_store(&v.finished, true);
	display_stop(disp);
	int code = EXIT_OK;
	if (r == NULL) {
		char why[128];
		const char *w = err.msg; /* the reason, not the path */
		if (err.code != 0 && err.code != ECANCELED)
			w = errno_text(err.code, why);
		say(term, "qclone: survey stopped: %s\n", w);
		code = stop_done(&stop) ? EXIT_STOPPED : EXIT_ERRORS;
	} else {
		say(term, "survey: %s\n", v.what);
		strvec lines = survey_report_lines(r);
		for (size_t i = 0; i < lines.n; i++)
			say(term, "%s\n", lines.v[i]);
		strvec_free(&lines);
	}
	signals_stop();
	display_free(disp);
	survey_report_free(r);
	stop_destroy(&stop);
	status_watcher_free(v.watch);
	rate_meter_free(v.meter);
	free(v.what);
	free(root);
	return code;
}
