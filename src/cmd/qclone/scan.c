/* scan.c: --scan and --mask-study (spec qclone-v7.3 5.1, 5.21; qclone v8). */
#include "cmd/qclone/qclone.h"

#include "key/key.h"
#include "scan/scan.h"

#include <unistd.h>

/* What the scan's callbacks reach: the scan and its display, set once each
 * exists. */
typedef struct {
	scan *s;
	display *disp;
} scan_ctx;

static void before_summary(void *ctx)
{
	scan_ctx *c = ctx;
	display_stop(c->disp);
}

static void snap(void *ctx, status_snapshot *out) { scan_snapshot(((scan_ctx *)ctx)->s, out); }

static int error_file(void *ctx, qerr *err) { return scan_error_file(ctx, err); }

static void log_panic(void *ctx, const char *msg) { scan_log_panic(ctx, msg); }

/* Ctrl-C (or SIGTERM, SIGHUP): the first stops cleanly and writes what the
 * scan has, marked partial; the second stops waiting for reads in flight;
 * the third stops at once, leaving the dup log without its footer
 * (5.18.5). */
static void on_signal(void *ctx, int n)
{
	scan_ctx *c = ctx;
	switch (n) {
	case 1:
		scan_stop(c->s, "interrupt");
		break;
	case 2:
		scan_abandon(c->s);
		break;
	default:
		display_restore(c->disp);
		_exit(EXIT_STOPPED);
	}
}

/* run_scan is --scan and --mask-study (spec qclone-v7.3 5.1, 5.21). */
int run_scan(int term, const char *mode, const flags *f, const reading *rd, char *const *pos, size_t npos,
             char *const *args, size_t nargs, int64_t started_wall, int64_t started_mono)
{
	scan_mode m = SCAN_FULL;
	if (strcmp(mode, "mask-study") == 0)
		m = SCAN_STUDY;
	else if (strcmp(mode, "record-hashes") == 0)
		m = SCAN_RECORD;
	else if (f->files_only)
		m = SCAN_FILES_ONLY;
	scan_hooks hooks = {.panic = true};
	scan_ctx c = {0};
	scan_options o = {
	    .roots = pos,
	    .nroots = npos,
	    .mode = m,
	    .duplog = f->duplog,
	    .mask_stats = f->mask_stats,
	    .errors = f->errors,
	    .args = args,
	    .nargs = nargs,
	    .started = started_wall,
	    .version = version_string(),
	    .cross_mounts = f->cross_mounts,
	    .ignore_noatime = f->ignore_noatime,
	    .cached = f->cached,
	    .medium_src = f->medium_src,
	    .readers = rd->readers,
	    .slow_lane = rd->slow_lane,
	    .queue = rd->queue,
	    .slow_fixed = rd->slow_fixed,
	    .no_lanes = f->no_lanes,
	    .fixed = f->fixed,
	    .tuner = rd->tuner,
	    .chunk = rd->chunk,
	    .buffer = rd->buffer,
	    .workers = rd->workers,
	    .term = term >= 0 ? say_write : NULL,
	    .term_ctx = (void *)(intptr_t)term,
	    .before_summary = before_summary,
	    .before_summary_ctx = &c,
	    .hooks = test_hook_panic() ? &hooks : NULL,
	};
	exit_refusal *r = NULL;
	c.s = scan_prepare(&o, &r);
	if (c.s == NULL) {
		if (r == NULL)
			r = exit_new(EXIT_INTERNAL, "the scan couldn't start");
		return refuse(term, r);
	}
	if (m == SCAN_RECORD) {
		/* The file key, once, behind Touch ID, after every other check and
		 * before anything is written (W1). */
		uint8_t key[KEY_LEN];
		char *kp = key_path();
		r = kp == NULL ? exit_new(EXIT_NOKEY, "no key file: $HOME isn't set") : key_open(kp, key);
		free(kp);
		if (r != NULL) {
			scan_free(c.s);
			return refuse(term, r);
		}
		scan_record_key(c.s, key);
		key_wipe(key, sizeof key);
	}
	/* A crash: the trace to the error file, which is kept; the dup log is
	 * left as it is, empty, since the scan's state can't be trusted
	 * (5.18.8). */
	crash_to(f->errors, error_file, c.s);
	crash_set_logger(log_panic, c.s);
	c.disp = display_start(term, f, pos, npos, started_mono, snap, &c);
	signals_notify(on_signal, &c);
	int code = scan_run(c.s);
	signals_stop();
	crash_set_logger(NULL, NULL);
	crash_set_file(-1);
	display_free(c.disp);
	scan_free(c.s);
	return code;
}
