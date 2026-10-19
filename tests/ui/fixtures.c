/* fixtures.c: see fixtures.h. */
#include "fixtures.h"

void push_active(status_snapshot *s, status_active a)
{
	a.show = a.show ? xstrdup(a.show) : NULL;
	vec_push(&s->active, a);
}

void set_actives(status_snapshot *s, const status_active *a, size_t n)
{
	for (size_t i = 0; i < s->active.n; i++)
		status_active_free(&s->active.v[i]);
	s->active.n = 0;
	for (size_t i = 0; i < n; i++)
		push_active(s, a[i]);
}

devstat_info dev_info(const char *name, const char *model, const char *link, const char *medium)
{
	devstat_info i = {0};
	snprintf(i.name, sizeof i.name, "%s", name);
	snprintf(i.model, sizeof i.model, "%s", model);
	snprintf(i.interconnect, sizeof i.interconnect, "%s", link);
	snprintf(i.medium, sizeof i.medium, "%s", medium);
	return i;
}

devstat_rates rates(double r, double w, double iops, int64_t lat, double q)
{
	return (devstat_rates){.read_bps = r, .write_bps = w, .read_iops = iops, .write_iops = iops, .read_latency = lat,
	                       .queue_depth = q};
}

void one_decision(tuner_status *st, int64_t at, int from, int to, double gain, bool kept, const char *note)
{
	st->nhistory = 1;
	st->history[0] = (tuner_decision){.at = at, .from = from, .to = to, .gain = gain, .kept = kept};
	snprintf(st->history[0].note, sizeof st->history[0].note, "%s", note);
}

void set_extra(status_snapshot *s, const char *a, const char *b)
{
	strvec_free(&s->extra);
	strvec_push(&s->extra, a);
	strvec_push(&s->extra, b);
}

static status_device_view device(const char *role, devstat_info info, devstat_rates r)
{
	status_device_view d = {.ok = true, .info = info, .rates = r};
	snprintf(d.role, sizeof d.role, "%s", role);
	return d;
}

status_snapshot fake_snapshot(int64_t now)
{
	status_snapshot s = {0};
	s.now = now;
	s.start = now - 95 * NS_S;
	s.files_total = 5678;
	s.files_done = 1234;
	s.files_skipped = 312;
	s.files_failed = 2;
	s.bytes_total = 22700000000LL;
	s.bytes_done = 10200000000LL;
	s.bytes_skipped = 4000000000LL;
	s.bytes_failed = 3000000;
	s.rate = 7.9e6;
	s.rate_ok = true;
	s.avg = 13.8e6;
	s.peak = 498e6;
	s.idle = 7 * NS_S;
	status_active a[] = {
	    {.show = "video/2009/an-old-tape-rip-with-a-long-name.mov", .size = 3400000000LL, .done = 1200000000LL,
	     .rate = 7.1e6, .rate_ok = true, .age = 80 * NS_S},
	    {.show = "photos/2011/IMG_4400.CR2", .size = 25000000, .done = 1000000, .age = 4 * NS_S},
	    {.show = "photos/2011/IMG_4401.CR2", .size = 25000000, .age = 500 * NS_MS},
	    {.show = "photos/2011/IMG_4402.CR2", .size = 25000000, .age = 200 * NS_MS},
	    {.show = "photos/2011/IMG_4403.CR2", .size = 25000000, .age = 100 * NS_MS},
	};
	set_actives(&s, a, QC_LEN(a));
	snprintf(s.tuner.mode, sizeof s.tuner.mode, "testing");
	s.tuner.readers = 16;
	s.tuner.base = 8;
	s.tuner.candidate = 16;
	s.tuner.base_rate = 412e6;
	s.tuner.rate = 398e6;
	one_decision(&s.tuner, 40 * NS_S, 4, 8, 0.38, true, "kept");
	s.tuner.changes = 2;
	snprintf(s.slow_tuner.mode, sizeof s.slow_tuner.mode, "holding");
	s.slow_tuner.readers = 12;
	s.slow_tuner.next_check = 40 * NS_S;
	one_decision(&s.slow_tuner, 60 * NS_S, 12, 16, 0.01, false, "not kept");
	s.queue = 32;
	status_set(&s.queue_how, "measured");
	s.slow_lane = 12;
	s.in_fly = 16;
	s.in_slow = 12;
	s.in_try = 3;
	s.reading = 31;
	s.stuck = 15;
	s.peak_stuck = 20;
	s.quarantined = 41;
	s.chunk = 256 << 10;
	status_device_view d0 = device("source", dev_info("disk4", "Samsung SSD 840 EVO 1TB", "USB", "Solid State"),
	                               rates(7.9e6, 0, 31, 412 * NS_MS, 12.9));
	status_device_view d1 = device("dest", dev_info("disk0", "APPLE SSD AP8192Z", "Apple Fabric", "Solid State"),
	                               rates(0, 7.9e6, 31, 0, 0.3));
	vec_push(&s.devices, d0);
	vec_push(&s.devices, d1);
	s.errors = 2;
	status_set(&s.error_file, "20261012-141530-qclone-errors.txt");
	status_set(&s.last_error, "read at byte 4194304 /Volumes/Old/photos/x.jpg: input/output error (3 tries)");
	return s;
}

ui_history *fit_history(const status_snapshot *s)
{
	ui_history *h = ui_history_new(s->start);
	for (int i = 0; i <= 95; i++) {
		double r = 498e6;
		if ((i / 20) % 2 == 1)
			r = 2.1e6 + (double)i * 5e4;
		ui_history_record(h, s->start + (int64_t)i * NS_S, r, true, 2 + (i / 20 % 2) * 11);
	}
	return h;
}

void check_frame_at(const char *file, int line, const strvec *lines, int w, int h, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char *what = xvasprintf(fmt, ap);
	va_end(ap);
	if ((int)lines->n > h)
		t_fail(file, line, "%s: %zu lines for a %d-row terminal", what, lines->n, h);
	for (size_t i = 0; i < lines->n; i++) {
		char *vis = ui_strip_ansi(lines->v[i]);
		size_t n = ui_rune_count(vis);
		if ((int)n > w)
			t_fail(file, line, "%s: line %zu is %zu wide on a %d-column terminal: \"%s\"", what, i, n, w, vis);
		for (const char *c = vis; *c; c++) {
			if ((unsigned char)*c > 0x7e || (unsigned char)*c < 0x20) {
				t_fail(file, line, "%s: line %zu has non-ASCII 0x%02x: \"%s\"", what, i, (unsigned char)*c, vis);
				break;
			}
		}
		free(vis);
	}
	free(what);
}

char *joined(const strvec *lines, bool strip)
{
	char *j = strvec_join(lines, "\n");
	if (!strip)
		return j;
	char *s = ui_strip_ansi(j);
	free(j);
	return s;
}

ui_frame mkframe(int w, int h, bool color, const char *const *sources, size_t n, const char *dst)
{
	return (ui_frame){.w = w, .h = h, .color = color, .sources = sources, .nsources = n, .dst = dst};
}
