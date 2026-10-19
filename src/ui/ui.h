/* ui.h: qclone's display: the full-screen terminal display (frames, the
 * speed chart and its history, the reads in flight, the files being read,
 * the disks, the tuners), the --plain status line, the summary lines, and
 * the formatting helpers everything else prints with. Its text is the Go
 * version's, byte for byte.
 *
 * Sizes and rates are decimal (kB, MB, GB), as Finder and drive makers use.
 *
 * Ownership: a returned char * (or strvec) is the caller's to free. The
 * fixed-size formatters return a ui_text by value, so they can be used inside
 * an expression: sb_printf(&b, "%s of %s", ui_bytes(a).s, ui_bytes(n).s)
 * (the text lives until the end of the full expression). Times are int64
 * nanoseconds; instants are on mono_ns()'s clock, as in status.h. */
#ifndef QCLONE_UI_H
#define QCLONE_UI_H

#include "base/base.h"
#include "status/status.h"

/* ui_text is one formatted value. UI_TEXT holds the longest any formatter
 * here can make (a rate of 1e308 B/s printed in full, as Go does). */
#define UI_TEXT 352
typedef struct {
	char s[UI_TEXT];
} ui_text;

/* --- formatting ----------------------------------------------------------- */

/* ui_bytes formats a byte count: 999 B, 1.2 kB, 34.5 MB, 1.23 GB. */
ui_text ui_bytes(int64_t n);
/* ui_rate formats bytes/s. A positive rate never prints as zero. */
ui_text ui_rate(double bps);
/* ui_short formats bytes/s for the chart axis: 500M, 1.5M, 2G, 64k. */
ui_text ui_short(double v);
/* ui_chunk formats a chunk size in binary units, since chunks are powers of
 * two: 256K, 4M. */
ui_text ui_chunk(int64_t n);
/* ui_op_size is a measured average size per disk op, rounded: "64K", "1.0M". */
ui_text ui_op_size(double n);
/* ui_count formats an integer with thousands separators. */
ui_text ui_count(int64_t n);
/* ui_clock formats a duration (ns) as H:MM:SS. */
ui_text ui_clock(int64_t d);
/* ui_ago formats a short past duration: 4s, 3m, 2h. */
ui_text ui_ago(int64_t d);
/* ui_span formats a chart's time span: 45s, 4m30s, 1h05m. */
ui_text ui_span(int64_t d);
/* ui_percent formats a fraction: 44.9%, 100%. */
ui_text ui_percent(double f);
/* ui_gain formats a ratio minus one: +41%, -3%. */
ui_text ui_gain(double g);
/* ui_rate_col formats a rate for the file list's column, always 10 wide: one
 * decimal, padded to three digits, and a unit padded to one width
 * ("101.0 kB/s", "  6.9 kB/s", "  1.3 MB/s"), so the column never moves. A
 * positive rate never shows as 0.0. */
ui_text ui_rate_col(double bps);
/* UI_LEFT_COL_W is ui_left_col's width: "23,456,789 MB", a 2-digit TB in MB. */
#define UI_LEFT_COL_W 13
/* ui_left_col formats the bytes a file has left to copy for the file list:
 * in MB with thousands commas, or in kB under 1 MB, right-aligned in
 * UI_LEFT_COL_W columns (enough for 99 TB), so the column never moves. A
 * positive count shows as at least 1 kB. */
ui_text ui_left_col(int64_t n);
/* ui_size_col is a size in kB, MB, GB or TB (decimal), always 8 wide: one
 * decimal, padded to three digits, so a column of them stays right-aligned
 * ("  3.4 GB", " 25.0 MB", "402.7 MB"). Under 1 kB still shows in kB. */
ui_text ui_size_col(int64_t n);
/* ui_duration is Go's time.Duration.String: "1.234s", "4m5s", "1h0m0s",
 * "0s", "1.5ms". */
ui_text ui_duration(int64_t d);
/* ui_round_dur is Go's Duration.Round: d rounded to a multiple of m, halves
 * away from zero (m <= 0: d unchanged). */
int64_t ui_round_dur(int64_t d, int64_t m);

/* ui_trunc_left keeps the end of s within n characters (runes):
 * "...hotos/IMG_4400.CR2". */
char *ui_trunc_left(const char *s, int n);
/* ui_trunc_right keeps the start of s within n characters. */
char *ui_trunc_right(const char *s, int n);
/* ui_clean replaces control characters with '?', so a file name can't carry
 * escape sequences or line breaks into the display. Other characters stay
 * (a byte that isn't valid UTF-8 becomes U+FFFD, as Go's strings.Map). */
char *ui_clean(const char *s);
/* ui_fit_path shortens a path to n columns. The file name gives way first:
 * its start and its end (with the extension) stay, around "...". Directories
 * are kept from the top of the hierarchy; when they leave the name less than
 * 20 columns, the ones nearest the name give way to a single "...". */
