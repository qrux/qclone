/* test_golden.c: new in the C port. Byte-for-byte checks against what the Go
 * version printed: the files in tests/golden/ui were written by the Go package
 * (a generator test run against the Go sources before they were retired)
 * from these same snapshots, and each test here builds the same text and
 * compares. The formatters over a table of values, corner cases included
 * (halves, NaN, infinities, invalid UTF-8); frames at every width the fit
 * test draws; every mode; v6's lines; the file list; the chart; and a long
 * list of snapshot variants, each with its summary and status line. */
#include "fixtures.h"

#include <math.h>

/* --- the writer: what Go's generator did ------------------------------------ */

static void lines_out(sbuf *g, const strvec *ls)
{
	for (size_t i = 0; i < ls->n; i++) {
		sb_add(g, ls->v[i]);
		sb_addc(g, '\n');
	}
}

static void frame_out(sbuf *g, const char *title, const ui_frame *f, const status_snapshot *s, ui_history *h)
{
	sb_printf(g, "## %s %dx%d color=%s\n", title, f->w, f->h, f->color ? "true" : "false");
	strvec ls = ui_render(f, s, h);
	lines_out(g, &ls);
	strvec_free(&ls);
}

static void text_out(sbuf *g, const char *title, const status_snapshot *s)
{
	sb_printf(g, "## %s summary\n", title);
	strvec ls = ui_summary(s);
	lines_out(g, &ls);
	strvec_free(&ls);
	sb_printf(g, "## %s status\n", title);
	char *l = ui_status_line(s);
	sb_printf(g, "%s\n", l);
	free(l);
}

/* esc is the generator's escape: printable ASCII but \ as is, every other
 * byte as \xNN, in brackets. */
static const char *esc(sbuf *tmp, const char *s)
{
	sb_reset(tmp);
	sb_addc(tmp, '[');
	for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
		if (*c >= 0x20 && *c <= 0x7e && *c != '\\')
			sb_addc(tmp, (char)*c);
		else
			sb_printf(tmp, "\\x%02x", *c);
	}
	sb_addc(tmp, ']');
	return sb_str(tmp);
}

static unsigned long long bits(double v)
{
	uint64_t u;
	memcpy(&u, &v, sizeof u);
	return (unsigned long long)u;
}

/* compare checks g against the golden file, naming the first line that
 * differs. */
static void compare(sbuf *g, const char *name)
{
	char *path = xasprintf("%s/tests/golden/ui/%s", t_repo(), name);
	/* QCLONE_GOLDEN_WRITE=1 rewrites the golden file from this build: for a
	 * deliberate change to what the screen shows (review the diff). */
	if (getenv("QCLONE_GOLDEN_WRITE") != NULL) {
		FILE *w = fopen(path, "w");
		REQUIRE(w != NULL, "can't write %s", path);
		fputs(sb_str(g), w);
		fclose(w);
	}
	size_t n;
	char *want = t_read_file(path, &n);
	REQUIRE(want != NULL, "can't read %s", path);
	const char *got = sb_str(g);
	if (strcmp(got, want) != 0) {
		const char *a = got, *b = want;
		int line = 1;
		while (*a && *a == *b) {
			if (*a == '\n')
				line++;
			a++;
			b++;
		}
		while (a > got && a[-1] != '\n') {
			a--;
			b--;
		}
		const char *ae = strchr(a, '\n'), *be = strchr(b, '\n');
		int al = ae ? (int)(ae - a) : (int)strlen(a), bl = be ? (int)(be - b) : (int)strlen(b);
		const char *hdr = got;
		for (const char *p = got; p < a; p++)
			if (p[0] == '#' && p[1] == '#' && (p == got || p[-1] == '\n'))
				hdr = p;
		const char *he = strchr(hdr, '\n');
		CHECK(false, "%s differs from Go's at line %d (in %.*s):\n  got:  \"%.*s\"\n  want: \"%.*s\"", name, line,
		      he ? (int)(he - hdr) : 0, hdr, al, a, bl, b);
	}
	free(want);
	free(path);
}

/* --- the formatters ------------------------------------------------------------ */

