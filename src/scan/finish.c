/* finish.c: the end of a scan: the counts frozen, the named outputs
 * written, the summary shown. */
#include "scan/internal.h"

#include <unistd.h>

/* write_lines writes the mask-stats file: the block, as on the terminal.
 * 0, or -1 with err. */
static int write_lines(scan_output *o, const strvec *lines, qerr *err)
{
	int rc = 0;
	for (size_t i = 0; i < lines->n && rc == 0; i++)
		if (write_all(o->fd, lines->v[i], strlen(lines->v[i])) != 0 || write_all(o->fd, "\n", 1) != 0)
			rc = qerr_sys(err, errno, "write", o->path);
	if (rc == 0 && fsync(o->fd) != 0)
		rc = qerr_sys(err, errno, "sync", o->path);
	if (close(o->fd) != 0 && rc == 0)
		rc = qerr_sys(err, errno, "close", o->path);
	o->fd = -1;
	return rc;
}

/* scan_finish freezes the counts, writes the named outputs, and shows the
 * summary. On a stop, what's written is what the scan had, marked partial
 * (5.18.5-6); the error file is kept, as every file the user named is. It
 * returns the exit status. */
int scan_finish(scan *s)
{
	pthread_rwlock_wrlock(&s->apply_mu);
	s->frozen = true;
	pthread_rwlock_unlock(&s->apply_mu);
	atomic_store(&s->finished, true);
	if (s->opt.before_summary != NULL)
		s->opt.before_summary(s->opt.before_summary_ctx); /* the full-screen display comes down, so what follows stays on screen */
	if (scan_stopped(s) != STOP_NONE && (s->duplog != NULL || s->stats != NULL))
		scan_say(s, "stopped; writing the partial %s", s->duplog != NULL ? "dup log" : "numbers");
	char buf[128];
	if (s->opt.mode == SCAN_RECORD) {
		scan_record_summary(s);
	} else if (s->opt.mode == SCAN_STUDY) {
		strvec block = scan_study_block(s, (mono_ns() - s->started) / NS_S);
		if (s->stats != NULL) {
			qerr err = {0};
			if (write_lines(s->stats, &block, &err) != 0) {
				char *msg = xasprintf("the mask-stats file couldn't be written: %s", scan_why(&err, buf));
				errlog_log(s->errs, "write", s->stats->path, msg);
				free(msg);
			}
		}
		for (size_t i = 0; i < block.n; i++)
			scan_say(s, "%s", block.v[i]);
		strvec_free(&block);
	} else {
		scan_report *rep = scan_build_report(s);
		if (s->duplog != NULL) {
			qerr err = {0};
			if (scan_write_dup_log(s, rep, &err) != 0) {
				char *msg = xasprintf("the dup log couldn't be written: %s", scan_why(&err, buf));
				errlog_log(s->errs, "write", s->duplog->path, msg);
				free(msg);
			}
		}
		scan_summary(s, rep);
		scan_report_free(rep);
	}
	errlog_close(s->errs);
	scan_close_outputs(s);
	scan_close_disks(s);
	return scan_code(s);
}