char *ui_fit_path(const char *p, int n);
/* ui_shell_quote writes a path so it can be pasted into a POSIX shell (zsh,
 * bash) as it stands and can't act on the terminal (spec qclone-v7.3
 * 5.17.8). A path that's valid UTF-8 with no control byte (below 0x20, 0x7f,
 * or a C1 control, U+0080 to U+009F) goes in single quotes, each ' as '\''.
 * Anything else goes in the $'...' form, with each control, and each byte
 * that isn't part of valid UTF-8, as \xNN (a C1 control as its two UTF-8
 * bytes), and \ and ' as \\ and \'. Every path the scan, the study,
 * --remove-revfs-xattrs and the refusals print goes through it. */
char *ui_shell_quote(const char *p);
/* ui_rune_count is Go's utf8.RuneCountInString: each byte that isn't valid
 * UTF-8 counts as one. */
size_t ui_rune_count(const char *s);
/* ui_strip_ansi drops escape sequences (ESC up to and including the next
 * letter). */
char *ui_strip_ansi(const char *s);

/* --- the chart's history ---------------------------------------------------- */

/* ui_history keeps one sample per second of the run: the rate shown and the
 * reads in flight, for the chart. The chart starts at the first second with
 * a rate: time spent before anything was copied (scanning, skipping
 * unchanged files, measuring the queue) isn't drawn. It also remembers the
 * chart's height and how long each file in flight has been quarantined, so
 * one history goes with one display. Not safe for concurrent use (the TUI
 * draws under its own lock). */
typedef struct ui_history ui_history;

/* ui_history_new starts the clock at start (a mono_ns instant). */
ui_history *ui_history_new(int64_t start);
void ui_history_free(ui_history *h); /* NULL-safe */
/* ui_history_record notes what one frame showed. */
void ui_history_record(ui_history *h, int64_t now, double rate, bool ok, int readers);

/* --- frames --------------------------------------------------------------- */

/* ui_frame is the fixed context of the display. Its strings are borrowed
 * (ui_tui_new copies them). */
typedef struct {
	int w, h;
	bool color;
	const char *const *sources; /* as typed: sources[0..nsources) */
	size_t nsources;
	const char *dst; /* NULL: "" */
} ui_frame;

/* ui_render draws one frame as lines, each at most f->w columns wide
 * (clamped to 20..160), at most f->h of them. h may be NULL (Go would
 * panic): a fresh history is used for this frame alone. */
strvec ui_render(const ui_frame *f, const status_snapshot *s, ui_history *h);

/* ui_status_line is one line of counts and rates, with no paths: what
 * --plain prints. */
char *ui_status_line(const status_snapshot *s);
/* ui_summary is what's printed when qclone ends: counts, rates and where the
 * tuner ended. No paths, except the error file's name. */
strvec ui_summary(const status_snapshot *s);

/* --- the terminal ----------------------------------------------------------- */

/* ui_is_terminal reports whether fd is a terminal. */
bool ui_is_terminal(int fd);
/* ui_size gets the terminal's columns and rows, or 0, 0. */
void ui_size(int fd, int *cols, int *rows);

/* ui_tui redraws the whole screen in place, on the terminal's alternate
 * screen, and leaves the last frame in the normal scrollback when it stops.
 * Safe for concurrent use. */
typedef struct ui_tui ui_tui;

/* ui_tui_new draws on fd, which must be a terminal (a size it can't read is
 * taken as 100x40). It copies the frame's strings; hist is borrowed and must
 * outlive the TUI. fd stays the caller's. */
ui_tui *ui_tui_new(int fd, const ui_frame *frame, ui_history *hist);
void ui_tui_free(ui_tui *t); /* NULL-safe; doesn't restore the terminal */
/* ui_tui_start switches to the alternate screen and hides the cursor. */
void ui_tui_start(ui_tui *t);
/* ui_tui_draw paints one frame. Every line is rewritten and cleared to its
 * end, and the frame is sent as one write inside a synchronized update, so
 * there is no flicker on terminals that support it and no harm on those that
 * don't. Nothing happens before start or after restore. */
void ui_tui_draw(ui_tui *t, const status_snapshot *s);
/* ui_tui_restore puts the terminal back as it was. Safe to call more than
 * once. */
void ui_tui_restore(ui_tui *t);
/* ui_tui_stop restores the terminal and prints the final frame where it will
 * stay (at most 48 rows, trailing blank lines dropped). */
void ui_tui_stop(ui_tui *t, const status_snapshot *final);

/* ui_plain prints a one-line status every so often, for when the output is a
 * pipe or a log. It never prints a file or path name. */
typedef struct ui_plain ui_plain;

/* ui_plain_new prints to fd (the caller's) at most once per every ns. */
ui_plain *ui_plain_new(int fd, int64_t every);
void ui_plain_free(ui_plain *p); /* NULL-safe */
/* ui_plain_maybe prints a status line if it's time (the first call always
 * prints). */
void ui_plain_maybe(ui_plain *p, const status_snapshot *s);

#endif