TEST(golden_format)
{
	sbuf g = {0}, e1 = {0}, e2 = {0};
	double inf = INFINITY, nan;
	uint64_t go_nan = 0x7FF8000000000001ULL; /* Go's math.NaN() */
	memcpy(&nan, &go_nan, sizeof nan);
	int64_t bytes[] = {0,       1,       999,     1000,    1001,    9994,           9995,       9999,   99949, 99950,
	                   999949,  999950,  999999,  1234567, 22700000000LL, 1LL << 62, INT64_MAX, -5,     -1000};
	for (size_t i = 0; i < QC_LEN(bytes); i++)
		sb_printf(&g, "Bytes(%lld) = %s\n", (long long)bytes[i], ui_bytes(bytes[i]).s);
	double rs[] = {0,    -1,   1e-9, 0.4,    0.5,  1,    1.5,   2.5,   999.4,  999.5, 999.96, 1e3, 1005,
	               9995, 9994.9, 2e6, 499.99e6, 1e12, 1e15, 1e18, 1e300, inf, 12345.5, 1250, 1350};
	for (size_t i = 0; i < QC_LEN(rs); i++)
		sb_printf(&g, "Rate(%016llx) = %s\n", bits(rs[i]), ui_rate(rs[i]).s);
	double sh[] = {0, 0.5, 1, 9.94, 9.95, 9.96, 99.5, 999.4, 999.5, 1000, 1500, 1.25e6, 2e9, 64e3, 1e15, 1e20, 0.25,
	               0.05, 0.15, 2.5, 1.05e6, 1.15e6};
	for (size_t i = 0; i < QC_LEN(sh); i++)
		sb_printf(&g, "Short(%016llx) = %s\n", bits(sh[i]), ui_short(sh[i]).s);
	int64_t ch[] = {0, 100, 1024, 1536, 4096, 1 << 20, 3 << 20, (1 << 20) + 1024, 256 << 10, -1024};
	for (size_t i = 0; i < QC_LEN(ch); i++)
		sb_printf(&g, "Chunk(%lld) = %s\n", (long long)ch[i], ui_chunk(ch[i]).s);
	double os[] = {0, 100, 1024, 1536, 2560, 65536, 1 << 20, 1.5 * (1 << 20), 1048575, 1e12, nan, inf};
	for (size_t i = 0; i < QC_LEN(os); i++)
		sb_printf(&g, "OpSize(%016llx) = %s\n", bits(os[i]), ui_op_size(os[i]).s);
	int64_t cs[] = {0, 1, 12, 123, 1234, 12345, 1234567, -1, -1234, -123456, INT64_MAX, INT64_MIN};
	for (size_t i = 0; i < QC_LEN(cs); i++)
		sb_printf(&g, "Count(%lld) = %s\n", (long long)cs[i], ui_count(cs[i]).s);
	int64_t durs[] = {0,
	                  1,
	                  999,
	                  1000,
	                  1500,
	                  -5 * NS_S,
	                  499 * NS_MS,
	                  500 * NS_MS,
	                  1500 * NS_MS,
	                  2500 * NS_MS,
	                  59500 * NS_MS,
	                  59999 * NS_MS,
	                  60 * NS_S,
	                  210 * NS_S,
	                  3599 * NS_S,
	                  3600 * NS_S,
	                  3900 * NS_S,
	                  (3 * 3600 + 4 * 60 + 5) * NS_S,
	                  100 * 3600 * NS_S,
	                  1000 * 3600 * NS_S,
	                  1234567891,
	                  3601 * NS_S,
	                  NS_MS,
	                  1500 * NS_US,
	                  80 * NS_US,
	                  999500,
	                  3140 * NS_US,
	                  9990 * NS_US,
	                  10 * NS_MS,
	                  412 * NS_MS,
	                  999600 * NS_US,
	                  1550 * NS_MS,
	                  -1500 * NS_MS,
	                  INT64_MAX,
	                  INT64_MIN};
	for (size_t i = 0; i < QC_LEN(durs); i++) {
		long long d = (long long)durs[i];
		sb_printf(&g, "Clock(%lld) = %s\n", d, ui_clock(durs[i]).s);
		sb_printf(&g, "Ago(%lld) = %s\n", d, ui_ago(durs[i]).s);
		sb_printf(&g, "Span(%lld) = %s\n", d, ui_span(durs[i]).s);
		sb_printf(&g, "latency(%lld) = %s\n", d, ui_latency(durs[i]).s);
		sb_printf(&g, "Duration(%lld) = %s\n", d, ui_duration(durs[i]).s);
		sb_printf(&g, "RoundMs(%lld) = %s\n", d, ui_duration(ui_round_dur(durs[i], NS_MS)).s);
		sb_printf(&g, "RoundS(%lld) = %lld\n", d, (long long)ui_round_dur(durs[i], NS_S));
	}
	double ps[] = {nan, -1, 0, 0.0001, 0.449, 0.99999, 1, 2, 0.5, 0.125, 0.0005, 0.3, 0.7};
	for (size_t i = 0; i < QC_LEN(ps); i++)
		sb_printf(&g, "Percent(%016llx) = %s\n", bits(ps[i]), ui_percent(ps[i]).s);
	double gs[] = {0, 0.41, -0.03, 0.005, -0.005, 0.015, 0.025, -0.025, nan, inf, -inf, 1.5, -0.0001};
	for (size_t i = 0; i < QC_LEN(gs); i++)
		sb_printf(&g, "Gain(%016llx) = %s\n", bits(gs[i]), ui_gain(gs[i]).s);
	double rc[] = {0, 1e-6, 0.05, 0.15, 500, 999.94, 999.95, 6.93e3, 101e3, 83.4e3, 1.3e6, 999.96e3, 1e15, 1e18, inf, -5,
	               0.25, 12.25};
	for (size_t i = 0; i < QC_LEN(rc); i++)
		sb_printf(&g, "RateCol(%016llx) = %s\n", bits(rc[i]), esc(&e1, ui_rate_col(rc[i]).s));
	int64_t lc[] = {0, 1, 300, 499, 500, 262144, 999499, 999500, 2880000, 1880000000LL, 23456789000000LL, INT64_MAX,
	                -400, -600};
	for (size_t i = 0; i < QC_LEN(lc); i++)
		sb_printf(&g, "LeftCol(%lld) = %s\n", (long long)lc[i], esc(&e1, ui_left_col(lc[i]).s));
	int64_t sc[] = {0,           300,         3000,           262144,         999949,          999950,
	                25000000,    384LL << 20, 3400000000LL,   1880000000LL,   10700000000LL,   4000000000000LL,
	                -5,          INT64_MAX,   1250,           1350};
	for (size_t i = 0; i < QC_LEN(sc); i++)
		sb_printf(&g, "SizeCol(%lld) = %s\n", (long long)sc[i], esc(&e1, ui_size_col(sc[i]).s));
	const char *strs[] = {"", "abc", "hello world", "ファイル名テスト", "a\xff" "b\xfe" "c", "café-ünïcode.txt",
	                      "x\x1b[2Jy\nz\xc2\x85w\x7f"};
	for (size_t i = 0; i < QC_LEN(strs); i++) {
		for (int n = -1; n <= 12; n++) {
			char *a = ui_trunc_left(strs[i], n), *b = ui_trunc_right(strs[i], n);
			sb_printf(&g, "TruncLeft(%s, %d) = ", esc(&e1, strs[i]), n);
			sb_printf(&g, "%s\n", esc(&e2, a));
			sb_printf(&g, "TruncRight(%s, %d) = ", esc(&e1, strs[i]), n);
			sb_printf(&g, "%s\n", esc(&e2, b));
			free(a);
			free(b);
		}
		char *c = ui_clean(strs[i]), *q = ui_shell_quote(strs[i]);
		sb_printf(&g, "Clean(%s) = ", esc(&e1, strs[i]));
		sb_printf(&g, "%s\n", esc(&e2, c));
		sb_printf(&g, "ShellQuote(%s) = ", esc(&e1, strs[i]));
		sb_printf(&g, "%s\n", esc(&e2, q));
		free(c);
		free(q);
	}
	const char *qs[] = {"/Volumes/Photos", "/Users/q/it's", "/a b/c",     "/café",   "/x\x1b[31m",
	                    "/a\nb",           "/bad\xfe",      "/c1\xc2\x85",  "/it's\t", "/back\\slash\x7f",
	                    "\xef\xbf\xbd",    "\xed\xa0\x80",  "\xf4\x90\x80\x80", "\xe0\x80\x80", "\xc0\xaf"};
	for (size_t i = 0; i < QC_LEN(qs); i++) {
		char *q = ui_shell_quote(qs[i]), *c = ui_clean(qs[i]);
		sb_printf(&g, "ShellQuote(%s) = ", esc(&e1, qs[i]));
		sb_printf(&g, "%s\n", esc(&e2, q));
		sb_printf(&g, "Clean(%s) = ", esc(&e1, qs[i]));
		sb_printf(&g, "%s\n", esc(&e2, c));
		free(q);
		free(c);
	}
	char y200[220], d50[120], n60[80];
	snprintf(y200, sizeof y200, "dir/%0200d", 0);
	memset(y200 + 4, 'y', 200);
	for (int i = 0; i < 50; i++)
		memcpy(d50 + 2 * i, "d/", 2);
	strcpy(d50 + 100, "f");
	strcpy(n60, "noext/");
	memset(n60 + 6, 'n', 60);
	n60[66] = 0;
	const char *paths[] = {
	    "photos/2011/a-ridiculously-long-file-name-from-a-camera-export-0001.jpg",
	    "a/b/c/d/e/f/g/h/i/j/k/l/m/n/o/p/q/r/s/t/u/v/w/x/y/z/a-long-file-name-here-xxxxxxxxxx.mov",
	    "short/name.txt",
	    "x",
	    y200,
	    d50,
	    "/abs/olute/path/to/some-file-with-a-name.tar.gz",
	    "trailing/slash/",
	    "a//b//c-file-name-that-is-long.ext",
	    "ファイル/フォルダ/とても長いファイル名のテストです.jpg",
	    ".hidden/.config-file-with-long-name",
	    n60,
	    "bad\xff/na\xfeme-with-bad-bytes-in-it.bin",
	    "x/y.verylongextensionthatgoesonandon",
	};
	for (size_t i = 0; i < QC_LEN(paths); i++) {
		for (int n = 0; n <= 90; n += 3) {
			char *f = ui_fit_path(paths[i], n);
			sb_printf(&g, "FitPath(%s, %d) = ", esc(&e1, paths[i]), n);
			sb_printf(&g, "%s\n", esc(&e2, f));
			free(f);
		}
	}
	double gl[] = {-0.3, 0, 0.01, 0.5, 0.99, 1 - 1e-9, 1 - 2e-9, 1, 1.5};
	for (size_t i = 0; i < QC_LEN(gl); i++)
		sb_printf(&g, "glyph(%016llx) = [%c]\n", bits(gl[i]), ui_glyph(gl[i]));
	struct {
		double lo, hi;
		int rows;
	} lad[] = {{1.4e6, 525e6, 12}, {1.4e6, 525e6, 4}, {2e6, 8e6, 9}, {50e6, 50e6, 12}, {10e3, 32e6, 1},
	           {3e8 / 1.2, 3.6e8 * 1.02, 9}, {1, 2, 0}};
	for (size_t i = 0; i < QC_LEN(lad); i++) {
		int rows = QC_MAX(lad[i].rows, 1);
		double b[16];
		ui_ladder(lad[i].lo, lad[i].hi, lad[i].rows, b);
		sb_printf(&g, "ladder(%016llx, %016llx, %d) =", bits(lad[i].lo), bits(lad[i].hi), lad[i].rows);
		for (int k = 0; k <= rows; k++)
			sb_printf(&g, " %016llx", bits(b[k]));
		sb_addc(&g, '\n');
	}
	ui_history *h = ui_history_new(NOW);
	for (int i = 0; i < 50; i++)
		ui_history_record(h, NOW + (int64_t)i * NS_S + (int64_t)(i % 4) * 250 * NS_MS, 1e6 * (double)(1 + i % 7), i >= 5,
		                  i % 9);
	int ns[] = {1, 7, 30, 45, 46, 100};
	for (size_t i = 0; i < QC_LEN(ns); i++) {
		ui_column cols[100];
		int span;
		double per = ui_history_window(h, ns[i], cols, &span);
		sb_printf(&g, "window(%d) per=%016llx span=%d:", ns[i], bits(per), span);
		for (int k = 0; k < ns[i]; k++)
			sb_printf(&g, " %016llx/%d", bits(cols[k].rate), cols[k].readers);
		sb_addc(&g, '\n');
	}
	ui_history_free(h);
	compare(&g, "format.txt");
	sb_free(&g);
	sb_free(&e1);
	sb_free(&e2);
}

