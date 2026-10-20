/* remove.c: --remove-revfs-xattrs (spec qclone-v7.3 section 7). */
#include "cmd/qclone/qclone.h"

#include "cleanup/cleanup.h"

/* What the run's callbacks reach: the run and its display, set once each
 * exists. */
typedef struct {
	cleanup *r;
	display *disp;
} remove_ctx;

static void before_report(void *ctx) { display_stop(((remove_ctx *)ctx)->disp); }

static void snap(void *ctx, status_snapshot *out) { cleanup_snapshot(((remove_ctx *)ctx)->r, out); }

static int error_file(void *ctx, qerr *err) { return cleanup_error_file(ctx, err); }

static void log_panic(void *ctx, const char *msg) { cleanup_log_panic(ctx, msg); }

/* The first Ctrl-C (or SIGTERM, SIGHUP) stops after the entry in hand; any
 * after it are ignored while the run finishes. */
static void on_signal(void *ctx, int n)
{
	if (n == 1)
		cleanup_stop(((remove_ctx *)ctx)->r);
}

/* run_remove is --remove-revfs-xattrs (spec qclone-v7.3 section 7). */
int run_remove(int term, const flags *f, char *const *pos, size_t npos, char *const *args, size_t nargs,
               int64_t started_wall, int64_t started_mono)
{
	remove_ctx c = {0};
	cleanup_options o = {
	    .roots = pos,
	    .nroots = npos,
	    .apply = f->apply,
	    .cross_mounts = f->cross_mounts,
	    .errors = f->errors,
	    .args = args,
	    .nargs = nargs,
	    .started = started_wall,
	    .term = term >= 0 ? say_write : NULL,
	    .term_ctx = (void *)(intptr_t)term,
	    .before_report = before_report,
	    .before_report_ctx = &c,
	    .panic = test_hook_panic(),
	};
	exit_refusal *ref = NULL;
	c.r = cleanup_prepare(&o, &ref);
	if (c.r == NULL) {
		if (ref == NULL)
			ref = exit_new(EXIT_INTERNAL, "the run couldn't start");
		return refuse(term, ref);
	}
	crash_to(f->errors, error_file, c.r);
	crash_set_logger(log_panic, c.r);
	c.disp = display_start(term, f, pos, npos, started_mono, snap, &c);
	signals_notify(on_signal, &c);
	int code = cleanup_do(c.r);
	signals_stop();
	crash_set_logger(NULL, NULL);
	crash_set_file(-1);
	display_free(c.disp);
	cleanup_free(c.r);
	return code;
}
