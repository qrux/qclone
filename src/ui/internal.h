/* internal.h: what ui's files share: the line builder and its styles, UTF-8
 * as Go decodes it, Go's float formatting, and the history's insides, which
 * the tests reach too. */
#ifndef QCLONE_UI_INTERNAL_H
#define QCLONE_UI_INTERNAL_H

#include "ui/ui.h"

/* --- Go's runtime behavior ------------------------------------------------ */

/* ui_fmt_float formats v as Go's fmt does with %[+][width].[prec]f: printf's
 * digits (both round the exact binary value, halves to even), but Go's
 * "+Inf", "-Inf" and "NaN" ("+NaN" with plus), padded with spaces. */
void ui_fmt_float(char *out, size_t n, int width, int prec, bool plus, double v);
/* ui_f2i is Go's float64 to int64 conversion as arm64 does it: toward zero,
 * saturating, NaN as 0 (C's own cast is undefined out of range). */
int64_t ui_f2i(double v);
/* Go's math.Log and math.Exp, bit for bit as its arm64 build computes them
 * (libm's differ in the last bit now and then, which moves a chart cell or
 * label only rarely, but it can). */
double ui_go_log(double x);
double ui_go_exp(double x);
/* Go's Duration.Seconds, .Minutes, .Hours: the same float, rounding and all. */
double ui_dur_seconds(int64_t d);
double ui_dur_minutes(int64_t d);
double ui_dur_hours(int64_t d);

/* --- UTF-8, as Go's unicode/utf8 -------------------------------------------- */

#define UI_RUNE_ERROR 0xFFFD

/* ui_utf8_decode is utf8.DecodeRuneInString of s[0..n): the rune and its
 * size, or UI_RUNE_ERROR and 1 for a byte that doesn't start valid UTF-8
 * (0 and 0 when n is 0). */
int32_t ui_utf8_decode(const char *s, size_t n, size_t *size);
/* ui_utf8_encode writes r as Go's utf8.EncodeRune does (an invalid rune as
 * U+FFFD); returns the bytes written (1..4). */
size_t ui_utf8_encode(int32_t r, char out[4]);
/* ui_runes is []rune(s): *n runes, the caller's to free. */
int32_t *ui_runes(const char *s, size_t *n);
/* ui_runes_str is string(r[0..n)). */
char *ui_runes_str(const int32_t *r, size_t n);

/* --- the line builder (draw.c) ---------------------------------------------- */

/* SGR codes. */
typedef const char *ui_style;
#define ST_PLAIN ""
#define ST_BOLD "1"
#define ST_DIM "2"
#define ST_RED "31"
#define ST_GREEN "32"
#define ST_YELLOW "33"
#define ST_BLUE "34"
#define ST_MAGENTA "35"
#define ST_CYAN "36"
#define ST_GRAY "90"
#define ST_BGREEN "1;32"
#define ST_BCYAN "1;36"
#define ST_BYELLOW "1;33"
#define ST_BRED "1;31"
#define ST_INVERSE "1;7"

/* ui_line builds one row of the display, tracking its visible width. */
typedef struct {
	sbuf b;
	int w;
	bool color;
} ui_line;

void ui_line_add(ui_line *l, ui_style st, const char *s);
void ui_line_addf(ui_line *l, ui_style st, const char *fmt, ...) QC_PRINTF(3, 4);
void ui_line_pad(ui_line *l, int to);
/* ui_line_right adds s so that it ends at column to (if there is room). */
void ui_line_right(ui_line *l, ui_style st, const char *s, int to);
/* ui_bar draws an ASCII progress bar of body characters: [##########>.....]
 * for the total, [---------->.........] for each file. */
void ui_bar(ui_line *l, int width, double frac, ui_style fill, const char *body);

/* --- the history (history.c) -------------------------------------------------- */

/* UI_SINK_AFTER is how many frames in a row a file must be quarantined
 * before the file list moves it to the bottom (two seconds at four frames a
 * second). */
#define UI_SINK_AFTER 8
/* UI_CHART_SPAN is the most the chart shows: the last 30 minutes. */
#define UI_CHART_SPAN 1800