/* --- frames ---------------------------------------------------------------------- */

TEST(golden_fit)
{
	sbuf g = {0};
	status_snapshot s = fake_snapshot(NOW);
	ui_history *h = fit_history(&s);
	int sizes[5 + 60][2] = {{80, 24}, {100, 40}, {132, 50}, {200, 60}, {300, 100}};
	int nsizes = 5;
	for (int w = 20; w < 80; w++) {
		sizes[nsizes][0] = w;
		sizes[nsizes++][1] = 10 + w / 3;
	}
	const char *src[] = {"/Volumes/Old/photos", "/Volumes/Old/video/"};
	for (int i = 0; i < nsizes; i++) {
		for (int color = 0; color < 2; color++) {
			for (int done = 0; done < 2; done++) {
				s.done = s.canceled = done;
				ui_frame f = mkframe(sizes[i][0], sizes[i][1], color, src, 2, "/Users/q/rescue");
				strvec ls = ui_render(&f, &s, h);
				if ((!color && !done) || i < 4) {
					sb_printf(&g, "## fit done=%s %dx%d color=%s\n", done ? "true" : "false", f.w, f.h,
					          color ? "true" : "false");
					lines_out(&g, &ls);
				}
				strvec_free(&ls);
			}
		}
	}
	compare(&g, "fit.txt");
	ui_history_free(h);
	status_snapshot_free(&s);
	sb_free(&g);
}

