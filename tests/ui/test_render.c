/* test_render.c: Go's render_test.go, test for test. */
#include "fixtures.h"

#include <math.h>

TEST(format_never_prints_zero_for_positive)
{
	double vs[] = {1e-9, 0.4, 1, 999.4, 999.96, 1e3, 2e6, 499.99e6, 1e12};
	for (size_t i = 0; i < QC_LEN(vs); i++) {
		ui_text s = ui_rate(vs[i]);
		CHECK(!str_has_prefix(s.s, "0 ") && !str_has_prefix(s.s, "0.00"), "Rate(%g) = \"%s\"", vs[i], s.s);
	}
	struct {
		int64_t n;
		const char *want;
	} cs[] = {{0, "0 B"},           {999, "999 B"},           {1000, "1.00 kB"},
	          {1234567, "1.23 MB"}, {22700000000LL, "22.7 GB"}, {999960, "1.00 MB"}};
	for (size_t i = 0; i < QC_LEN(cs); i++) {
		ui_text b = ui_bytes(cs[i].n);
		CHECK_STR(b.s, cs[i].want);
	}
	ui_text n = ui_count(1234567), k = ui_clock((3 * 3600 + 4 * 60 + 5) * NS_S);
	CHECK_STR(n.s, "1,234,567");
	CHECK_STR(k.s, "3:04:05");
	CHECK(strcmp(ui_percent(0.99999).s, "99.9%") == 0, "Percent(0.99999) = \"%s\"; must not round up to 100%% before the end",
	      ui_percent(0.99999).s);
	char *c = ui_clean("a\x1b[2Jb\nc");
	CHECK_STR(c, "a?[2Jb?c");
	free(c);
}