typedef struct {
	double rate; /* mean of the positive rates shown during that second */
	int readers; /* most readers in use during that second */
} ui_sample;

/* One file's frames in a row in quarantine. */
typedef struct {
	char *show;
	int n;
} ui_streak;

struct ui_history {
	int64_t start;
	VEC(ui_sample) secs;
	ui_sample pending;
	int n;

	int chart_room; /* the most rows the chart (and readers strip) has had: it keeps them */
	int first;      /* the first second with a rate; -1 until there is one */

	VEC(ui_streak) quarantined; /* frames in a row each file in flight has been quarantined */
};

/* ui_column is one chart column's worth of seconds. */
typedef struct {
	double rate; /* 0 when there was no rate */
	int readers;
} ui_column;

/* ui_history_window fills cols[0..n) covering the copy so far (from the
 * first second with a rate, at most the last UI_CHART_SPAN seconds), newest
 * last; returns the seconds each column covers and puts the seconds in all
 * in *span. Once there are more seconds than columns, every column is used:
 * each covers span/n seconds (a fraction is fine; a second straddling two
 * columns counts in each by its share). Before that, a column is one second,
 * right-aligned. */
double ui_history_window(ui_history *h, int n, ui_column *cols, int *span);
/* ui_history_sort_files puts in order[0..n) the indexes of active[0..n) as
 * the file list shows them, and counts each one's frames in quarantine:
 * furthest along first, so the progress bars step down, except that a file
 * quarantined for UI_SINK_AFTER frames in a row goes below all the others
 * (in the same order among themselves). Ties go to the older file. */
void ui_history_sort_files(ui_history *h, const status_active *active, size_t n, size_t *order);

/* --- the renderer, shared by render.c, v6.c and tui.c ------------------------ */

#define UI_LABEL_W 8 /* " SOURCE " and the chart's "  512M |" prefix */

typedef VEC(ui_line *) line_vec;

/* renderer is one frame in the making. It owns every line it makes and the
 * strings handed to ui_keep; render.c frees them when the frame is done. */
typedef struct {
	const ui_frame *f; /* NULL for the status line */
	const status_snapshot *s;
	ui_history *h;
	int W;
	line_vec all;
	strvec keep;
} renderer;

/* ui_nl is a new, empty line, owned by r. */
ui_line *ui_nl(renderer *r);
/* ui_keep hands s to r to free at the end, and returns it. */
const char *ui_keep(renderer *r, char *s);
/* ui_eq compares a snapshot string (NULL: "") with b. */
static inline bool ui_eq(const char *a, const char *b) { return strcmp(status_str(a), b) == 0; }
const char *ui_mode_name(const char *m);
/* ui_noun is word, or words unless n is 1, in buf. */
const char *ui_noun(int64_t n, const char *word, char *buf, size_t size);
/* ui_plural is "1 word" or "N words". */
ui_text ui_plural(int64_t n, const char *word);
/* ui_rate_in is a rate in the snapshot's unit. */
ui_text ui_rate_in(const status_snapshot *s, double v);
/* ui_readers_text is what's in flight right now, by lane, as in
 * "4 flying + 12 slow + 3 trying + 8 probing x 64K". The caller's. */
char *ui_readers_text(const status_snapshot *s);
/* ui_queue_text is Q and where it came from. */
ui_text ui_queue_text(const status_snapshot *s);

/* v6.c */
void ui_spinner(renderer *r, line_vec *out);
void ui_v6(renderer *r, line_vec *out);
void ui_summary_v6(const status_snapshot *s, strvec *out);
ui_text ui_batches(int64_t n);

/* --- render.c's pieces the tests check --------------------------------------- */

/* ui_ladder fills b[0..rows] (rows+1 values) with row boundaries for a
 * log-scale axis from lo to hi, evenly spaced. rows under 1 count as 1 (b
 * must then hold 2). */
void ui_ladder(double lo, double hi, int rows, double *b);
/* ui_glyph is a chart cell filled to fraction f: ':' full, '.' partly, ' '
 * empty. */
char ui_glyph(double f);
/* ui_latency formats a disk's time per op: "412 ms", "3.1 ms", "80 us". */
ui_text ui_latency(int64_t d);

#endif