TEST(golden_modes)
{
	sbuf g = {0};
	struct {
		const char *mode, *unit, *extra;
	} cs[] = {
	    {"scan", "", "1,234 chunks"},
	    {"files-only", "", "memory 1 GB"},
	    {"study", "", "6 mask candidates"},
	    {"remove", "entries", "records on 3 files"},
	    {"survey", "entries", "file system apfs"},
	};
	for (size_t c = 0; c < QC_LEN(cs); c++) {
		status_snapshot s = fake_snapshot(NOW);
		status_set(&s.mode, cs[c].mode);
		status_set(&s.unit, cs[c].unit);
		char *first = xasprintf("%s and more", cs[c].extra);
		set_extra(&s, first, "a second line");
		free(first);
		if (strcmp(cs[c].unit, "entries") == 0) {
			status_active a = {.show = "Photos/2019/IMG_4400.CR2", .reading = true};
			set_actives(&s, &a, 1);
		}
		ui_history *h = ui_history_new(s.start);
		ui_history_record(h, NOW - 2 * NS_S, 900, true, 1);
		const char *src[] = {"/Users/q/Photos"};
		ui_frame f = mkframe(120, 50, false, src, 1, NULL);
		frame_out(&g, cs[c].mode, &f, &s, h);
		for (int w = 20; w < 140; w += 17) {
			ui_frame fw = mkframe(w, 40, false, src, 1, NULL);
			frame_out(&g, cs[c].mode, &fw, &s, h);
		}
		const char *two[] = {"/a", "/b"};
		ui_frame fc = mkframe(100, 40, true, two, 2, NULL);
		frame_out(&g, cs[c].mode, &fc, &s, h);
		text_out(&g, cs[c].mode, &s);
		s.done = true;
		char *t = xasprintf("%s done", cs[c].mode);
		frame_out(&g, t, &f, &s, h);
		free(t);
		s.canceled = true;
		t = xasprintf("%s canceled", cs[c].mode);
		frame_out(&g, t, &f, &s, h);
		free(t);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	compare(&g, "modes.txt");
	sb_free(&g);
}

TEST(golden_scenes)
{
	sbuf g = {0};
	{ /* v6 */
		status_snapshot s = fake_snapshot(NOW);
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
		frame_out(&g, "v6", &f, &s, h);
		for (int w = 20; w < 140; w += 9) {
			ui_frame fw = mkframe(w, 40, false, src, 1, "/Volumes/New");
			frame_out(&g, "v6", &fw, &s, h);
		}
		text_out(&g, "v6", &s);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	{ /* fill */
		status_snapshot s = fake_snapshot(NOW);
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
		ui_frame f = mkframe(120, 50, true, src, 1, "/Users/q/rescue");
		frame_out(&g, "fill", &f, &s, h);
		for (int w = 20; w < 120; w += 11) {
			ui_frame fw = mkframe(w, 40, false, src, 1, "/Users/q/rescue");
			frame_out(&g, "fill", &fw, &s, h);
		}
		text_out(&g, "fill", &s);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	{ /* rescue */
		status_snapshot s = fake_snapshot(NOW);
		s.bytes_resumed = 1200000000;
		s.bad_ranges = 3;
		s.bad_bytes = 20480;
		s.bad_files = 2;
		s.files_rescued = 1;
		s.rescue = true;
		ui_history *h = ui_history_new(s.start);
		const char *src[] = {"/Volumes/Old/photos"};
		ui_frame f = mkframe(120, 50, false, src, 1, "/Users/q/rescue");
		frame_out(&g, "rescue", &f, &s, h);
		text_out(&g, "rescue", &s);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	{ /* file list columns */
		status_snapshot s = fake_snapshot(NOW);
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
		frame_out(&g, "columns", &f, &s, h);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	{ /* file list order */
		status_snapshot s = fake_snapshot(NOW);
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
		for (int i = 1; i <= UI_SINK_AFTER; i++) {
			strvec ls = ui_render(&f, &s, h);
			if (i == 1 || i == UI_SINK_AFTER) {
				sb_printf(&g, "## order %d\n", i);
				lines_out(&g, &ls);
			}
			strvec_free(&ls);
		}
		s.active.v[1].quarantined = false;
		s.active.v[1].recovered = true;
		frame_out(&g, "order c back", &f, &s, h);
		s.active.v[5].recovered = false;
		s.active.v[5].quarantined = true;
		frame_out(&g, "order f back", &f, &s, h);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	{ /* chart scale follows the window */
		status_snapshot s = fake_snapshot(NOW);
		int64_t start = NOW - 3000 * NS_S;
		s.start = start;
		ui_history *h = ui_history_new(start);
		for (int i = 0; i < 100; i++)
			ui_history_record(h, start + (int64_t)i * NS_S, i % 2 == 0 ? 500e6 : 2e6, true, 4);
		s.now = start + 100 * NS_S;
		ui_frame f = mkframe(110, 44, false, NULL, 0, NULL);
		frame_out(&g, "wild", &f, &s, h);
		for (int i = 100; i < 3000; i++)
			ui_history_record(h, start + (int64_t)i * NS_S, 50e6, true, 4);
		s.now = start + 3000 * NS_S;
		frame_out(&g, "steady", &f, &s, h);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	{ /* chart height only grows */
		status_snapshot s = fake_snapshot(NOW);
		ui_history *h = ui_history_new(s.start);
		for (int i = 0; i <= 95; i++)
			ui_history_record(h, s.start + (int64_t)i * NS_S, 2e6 + (double)i * 1e5, true, 8);
		ui_frame f = mkframe(110, 40, false, NULL, 0, NULL);
		frame_out(&g, "busy", &f, &s, h);
		size_t n = s.active.n;
		s.active.n = 0;
		frame_out(&g, "idle", &f, &s, h);
		s.active.n = n;
		frame_out(&g, "again", &f, &s, h);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	{ /* rate column stays put */
		double sets[][3] = {{90.4e3}, {102e3}, {7.9e3, 90.4e3}, {102e3, 8.4e3}, {0}};
		int counts[] = {1, 1, 2, 2, 1};
		for (int huge = 0; huge < 2; huge++) {
			for (size_t k = 0; k < QC_LEN(sets); k++) {
				status_snapshot s = fake_snapshot(NOW);
				set_actives(&s, NULL, 0);
				for (int i = 0; i < counts[k]; i++) {
					char name[16];
					snprintf(name, sizeof name, "f%d.bin", i);
					double r = sets[k][i];
					push_active(&s, (status_active){.show = name, .size = 1000000, .done = 500000, .rate = r,
					                                .rate_ok = r > 0, .reading = true, .age = NS_S});
				}
				if (huge)
					push_active(&s, (status_active){.show = "huge.img", .size = 20000000000000LL, .done = 1000000000000LL,
					                                .rate = 2e6, .rate_ok = true, .reading = true, .age = NS_S});
				ui_history *h = ui_history_new(s.start);
				ui_frame f = mkframe(140, 60, false, NULL, 0, NULL);
				frame_out(&g, "stays put", &f, &s, h);
				ui_history_free(h);
				status_snapshot_free(&s);
			}
		}
	}
	compare(&g, "scenes.txt");
	sb_free(&g);
}

/* --- variants ---------------------------------------------------------------------- */

static void set_tuner(tuner_status *t, const char *mode, int readers)
{
	*t = (tuner_status){.readers = readers};
	snprintf(t->mode, sizeof t->mode, "%s", mode);
}

/* vary applies variant i to s; false past the last. */
static bool vary(int i, status_snapshot *s, const char **name)
{
	status_device_view *d = s->devices.v;
	switch (i) {
	case 0: *name = "base"; break;
	case 1: *name = "canceled"; s->canceled = s->done = true; break;
	case 2: *name = "done"; s->done = true; break;
	case 3: *name = "rescue header"; s->rescue = true; break;
	case 4: *name = "scanning"; s->scanning = true; break;
	case 5: *name = "no avg"; s->avg = 0; break;
	case 6: *name = "no rate"; s->rate_ok = false; break;
	case 7: *name = "done no rate"; s->done = true; s->rate_ok = false; break;
	case 8:
		*name = "done no rate bad";
		s->done = true;
		s->rate_ok = false;
		s->bad_ranges = 2;
		s->bad_bytes = 4096;
		s->bad_files = 1;
		break;
	case 9: *name = "bad not rescued"; s->bad_ranges = 1; s->bad_bytes = 512; s->bad_files = 1; break;
	case 10: *name = "links"; s->links = 12; break;
	case 11: *name = "tuner measuring"; set_tuner(&s->tuner, "measuring", 0); s->tuner.base = 8; break;
	case 12:
		*name = "tuner measuring rate";
		set_tuner(&s->tuner, "measuring", 0);
		s->tuner.base = 8;
		s->tuner.rate = 3e8;
		break;
	case 13: *name = "tuner warming"; set_tuner(&s->tuner, "warming up", 4); break;
	case 14: *name = "tuner fixed"; set_tuner(&s->tuner, "fixed", 6); break;
	case 15:
		*name = "tuner waiting";
		set_tuner(&s->tuner, "waiting for work", 6);
		one_decision(&s->tuner, 30 * NS_S, 6, 10, 0, false, "too few flying reads");
		break;
	case 16:
		*name = "tuner starved";
		set_tuner(&s->tuner, "holding", 8);
		s->tuner.next_check = 500 * NS_MS;
		one_decision(&s->tuner, 30 * NS_S, 8, 4, 0, false, "starved");
		break;
	case 17:
		*name = "tuner slower";
		set_tuner(&s->tuner, "holding", 8);
		s->tuner.next_check = 61 * NS_S;
		one_decision(&s->tuner, 30 * NS_S, 8, 12, -0.03, false, "not kept");
		break;
	case 18:
		*name = "tuner other note";
		set_tuner(&s->tuner, "", 8);
		one_decision(&s->tuner, 30 * NS_S, 8, 12, 0.5, false, "weird");
		break;
	case 19:
		*name = "tuner fewer kept";
		set_tuner(&s->tuner, "holding", 4);
		one_decision(&s->tuner, 30 * NS_S, 8, 4, 0.07, false, "kept");
		s->tuner.changes = 1;
		break;
	case 20: *name = "slow off"; set_tuner(&s->slow_tuner, "off", 0); break;
	case 21: *name = "slow off done"; set_tuner(&s->slow_tuner, "off", 0); s->done = true; break;
	case 22: *name = "tuner fixed done"; set_tuner(&s->tuner, "fixed", 6); s->done = true; break;
	case 23:
		*name = "disk idle";
		d[0].idle = true;
		d[0].window = 125 * NS_S;
		d[0].errors = 2;
		break;
	case 24: *name = "disk idle clean"; d[1].idle = true; d[1].window = 3 * NS_S; break;
	case 25: *name = "disk not ok"; d[1].ok = false; break;
	case 26: {
		*name = "disk both";
		status_device_view v = {.ok = true, .info = dev_info("disk5", "WD Blue", "SATA", "Rotational"),
		                        .rates = rates(5e6, 4e6, 0.5, 3 * NS_MS, 1.25), .retries = 3};
		snprintf(v.role, sizeof v.role, "source+dest");
		s->devices.n = 0;
		vec_push(&s->devices, v);
		break;
	}
	case 27: {
		*name = "disk odd";
		status_device_view v = {.ok = true, .info = dev_info("disk9", "", "", "Hybrid"),
		                        .rates = rates(5e6, 4e6, 2, 80 * NS_US, 0)};
		snprintf(v.role, sizeof v.role, "weird");
		s->devices.n = 0;
		vec_push(&s->devices, v);
		break;
	}
	case 28: *name = "disk slow"; d[0].rates = rates(3e3, 0, 1.5, 1550 * NS_MS, 2.05); break;
	case 29: *name = "no errors"; s->errors = 0; break;
	case 30: *name = "no active"; set_actives(s, NULL, 0); break;
	case 31: *name = "no active done"; set_actives(s, NULL, 0); s->done = true; break;
	case 32: *name = "no active scanning"; set_actives(s, NULL, 0); s->scanning = true; break;
	case 33:
		*name = "quiet queue";
		s->stuck = 0;
		s->quarantined = 0;
		status_set(&s->queue_how, "default");
		break;
	case 34: *name = "queue set"; status_set(&s->queue_how, "set"); s->quarantined = 1; break;
	case 35: *name = "no reads"; s->in_fly = s->in_slow = s->in_try = s->in_probe = 0; break;
	case 36: *name = "phase gentle"; status_set(&s->phase, "gentle return"); s->returned = 1000000000; break;
	case 37:
		*name = "phase grind";
		status_set(&s->phase, "grind");
		s->returned = 500000000;
		s->ground = 2000000;
		s->skipped_ranges = 1;
		s->skipped_bytes = 4096;
		s->sweeps = 1;
		status_set(&s->erc, "capped at 7 s");
		break;
	case 38: *name = "phase scan"; status_set(&s->mode, "scan"); status_set(&s->phase, "sweep"); break;
	case 39: *name = "dst problem"; status_set(&s->dst_problem, "it went away\x1b[2J"); break;
	case 40:
		*name = "ordered writer";
		s->ordered = s->writer_waiting = true;
		s->units = 1;
		s->scratch_cap = 0;
		s->batches = 1;
		s->flush_time = 1234567891;
		s->buffer_peak = 3000000000LL;
		s->landed_adjacent = 10;
		s->landed_apart = 1;
		s->landed_split = 2;
		status_set(&s->layout, "unix");
		break;
	case 41:
		*name = "ordered no batches";
		s->ordered = true;
		status_set(&s->layout, "finder");
		s->units = 3;
		s->units_in = 1;
		status_set(&s->unit_now, "");
		break;
	case 42:
		*name = "entries scanning";
		status_set(&s->mode, "remove");
		status_set(&s->unit, "entries");
		s->scanning = true;
		s->files_total = 0;
		break;
	case 43:
		*name = "entries counted";
		status_set(&s->mode, "survey");
		status_set(&s->unit, "entries");
		s->rate = 1234.5;
		s->avg = 99.4;
		s->peak = 0;
		break;
	case 44: *name = "idle short"; s->idle = 3 * NS_S; break;
	case 45: *name = "mode failed skipped"; status_set(&s->mode, "study"); s->scanning = true; break;
	case 46:
		*name = "chunk disk";
		status_set(&s->chunk_how, "disk");
		s->peak_stuck = 0;
		s->probed = 1;
		s->probed_fresh = 0;
		break;
	case 47: *name = "chunk measured"; status_set(&s->chunk_how, "measured"); s->chunk = 100000; break;
	case 48:
		*name = "unicode";
		status_set(&s->active.v[0].show, "café/ünïcode-ファイル名-with-a-long-tail-name.jpg");
		status_set(&s->active.v[1].show, "bad\xffname\n.txt");
		status_set(&s->error_file, "/tmp/errs/ファイル-errors.txt");
		status_set(&s->last_error, "read \x1b[31mred\x1b[0m: bad");
		break;
	case 49: *name = "huge peak"; s->peak = INFINITY; s->avg = 1e300; break;
	case 50: *name = "one file"; s->files_done = 1; s->bytes_resumed = s->bytes_zeroed = 0; break;
	case 51:
		*name = "nothing new";
		s->bytes_done = 1000;
		s->bytes_resumed = 600;
		s->bytes_zeroed = 400;
		break;
	case 52: *name = "failed fill"; s->files_failed = 0; s->bytes_skipped = 0; break;
	case 53: *name = "sweep no of"; s->sweep = 1; s->sweep_of = 0; s->probed = 0; s->in_probe = 1; break;
	case 54:
		*name = "sweep one";
		s->sweep = 3;
		s->sweep_of = 1;
		s->sweep_done = 1;
		s->probed = 5;
		s->probed_fresh = 5;
		break;
	case 55: *name = "total zero done"; s->bytes_total = 0; s->done = true; break;
	case 56:
		*name = "active quirks";
		s->active.v[0].size = s->active.v[0].done = 0;
		s->active.v[1].quarantined = true;
		s->active.v[1].age = 300 * NS_S;
		s->active.v[2].done = 30000000;
		s->active.v[3].age = 7200 * NS_S;
		break;
	default: return false;
	}
	return true;
}

TEST(golden_variants)
{
	sbuf g = {0};
	const char *name;
	for (int i = 0;; i++) {
		status_snapshot s = fake_snapshot(NOW);
		if (!vary(i, &s, &name)) {
			status_snapshot_free(&s);
			break;
		}
		ui_history *h = ui_history_new(s.start);
		for (int k = 0; k < 60; k++)
			ui_history_record(h, s.start + (int64_t)k * NS_S, 3e8 + (double)k * 1e6, true, 4 + k % 5);
		const char *src1[] = {"/Volumes/Old/a-folder-with-a-rather-long-name/"};
		ui_frame f1 = mkframe(100, 45, false, src1, 1, "/Users/q/some/deep/destination/folder");
		frame_out(&g, name, &f1, &s, h);
		const char *src2[] = {"/src"};
		ui_frame f2 = mkframe(64, 30, true, src2, 1, "/dst");
		frame_out(&g, name, &f2, &s, h);
		text_out(&g, name, &s);
		ui_history_free(h);
		status_snapshot_free(&s);
	}
	compare(&g, "variants.txt");
	sb_free(&g);
}
