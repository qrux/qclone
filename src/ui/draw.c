/* draw.c: one row of the display at a time (ui_line), and progress bars. */
#include "ui/internal.h"

void ui_line_add(ui_line *l, ui_style st, const char *s)
{
	if (s[0] == 0)
		return;
	if (l->color && st[0] != 0) {
		sb_printf(&l->b, "\x1b[%sm", st);
		sb_add(&l->b, s);
		sb_add(&l->b, "\x1b[0m");
	} else {
		sb_add(&l->b, s);
	}
	l->w += (int)ui_rune_count(s);
}

void ui_line_addf(ui_line *l, ui_style st, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	char *s = xvasprintf(fmt, ap);
	va_end(ap);
	ui_line_add(l, st, s);
	free(s);
}

static void add_repeat(ui_line *l, ui_style st, const char *body, int n)
{
	if (n <= 0)
		return;
	sbuf b = {0};
	for (int i = 0; i < n; i++)
		sb_add(&b, body);
	ui_line_add(l, st, sb_str(&b));
	sb_free(&b);
}

void ui_line_pad(ui_line *l, int to)
{
	if (l->w < to)
		add_repeat(l, ST_PLAIN, " ", to - l->w);
}

void ui_line_right(ui_line *l, ui_style st, const char *s, int to)
{
	int n = (int)ui_rune_count(s);
	if (l->w + 1 + n > to)
		return;
	ui_line_pad(l, to - n);
	ui_line_add(l, st, s);
}

void ui_bar(ui_line *l, int width, double frac, ui_style fill, const char *body)
{
	if (width < 3)
		return;
	int inner = width - 2;
	if (frac < 0)
		frac = 0;
	if (frac > 1)
		frac = 1;
	int n = (int)ui_f2i(frac * (double)inner);
	ui_line_add(l, ST_GRAY, "[");
	if (frac >= 1) {
		add_repeat(l, fill, body, inner);
	} else {
		add_repeat(l, fill, body, n);
		ui_line_add(l, fill, ">");
		int rest = inner - n - 1;
		if (rest > 0)
			add_repeat(l, ST_GRAY, ".", rest);
	}
	ui_line_add(l, ST_GRAY, "]");
}