TEST(frames_fit_every_terminal)
{
	status_snapshot s = fake_snapshot(mono_ns());
	ui_history *h = fit_history(&s);
	int sizes[5 + 60][2] = {{80, 24}, {100, 40}, {132, 50}, {200, 60}, {300, 100}};
	int n = 5;
	for (int w = 20; w < 80; w++) { /* every narrow width: no crashes, nothing too wide */
		sizes[n][0] = w;
		sizes[n++][1] = 10 + w / 3;
	}
	const char *src[] = {"/Volumes/Old/photos", "/Volumes/Old/video/"};
	for (int i = 0; i < n; i++) {
		for (int color = 0; color < 2; color++) {
			for (int done = 0; done < 2; done++) {
				s.done = s.canceled = done;
				ui_frame f = mkframe(sizes[i][0], sizes[i][1], color, src, 2, "/Users/q/rescue");
				strvec ls = ui_render(&f, &s, h);
				check_frame(&ls, QC_MIN(sizes[i][0], 160), sizes[i][1], "%dx%d color=%d done=%d", sizes[i][0],
				            sizes[i][1], color, done);
				strvec_free(&ls);
			}
		}
	}
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* frames_during_simulated_copy: Go's test ran a real copy against the
 * simulated degraded drive (internal/sim) and checked every frame. Copy mode
 * and the simulated drive are ported separately; until they're here, this
 * scripts what such a copy's snapshots do, frame by frame at four a second:
 * a short scan, a start with no rate, files coming and going with their
 * reads, a slow stretch with stuck reads and quarantined files, and the end.
 * Every frame must fit, and while bytes move and the copy isn't done, the
 * frame must show a positive rate. With QCLONE_FRAMES=FILE set, the frames
 * are written there as text, as Go's test did. */
TEST(frames_during_simulated_copy)
{
	int64_t start = mono_ns();
	status_snapshot s = {0};
	s.start = start;
	ui_history *hist = ui_history_new(start);
	FILE *dump = NULL;
	const char *out = getenv("QCLONE_FRAMES");
	if (out != NULL && out[0] != 0)
		dump = fopen(out, "w");
	const char *src[] = {"/tmp/qclone-test/src/"};
	ui_frame f = mkframe(110, 44, false, src, 1, "/tmp/qclone-test/dst");
	const char *names[] = {"old-photos/a.jpg", "old-photos/b.jpg", "video/clip.mov", "recent/n.txt"};
	int64_t sizes[] = {3 << 20, 3 << 20, 80 << 20, 100000};
	int64_t total = 0;
	for (size_t i = 0; i < QC_LEN(sizes); i++)
		total += sizes[i];
	int64_t done_bytes = 0;
	int frames = 0;
	for (bool running = true; running; frames++) {
		int64_t now = start + (int64_t)frames * 250 * NS_MS;
		s.now = now;
		s.scanning = frames < 3;
		s.files_total = frames < 3 ? frames + 1 : 4;
		s.bytes_total = frames < 3 ? sizes[0] * (frames + 1) : total;
		/* bytes move from frame 4, slowly through frames 40..80 */
		int64_t step = frames < 4 ? 0 : (frames >= 40 && frames < 80 ? 64 << 10 : 2 << 20);
		done_bytes = QC_MIN(total, done_bytes + step);
		s.bytes_done = done_bytes;
		s.done = done_bytes >= total && frames > 4;
		running = !s.done;
		double secs = (double)(now - start) / 1e9;
		s.rate_ok = done_bytes > 0;
		s.rate = s.rate_ok ? (double)step * 4 + 1 : 0;
		s.rate_settled = s.rate_ok && frames > 8;
		s.avg = secs > 0 ? (double)done_bytes / secs : 0;
		status_peak pk = {0};
		status_peak_see(&pk, s.rate);
		s.peak = QC_MAX(s.peak, status_peak_get(&pk));
		s.idle = frames >= 40 && frames < 80 ? (int64_t)(frames - 40) * 250 * NS_MS : 0;
		/* which files are in flight: the next ones not finished */
		set_actives(&s, NULL, 0);
		int64_t left = done_bytes;
		s.files_done = 0;
		for (size_t i = 0; i < QC_LEN(sizes); i++) {
			int64_t d = QC_MIN(left, sizes[i]);
			left -= d;
			if (d == sizes[i]) {
				s.files_done++;
				continue;
			}
			if (s.active.n < 2 && !s.scanning)
				push_active(&s, (status_active){.show = (char *)names[i], .size = sizes[i], .done = d,
				                                .rate = s.rate, .rate_ok = s.rate_ok, .reading = true,
				                                .quarantined = frames >= 50 && frames < 80 && i == 2,
				                                .age = (int64_t)frames * 250 * NS_MS});
		}
		s.reading = (int)s.active.n * 2;
		s.in_fly = frames >= 40 && frames < 80 ? 1 : 4;
		s.in_slow = frames >= 40 && frames < 80 ? 3 : 0;
		s.stuck = frames >= 40 && frames < 80 ? 3 : 0;
		s.chunk = 1 << 20;
		s.queue = 8;
		status_set(&s.queue_how, "measured");
		snprintf(s.tuner.mode, sizeof s.tuner.mode, "%s", frames < 20 ? "warming up" : "holding");
		s.tuner.readers = 4;
		snprintf(s.slow_tuner.mode, sizeof s.slow_tuner.mode, "%s", "holding");
		s.slow_tuner.readers = 4;
		ui_history_record(hist, s.now, s.rate, s.rate_ok && s.rate_settled, s.reading);
		strvec lines = ui_render(&f, &s, hist);
		check_frame(&lines, f.w, f.h, "frame %d", frames);
		if (s.bytes_done > 0 && !s.done) {
			char *j = joined(&lines, false);
			CHECK(!contains(j, " 0 B/s") && s.rate_ok && s.rate > 0 && !isnan(s.rate), "frame %d shows no positive rate",
			      frames);
			free(j);
		}
		if (dump != NULL && (frames % 8 == 0 || !running)) {
			char *j = joined(&lines, false);
			fprintf(dump, "----- frame %d (%.1fs)\n%s\n", frames, secs, j);
			free(j);
		}
		strvec_free(&lines);
		REQUIRE(frames < 10000, "the scripted copy never finished");
	}
	if (dump != NULL)
		fclose(dump);
	ui_history_free(hist);
	status_snapshot_free(&s);
}

TEST(ladder)
{
	struct {
		double lo, hi;
		int rows;
	} cs[] = {{1.4e6, 525e6, 12}, {1.4e6, 525e6, 4}, {2e6, 8e6, 9}, {50e6, 50e6, 12}, {10e3, 32e6, 1}};
	for (size_t c = 0; c < QC_LEN(cs); c++) {
		double b[16];
		int rows = cs[c].rows;
		ui_ladder(cs[c].lo, cs[c].hi, rows, b);
		double lo = cs[c].lo, hi = cs[c].hi;
		if (hi < 2 * lo) {
			double mid = sqrt(lo * hi);
			lo = mid / M_SQRT2;
			hi = mid * M_SQRT2;
		}
		CHECK(fabs(b[0] / lo - 1) <= 1e-9 && fabs(b[rows] / hi - 1) <= 1e-9, "ladder(%g, %g, %d) spans %g..%g, want %g..%g",
		      cs[c].lo, cs[c].hi, rows, b[0], b[rows], lo, hi);
		for (int i = 1; i <= rows; i++) {
			double r = b[i] / b[i - 1];
			CHECK(fabs(r / (b[1] / b[0]) - 1) <= 1e-9 && r > 1, "ladder(%g, %g, %d): uneven or not rising at %d",
			      cs[c].lo, cs[c].hi, rows, i);
		}
	}
}

TEST(rescue_counts_shown)
{
	status_snapshot s = fake_snapshot(mono_ns());
	s.bytes_resumed = 1200000000;
	s.bad_ranges = 3;
	s.bad_bytes = 20480;
	s.bad_files = 2;
	s.files_rescued = 1;
	s.rescue = true;
	ui_history *h = ui_history_new(s.start);
	const char *src[] = {"/Volumes/Old/photos"};
	ui_frame f = mkframe(120, 50, false, src, 1, "/Users/q/rescue");
	strvec ls = ui_render(&f, &s, h);
	char *frame = joined(&ls, true);
	const char *wants[] = {"1.20 GB resumed from an earlier run", "20.5 kB unreadable (3 spots in 2 files), zero-filled", " rescue"};
	for (size_t i = 0; i < QC_LEN(wants); i++)
		CHECK(contains(frame, wants[i]), "frame lacks \"%s\"", wants[i]);
	strvec sum = ui_summary(&s);
	char *sj = strvec_join(&sum, "\n");
	const char *swant[] = {"1.20 GB carried over from an earlier run", "20.5 kB unreadable in 3 spots, in 2 files",
	                       "1 file installed with zeros", "1 file not installed"};
	for (size_t i = 0; i < QC_LEN(swant); i++)
		CHECK(contains(sj, swant[i]), "summary lacks \"%s\":\n%s", swant[i], sj);
	char *line = ui_status_line(&s);
	CHECK(contains(line, "3 spots") && !(contains(line, "/") && contains(line, "Volumes")), "status line \"%s\"", line);
	strvec_push(&sum, line);
	for (size_t i = 0; i < sum.n; i++)
		CHECK(!contains(sum.v[i], "/Volumes") && !contains(sum.v[i], "/Users"), "a path reached stdout text: \"%s\"", sum.v[i]);
	free(line);
	free(sj);
	strvec_free(&sum);
	free(frame);
	strvec_free(&ls);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* axis_labels is the chart's labels, as Go's test read them: the first 7
 * columns of every line with '|' or '+' in column 7. */
static char *axis_labels(status_snapshot *s, ui_history *h)
{
	ui_frame f = mkframe(110, 44, false, NULL, 0, NULL);
	strvec ls = ui_render(&f, s, h);
	sbuf b = {0};
	sb_add(&b, "");
	for (size_t i = 0; i < ls.n; i++) {
		char *v = ui_strip_ansi(ls.v[i]);
		if (strlen(v) > 8 && (v[7] == '|' || v[7] == '+')) {
			char lab[8];
			memcpy(lab, v, 7);
			lab[7] = 0;
			char *t = lab;
			while (*t == ' ')
				t++;
			size_t n = strlen(t);
			while (n > 0 && t[n - 1] == ' ')
				t[--n] = 0;
			if (b.n > 0)
				sb_addc(&b, ' ');
			sb_add(&b, t);
		}
		free(v);
	}
	strvec_free(&ls);
	return sb_take(&b);
}

/* The chart's scale follows the columns on screen: once a wild stretch has
 * scrolled out, the axis narrows to what's left. */
TEST(chart_scale_follows_the_window)
{
	int64_t now = mono_ns();
	status_snapshot s = fake_snapshot(now);
	int64_t start = now - 3000 * NS_S;
	s.start = start;
	ui_history *h = ui_history_new(start);
	for (int i = 0; i < 100; i++) /* wild: 2 MB/s and 500 MB/s, second by second */
		ui_history_record(h, start + (int64_t)i * NS_S, i % 2 == 0 ? 500e6 : 2e6, true, 4);
	s.now = start + 100 * NS_S;
	char *wild = axis_labels(&s, h);
	for (int i = 100; i < 3000; i++) /* then a long, steady 50 MB/s; the chart shows the last 30 minutes */
		ui_history_record(h, start + (int64_t)i * NS_S, 50e6, true, 4);
	s.now = start + 3000 * NS_S;
	char *steady = axis_labels(&s, h);
	char *padded = xasprintf(" %s ", steady);
	CHECK(strcmp(steady, wild) != 0 && !contains(padded, " 1.7M "), "the axis didn't follow the window:\n wild   %s\n steady %s",
	      wild, steady);
	free(padded);
	free(wild);
	free(steady);
	ui_history_free(h);
	status_snapshot_free(&s);
}

static int chart_rows(const ui_frame *f, status_snapshot *s, ui_history *h)
{
	strvec ls = ui_render(f, s, h);
	check_frame(&ls, f->w, f->h, "frame");
	int n = 0;
	for (size_t i = 0; i < ls.n; i++) {
		char *v = ui_strip_ansi(ls.v[i]);
		if (strlen(v) > 8 && v[7] == '|')
			n++;
		free(v);
	}
	strvec_free(&ls);
	return n;
}

/* The chart's height only grows: with fewer files in flight it takes the
 * room, and keeps it when files come back (the file list gives up lines). */
TEST(chart_height_only_grows)
{
	status_snapshot s = fake_snapshot(mono_ns());
	ui_history *h = ui_history_new(s.start);
	for (int i = 0; i <= 95; i++)
		ui_history_record(h, s.start + (int64_t)i * NS_S, 2e6 + (double)i * 1e5, true, 8);
	ui_frame f = mkframe(110, 40, false, NULL, 0, NULL);
	size_t files = s.active.n;
	int busy = chart_rows(&f, &s, h);
	s.active.n = 0;
	int idle = chart_rows(&f, &s, h);
	s.active.n = files;
	int again = chart_rows(&f, &s, h);
	t_logf("chart rows: %d with %zu files, %d with none, %d with them back", busy, files, idle, again);
	CHECK(idle > busy, "with no files the chart had %d rows, no more than the %d it had with files", idle, busy);
	CHECK(again == idle, "the chart went from %d rows to %d when the files came back; it should keep its height", idle, again);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* order renders s and reads the file list: each file's first letter in
 * order, and its color. */
static void order(const ui_frame *f, status_snapshot *s, ui_history *h, char *names, char *colors)
{
	strvec ls = ui_render(f, s, h);
	size_t k = 0;
	memset(colors, 0, 26);
	for (size_t i = 0; i < ls.n; i++) {
		for (size_t j = 0; j < s->active.n; j++) {
			const char *show = s->active.v[j].show;
			if (!contains(ls.v[i], show))
				continue;
			names[k++] = show[0];
			char *gray = xasprintf("\x1b[90m%s", show), *green = xasprintf("\x1b[32m%s", show);
			colors[show[0] - 'a'] = contains(ls.v[i], gray) ? 'G' : contains(ls.v[i], green) ? 'g' : 'p';
			free(gray);
			free(green);
		}
	}
	names[k] = 0;
	strvec_free(&ls);
}

/* With no rates (fastest first is tested below), the file list runs furthest along first. Quarantined and parked files are
 * grayed out, a file reading fresh data after being slow is green, and a
 * file quarantined for UI_SINK_AFTER frames in a row goes to the bottom.
 * (Colors: p plain, G gray, g green.) */
TEST(file_list_order)
{
	status_snapshot s = fake_snapshot(mono_ns());
	status_active a[] = {
	    {.show = "b-reading-20.bin", .size = 100, .done = 20, .reading = true, .age = 60 * NS_S},
	    {.show = "c-quarantined-50.bin", .size = 100, .done = 50, .quarantined = true, .reading = true, .age = 60 * NS_S},
	    {.show = "a-reading-80.bin", .size = 100, .done = 80, .reading = true, .age = 60 * NS_S},
	    {.show = "e-quarantined-10.bin", .size = 100, .done = 10, .quarantined = true, .age = 60 * NS_S},
	    {.show = "d-parked-90.bin", .size = 100, .done = 90, .age = 60 * NS_S},
	    {.show = "f-recovered-30.bin", .size = 100, .done = 30, .reading = true, .recovered = true, .age = 60 * NS_S},
	};
	set_actives(&s, a, QC_LEN(a));
	ui_history *h = ui_history_new(s.start);
	ui_frame f = mkframe(120, 60, true, NULL, 0, NULL);
	char names[16], colors[26];
	order(&f, &s, h, names, colors);
	CHECK(strcmp(names, "dacfbe") == 0, "first frame: order %s, want by progress: dacfbe", names);
	const char *want = "ppGGGg"; /* a..f */
	for (int k = 0; k < 6; k++)
		CHECK(colors[k] == want[k], "file %c is %c, want %c", 'a' + k, colors[k], want[k]);
	for (int i = 2; i < UI_SINK_AFTER; i++)
		order(&f, &s, h, names, colors);
	order(&f, &s, h, names, colors);
	CHECK(strcmp(names, "dafbce") == 0, "after %d frames quarantined: order %s, want the quarantined ones last: dafbce",
	      UI_SINK_AFTER, names);
	s.active.v[1].quarantined = false; /* c is back in fresh data */
	s.active.v[1].recovered = true;
	order(&f, &s, h, names, colors);
	CHECK(strcmp(names, "dacfbe") == 0 && colors['c' - 'a'] == 'g',
	      "once c is out of quarantine: order %s, c %c; want dacfbe, c green", names, colors['c' - 'a']);
	s.active.v[5].recovered = false; /* f drops back into old data */
	s.active.v[5].quarantined = true;
	order(&f, &s, h, names, colors);
	CHECK(colors['f' - 'a'] == 'G', "f back in quarantine is %c, want gray", colors['f' - 'a']);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* The chart starts at the first second with a rate, and once there are more
 * seconds than columns, every column is used. */
TEST(chart_fills_its_width)
{
	int64_t start = mono_ns() - 3600 * NS_S;
	ui_history *h = ui_history_new(start);
	for (int i = 0; i < 600; i++) /* ten minutes of scanning: nothing copied */
		ui_history_record(h, start + (int64_t)i * NS_S, 0, false, 0);
	for (int i = 600; i < 900; i++)
		ui_history_record(h, start + (int64_t)i * NS_S, 3e6, true, 32);
	ui_column cols[1000];
	int span;
	double per = ui_history_window(h, 100, cols, &span);
	CHECK(span == 300 && fabs(per - 3) <= 1e-9, "span %d s at %.2f s per column, want the 300 s since the first byte at 3",
	      span, per);
	for (int i = 0; i < 100; i++) {
		REQUIRE(cols[i].rate > 0 && cols[i].readers == 32,
		        "column %d empty (rate %g, readers %d); every column should be in use", i, cols[i].rate, cols[i].readers);
	}
	per = ui_history_window(h, 1000, cols, &span); /* more columns than seconds: one second each, right-aligned */
	CHECK(span == 300 && per == 1 && cols[699].rate == 0 && cols[700].rate > 0,
	      "with 1000 columns: span %d, per %g, columns 699/700 %g/%g", span, per, cols[699].rate, cols[700].rate);
	ui_history_free(h);
}

TEST(rate_col_lines_up)
{
	struct {
		double v;
		const char *want;
	} cs[] = {{101e3, "101.0 kB/s"},     {83.4e3, " 83.4 kB/s"}, {6.93e3, "  6.9 kB/s"}, {1.3e6, "  1.3 MB/s"},
	          {999.96e3, "  1.0 MB/s"}, {500, "500.0  B/s"},  {1e-6, "  0.1  B/s"}, {0, "  0.0  B/s"}};
	for (size_t i = 0; i < QC_LEN(cs); i++) {
		ui_text got = ui_rate_col(cs[i].v);
		CHECK(strcmp(got.s, cs[i].want) == 0, "RateCol(%g) = \"%s\", want \"%s\"", cs[i].v, got.s, cs[i].want);
		const char *dot = strchr(got.s, '.');
		CHECK(strlen(got.s) == 10 && dot != NULL && dot - got.s == 3,
		      "RateCol(%g) = \"%s\": want 10 wide with the decimal point at 3, like every other", cs[i].v, got.s);
	}
}

TEST(left_col)
{
	struct {
		int64_t n;
		const char *want;
	} cs[] = {{0, "0 kB"},           {300, "1 kB"},           {262144, "262 kB"},
	          {999499, "999 kB"},    {999500, "1 MB"},        {2880000, "3 MB"},
	          {1880000000, "1,880 MB"}, {23456789000000LL, "23,456,789 MB"}};
	for (size_t i = 0; i < QC_LEN(cs); i++) {
		ui_text got = ui_left_col(cs[i].n);
		const char *t = got.s;
		while (*t == ' ')
			t++;
		CHECK(strcmp(t, cs[i].want) == 0 && strlen(got.s) == UI_LEFT_COL_W, "LeftCol(%lld) = \"%s\", want \"%s\" right-aligned in %d",
		      (long long)cs[i].n, got.s, cs[i].want, UI_LEFT_COL_W);
	}
}

TEST(size_col)
{
	struct {
		int64_t n;
		const char *want;
	} cs[] = {
	    {0, "  0.0 kB"},           {300, "  0.3 kB"},           {3000, "  3.0 kB"},          {262144, "262.1 kB"},
	    {999949, "999.9 kB"},      {999950, "  1.0 MB"},        {25000000, " 25.0 MB"},      {384LL << 20, "402.7 MB"},
	    {3400000000LL, "  3.4 GB"}, {1880000000, "  1.9 GB"},    {10700000000LL, " 10.7 GB"}, {4000000000000LL, "  4.0 TB"},
	};
	for (size_t i = 0; i < QC_LEN(cs); i++) {
		ui_text got = ui_size_col(cs[i].n);
		CHECK(strcmp(got.s, cs[i].want) == 0, "SizeCol(%lld) = \"%s\", want \"%s\"", (long long)cs[i].n, got.s, cs[i].want);
	}
}

TEST(fit_path)
{
	const char *lng = "photos/2011/a-ridiculously-long-file-name-from-a-camera-export-0001.jpg";
	char *got = ui_fit_path(lng, 50);
	CHECK(ui_rune_count(got) == 50 && str_has_prefix(got, "photos/2011/a-ridic") && str_has_suffix(got, "export-0001.jpg") &&
	          contains(got, "..."),
	      "FitPath(long name, 50) = \"%s\": want the folders whole, the name's start and end around ...", got);
	free(got);
	const char *deep = "a/b/c/d/e/f/g/h/i/j/k/l/m/n/o/p/q/r/s/t/u/v/w/x/y/z/a-long-file-name-here-xxxxxxxxxx.mov";
	got = ui_fit_path(deep, 40);
	CHECK(ui_rune_count(got) <= 40 && str_has_prefix(got, "a/b/") && contains(got, "/.../") && str_has_suffix(got, ".mov"),
	      "FitPath(deep, 40) = \"%s\": want the top folders, then .../, then the name's start and end", got);
	free(got);
	got = ui_fit_path("short/name.txt", 40);
	CHECK_STR(got, "short/name.txt");
	free(got);
	char ys[205] = "dir/", ds[102] = "";
	memset(ys + 4, 'y', 200);
	ys[204] = 0;
	for (int i = 0; i < 50; i++)
		strcat(ds, "d/");
	strcat(ds, "f");
	const char *ps[] = {lng, deep, "x", ys, ds};
	for (int n = 0; n < 90; n++) {
		for (size_t i = 0; i < QC_LEN(ps); i++) {
			got = ui_fit_path(ps[i], n);
			size_t w = ui_rune_count(got);
			if (w > (size_t)n) {
				CHECK(false, "FitPath(\"%s\", %d) = \"%s\", %zu columns", ps[i], n, got, w);
				free(got);
				return;
			}
			free(got);
		}
	}
}

/* The file list's rate and size columns line up whatever the units. */
TEST(file_list_columns_line_up)
{
	status_snapshot s = fake_snapshot(mono_ns());
	status_active a[] = {
	    {.show = "a.bin", .size = 2910000, .done = 2880000, .rate = 101e3, .rate_ok = true, .reading = true, .age = 60 * NS_S},
	    {.show = "b.bin", .size = 265000, .done = 262000, .rate = 6.93e3, .rate_ok = true, .reading = true, .age = 60 * NS_S},
	    {.show = "c.bin", .size = 1880000000, .done = 1020000000, .rate = 1.3e6, .rate_ok = true, .reading = true,
	     .age = 60 * NS_S},
	    {.show = "d.bin", .size = 3000, .done = 0, .reading = true, .age = 20 * NS_S},
	};
	set_actives(&s, a, QC_LEN(a));
	ui_history *h = ui_history_new(s.start);
	ui_frame f = mkframe(140, 60, false, NULL, 0, NULL);
	strvec ls = ui_render(&f, &s, h);
	VEC(long) dots = {0};
	VEC(long) ofs = {0};
	char *big = NULL;
	for (size_t i = 0; i < ls.n; i++) {
		const char *l = ls.v[i];
		if (!contains(l, ".bin"))
			continue;
		if (contains(l, "c.bin")) {
			free(big);
			big = ui_strip_ansi(l);
		}
		const char *o = strstr(l, "B / ");
		long of = o ? (long)(o - l) : -1;
		vec_push(&ofs, of);
		const char *sl = strstr(l, "/s");
		if (sl != NULL && sl > l) {
			long at = (long)(sl - l), dot = -1;
			for (long k = at - 1; k >= 0; k--)
				if (l[k] == '.') {
					dot = k;
					break;
				}
			vec_push(&dots, at - dot);
		}
		if (dots.n > 0 && ofs.n > 1 && of != ofs.v[0])
			CHECK(false, "\"B / \" at column %ld, want %ld like the first row:\n%s", of, ofs.v[0], l);
	}
	REQUIRE(ofs.n == 4, "found %zu file rows", ofs.n);
	CHECK(big != NULL && contains(big, "        860 MB /   1.9 GB ") && !contains(big, " of "),
	      "c.bin should show what it has left to copy over its size, 860 MB /   1.9 GB, the left part 13 wide: \"%s\"",
	      big ? big : "");
	for (size_t i = 0; i < dots.n; i++)
		CHECK(dots.v[i] == dots.v[0], "rates' decimal points don't line up: row %zu at %ld, row 0 at %ld", i, dots.v[i],
		      dots.v[0]);
	free(big);
	vec_free(&dots);
	vec_free(&ofs);
	strvec_free(&ls);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* While slow work fills the queue, SLOW says so (not the tuner's R, which
 * isn't in force), and once probing has begun a PROBES line says how far the
 * pass has got and what it found. The source's disk line gives the size of
 * each op, so the chunk can be checked against what macOS sent. */
TEST(fill_and_probes_shown)
{
	status_snapshot s = fake_snapshot(mono_ns());
	s.in_fly = s.in_try = 0;
	s.in_slow = 24;
	s.in_probe = 8;
	s.reading = 32;
	s.chunk = 64 << 10;
	s.filling = true;
	s.reserve = 8;
	s.quarantined = 12023;
	s.sweep = 2;
	s.sweep_done = 5290;
	s.sweep_of = 12900;
	s.probed = 17342;
	s.probed_fresh = 3;
	s.devices.v[0].rates = rates(61 * 65536, 0, 61, 520 * NS_MS, 31.6);
	ui_history *h = ui_history_new(s.start);
	const char *src[] = {"/Volumes/Old/photos"};
	ui_frame f = mkframe(120, 50, false, src, 1, "/Users/q/rescue");
	strvec ls = ui_render(&f, &s, h);
	check_frame(&ls, 120, 50, "filling");
	char *j = joined(&ls, true);
	const char *wants[] = {
	    "24 slow + 8 probing x 64K",
	    "12,023 regions quarantined",
	    "SLOW   filling the queue: everything's been tried and nothing is fresh; probes first on 8 slots",
	    "PROBES 8 out   pass 2: 41.0% of 12,900 slow regions   17,342 probed, 3 fresh",
	    "61 ops/s of 64K",
	};
	for (size_t i = 0; i < QC_LEN(wants); i++)
		CHECK(contains(j, wants[i]), "frame lacks \"%s\":\n%s", wants[i], j);
	for (int w = 20; w < 120; w++) {
		ui_frame fw = mkframe(w, 40, false, src, 1, "/Users/q/rescue");
		strvec lw = ui_render(&fw, &s, h);
		check_frame(&lw, w, 40, "filling at width %d", w);
		strvec_free(&lw);
	}
	strvec sum = ui_summary(&s);
	char *sj = strvec_join(&sum, "\n");
	CHECK(contains(sj, "17,342 probes of slow regions, 3 came back fresh"), "summary lacks the probes:\n%s", sj);
	free(sj);
	strvec_free(&sum);
	free(j);
	strvec_free(&ls);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* Each file's bar is drawn in dashes, [------>....]; the TOTAL bar keeps #. */
TEST(file_bars_are_dashes)
{
	status_snapshot s = fake_snapshot(mono_ns());
	ui_history *h = ui_history_new(s.start);
	const char *src[] = {"/Volumes/Old/photos"};
	ui_frame f = mkframe(120, 50, false, src, 1, "/Users/q/rescue");
	strvec ls = ui_render(&f, &s, h);
	char *total = NULL, *file = NULL;
	for (size_t i = 0; i < ls.n; i++) {
		char *v = ui_strip_ansi(ls.v[i]);
		if (contains(v, " TOTAL ")) {
			free(total);
			total = v;
		} else if (contains(v, "an-old-tape")) {
			free(file);
			file = v;
		} else {
			free(v);
		}
	}
	CHECK(total && contains(total, "[#") && contains(total, "#>"), "TOTAL bar isn't drawn in #: \"%s\"", total ? total : "");
	CHECK(file && contains(file, "[-") && contains(file, "->.") && !contains(file, "#"), "file bar isn't drawn in dashes: \"%s\"",
	      file ? file : "");
	free(total);
	free(file);
	strvec_free(&ls);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* Chart cells: ':' full, '.' partly, empty when nothing. */
TEST(chart_glyphs)
{
	struct {
		double f;
		char want;
	} cs[] = {{-0.3, ' '}, {0, ' '}, {0.01, '.'}, {0.5, '.'}, {0.99, '.'}, {1, ':'}};
	for (size_t i = 0; i < QC_LEN(cs); i++)
		CHECK(ui_glyph(cs[i].f) == cs[i].want, "glyph(%g) = '%c'; want '%c'", cs[i].f, ui_glyph(cs[i].f), cs[i].want);
}

/* next_col is where the column after the rate starts on f0.bin's row. */
static long next_col(const double *rs, size_t n, bool huge)
{
	status_snapshot s = fake_snapshot(mono_ns());
	set_actives(&s, NULL, 0);
	for (size_t i = 0; i < n; i++) {
		char name[16];
		snprintf(name, sizeof name, "f%zu.bin", i);
		push_active(&s, (status_active){.show = name, .size = 1000000, .done = 500000, .rate = rs[i], .rate_ok = rs[i] > 0,
		                                .reading = true, .age = NS_S});
	}
	if (huge) /* add a 20 TB file to the list */
		push_active(&s, (status_active){.show = "huge.img", .size = 20000000000000LL, .done = 1000000000000LL, .rate = 2e6,
		                                .rate_ok = true, .reading = true, .age = NS_S});
	ui_history *h = ui_history_new(s.start);
	ui_frame f = mkframe(140, 60, false, NULL, 0, NULL);
	strvec ls = ui_render(&f, &s, h);
	long at = -1;
	for (size_t i = 0; i < ls.n && at < 0; i++) {
		char *v = ui_strip_ansi(ls.v[i]);
		if (contains(v, "f0.bin")) {
			const char *o = strstr(v, "B / ");
			at = o ? (long)(o - v) : -1;
		}
		free(v);
	}
	strvec_free(&ls);
	ui_history_free(h);
	status_snapshot_free(&s);
	return at;
}

/* The rate column doesn't move when the widest rate on screen changes, or
 * when no file has a rate yet; nor does the size column after the bytes
 * left, however big the files on screen. */
TEST(rate_column_stays_put)
{
	double base[] = {90.4e3};
	long want = next_col(base, 1, false);
	double sets[][2] = {{102e3}, {7.9e3, 90.4e3}, {102e3, 8.4e3}, {0}};
	size_t counts[] = {1, 2, 2, 1};
	for (size_t i = 0; i < QC_LEN(sets); i++) {
		long got = next_col(sets[i], counts[i], false);
		CHECK(got == want, "rates set %zu: the next column starts at %ld, want %ld as with 90.4 kB/s", i, got, want);
	}
	long got = next_col(base, 1, true);
	CHECK(got == want, "with a 20 TB file on screen, the size column starts at %ld, want %ld", got, want);
}

/* v6's lines: the phase of a spinning source in place of the readers, the
 * buffer, and a problem; at every width. No signing or mismatch line: those
 * went with the hash records (qclone-v7.3 section 6). */
TEST(v6_lines_shown)
{
	status_snapshot s = fake_snapshot(mono_ns());
	status_set(&s.phase, "sweep");
	s.skipped_ranges = 41;
	s.skipped_bytes = 2300000000LL;
	s.skip_size = 64 << 20;
	s.sweeps = 2;
	s.ordered = true;
	status_set(&s.layout, "finder");
	s.buffer_held = 9800000000LL;
	s.buffer_ram = 17100000000LL;
	s.scratch_held = 0;
	s.scratch_cap = 931000000000LL;
	s.batches = 12;
	s.units = 40;
	s.units_in = 7;
	status_set(&s.unit_now, "Photos/2019/");
	s.verified = 1400;
	status_set(&s.src_problem, "a read took over 500ms: skipping ahead");
	ui_history *h = ui_history_new(s.start);
	const char *src[] = {"/Volumes/Old"};
	ui_frame f = mkframe(140, 50, false, src, 1, "/Volumes/New");
	strvec ls = ui_render(&f, &s, h);
	check_frame(&ls, 140, 50, "v6");
	char *j = joined(&ls, true);
	const char *wants[] = {
	    "PHASE  sweep   41 ranges skipped, 2.30 GB   skip 67.1 MB   sweep 2",
	    "BUFFER RAM 9.80 GB of 17.1 GB   scratch 0 B of 931 GB   unit 7 of 40: Photos/2019/   finder layout, 12 batches",
	    "PROBLEM source: a read took over 500ms: skipping ahead; nothing is written to it",
	};
	for (size_t i = 0; i < QC_LEN(wants); i++)
		CHECK(contains(j, wants[i]), "frame lacks \"%s\":\n%s", wants[i], j);
	CHECK(!contains(j, "SIGN") && !contains(j, "MISMATCH"), "a signing or mismatch line is still drawn");
	CHECK(!contains(j, "FLYING") && !contains(j, "READS"), "v5's lanes shown for a spinning source");
	for (int w = 20; w < 140; w++) {
		ui_frame fw = mkframe(w, 40, false, src, 1, "/Volumes/New");
		strvec lw = ui_render(&fw, &s, h);
		check_frame(&lw, w, 40, "v6 at width %d", w);
		strvec_free(&lw);
	}
	strvec sum = ui_summary(&s);
	char *sj = strvec_join(&sum, "\n");
	const char *swant[] = {"spinning source: 2 sweeps, 41 ranges skipped", "written in the finder layout",
	                       "1,400 files read back from the destination and checked (--verify)"};
	for (size_t i = 0; i < QC_LEN(swant); i++)
		CHECK(contains(sj, swant[i]), "summary lacks \"%s\":\n%s", swant[i], sj);
	CHECK(!contains(sj, "hash") && !contains(sj, "sign"), "summary still mentions hashes or signing:\n%s", sj);
	char *st = ui_status_line(&s);
	CHECK(contains(st, "phase sweep") && !contains(st, "Photos"), "status line: \"%s\"", st);
	free(st);
	free(sj);
	strvec_free(&sum);
	free(j);
	strvec_free(&ls);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* The modes that walk folders without copying draw copy mode's display: a
 * header naming the mode and the folder, the mode's own lines under the
 * totals, its own Ctrl-C footer; the metadata-only modes count entries, not
 * bytes, and read nothing, so they have no reader lines. At every width. */
TEST(mode_frames)
{
	int64_t now = mono_ns();
	struct {
		const char *mode, *unit, *header, *extra, *footer, *label;
	} cs[] = {
	    {"scan", "", "scan", "1,234 chunks", "writes what was counted, marked partial", "SCAN   "},
	    {"files-only", "", "scan, files only", "memory 1 GB", "writes what was counted", "SCAN   "},
	    {"study", "", "mask study", "6 mask candidates", "writes what was counted", "STUDY  "},
	    {"remove", "entries", "remove-revfs-xattrs", "records on 3 files", "what was removed stays removed", "XATTRS "},
	    {"survey", "entries", "survey", "file system apfs", "Ctrl-C stops", "SURVEY "},
	};
	for (size_t c = 0; c < QC_LEN(cs); c++) {
		status_snapshot s = fake_snapshot(now);
		status_set(&s.mode, cs[c].mode);
		status_set(&s.unit, cs[c].unit);
		char *first = xasprintf("%s and more", cs[c].extra);
		set_extra(&s, first, "a second line");
		bool entries = strcmp(cs[c].unit, "entries") == 0;
		if (entries) {
			status_active a = {.show = "Photos/2019/IMG_4400.CR2", .reading = true};
			set_actives(&s, &a, 1);
		}
		ui_history *h = ui_history_new(s.start);
		ui_history_record(h, now - 2 * NS_S, 900, true, 1);
		const char *src[] = {"/Users/q/Photos"};
		ui_frame f = mkframe(120, 50, false, src, 1, NULL);
		strvec ls = ui_render(&f, &s, h);
		char *j = joined(&ls, true);
		char *w0 = xasprintf(" qclone   %s  /Users/q/Photos", cs[c].header);
		char *w1 = xasprintf("%s%s", cs[c].label, first);
		const char *wants[] = {w0, w1, "        a second line", cs[c].footer};
		for (size_t i = 0; i < QC_LEN(wants); i++)
			CHECK(contains(j, wants[i]), "%s: the frame lacks \"%s\":\n%s", cs[c].mode, wants[i], j);
		const char *nl = strchr(j, '\n');
		char *line0 = xstrndup(j, nl ? (size_t)(nl - j) : strlen(j));
		CHECK(!contains(line0, "->") && !contains(j, "partial files are removed"), "%s: copy mode's header or footer:\n%s",
		      cs[c].mode, j);
		if (entries) {
			CHECK(contains(j, "entries/s") && !contains(j, "READS") && contains(j, "IMG_4400.CR2"),
			      "%s: entries, no reader lines, the entry in hand:\n%s", cs[c].mode, j);
			char *st = ui_status_line(&s);
			CHECK(contains(st, "entries"), "%s: status line \"%s\"", cs[c].mode, st);
			free(st);
		}
		for (int w = 20; w < 140; w++) {
			ui_frame fw = mkframe(w, 40, false, src, 1, NULL);
			strvec lw = ui_render(&fw, &s, h);
			check_frame(&lw, w, 40, "%s at width %d", cs[c].mode, w);
			strvec_free(&lw);
		}
		s.done = true;
		strvec ld = ui_render(&f, &s, h);
		char *jd = joined(&ld, true);
		CHECK(contains(jd, "DONE in"), "%s: a finished frame doesn't say DONE", cs[c].mode);
		free(jd);
		strvec_free(&ld);
		free(line0);
		free(w0);
		free(w1);
		free(j);
		free(first);
		strvec_free(&ls);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
}

/* Fastest first (Q, December 16th, 2026): a file moving fast goes above one
 * nearer done that trickles; progress only breaks ties, so files with no rate
 * yet keep the old order. */
TEST(file_list_fastest_first)
{
	status_snapshot s = fake_snapshot(mono_ns());
	status_active a[] = {
	    {.show = "a-99-slow.bin", .size = 100, .done = 99, .rate = 20e3, .rate_ok = true, .reading = true, .age = 60 * NS_S},
	    {.show = "b-10-fast.bin", .size = 100, .done = 10, .rate = 300e6, .rate_ok = true, .reading = true, .age = 60 * NS_S},
	    {.show = "c-50-mid.bin", .size = 100, .done = 50, .rate = 5e6, .rate_ok = true, .reading = true, .age = 60 * NS_S},
	    {.show = "d-90-none.bin", .size = 100, .done = 90, .reading = true, .age = 60 * NS_S},
	};
	set_actives(&s, a, QC_LEN(a));
	ui_history *h = ui_history_new(s.start);
	ui_frame f = mkframe(120, 60, true, NULL, 0, NULL);
	char names[16], colors[26];
	order(&f, &s, h, names, colors);
	CHECK(strcmp(names, "bcad") == 0, "order %s, want fastest first: bcad", names);
	ui_history_free(h);
	status_snapshot_free(&s);
}

/* A destination SSD the OS doesn't send TRIM to is flagged on its line (it
 * slows to a crawl once its spare blocks run out); one with TRIM, one whose
 * TRIM isn't known, and the source are not. */
TEST(dest_without_trim_is_flagged)
{
	struct {
		bool known, trim;
		const char *role;
		bool want;
	} cases[] = {
	    {true, false, "dest", true}, {true, true, "dest", false}, {false, false, "dest", false}, {true, false, "source", false},
	};
	for (size_t c = 0; c < QC_LEN(cases); c++) {
		status_snapshot s = fake_snapshot(mono_ns());
		for (size_t i = 0; i < s.devices.n; i++) {
			status_device_view *d = &s.devices.v[i];
			if (strcmp(d->role, "dest") == 0)
				snprintf(d->role, sizeof d->role, "%s", cases[c].role);
			d->info.trim_known = cases[c].known;
			d->info.trim = cases[c].trim;
		}
		ui_history *h = ui_history_new(s.start);
		ui_frame f = mkframe(160, 60, true, NULL, 0, NULL);
		strvec ls = ui_render(&f, &s, h);
		bool found = false;
		for (size_t i = 0; i < ls.n; i++)
			found = found || contains(ls.v[i], "no TRIM");
		CHECK(found == cases[c].want, "case %zu (%s, known %d, trim %d): flagged %d, want %d", c, cases[c].role,
		      cases[c].known, cases[c].trim, found, cases[c].want);
		strvec_free(&ls);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
}
