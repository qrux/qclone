/* format.c: the formatting helpers, and the bits of Go's runtime they lean
 * on (fmt's floats, Duration's methods, unicode/utf8). */
#include "ui/internal.h"

#include <math.h>

/* Go fuses a*b+c into one rounding on arm64, the macOS build; where it did,
 * the code here calls fma() itself, and nothing else may be fused. */
#pragma STDC FP_CONTRACT OFF

/* --- Go's runtime behavior ------------------------------------------------ */

void ui_fmt_float(char *out, size_t n, int width, int prec, bool plus, double v)
{
	if (isfinite(v)) {
		snprintf(out, n, plus ? "%+*.*f" : "%*.*f", width, prec, v);
		return;
	}
	/* Go: "+Inf" and "-Inf" always carry their sign; NaN only with plus. */
	const char *t = isnan(v) ? (plus ? "+NaN" : "NaN") : (v > 0 ? "+Inf" : "-Inf");
	snprintf(out, n, "%*s", width, t);
}

int64_t ui_f2i(double v)
{
	if (isnan(v))
		return 0;
	if (v >= 9223372036854775807.0)
		return INT64_MAX;
	if (v <= -9223372036854775808.0)
		return INT64_MIN;
	return (int64_t)v;
}

double ui_dur_seconds(int64_t d) { return (double)(d / NS_S) + (double)(d % NS_S) / 1e9; }
double ui_dur_minutes(int64_t d) { return (double)(d / (60 * NS_S)) + (double)(d % (60 * NS_S)) / (60 * 1e9); }
double ui_dur_hours(int64_t d) { return (double)(d / (3600 * NS_S)) + (double)(d % (3600 * NS_S)) / (60 * 60 * 1e9); }

/* ui_go_log is Go's math.Log as the arm64 build computes it: the pure Go
 * code (FreeBSD's e_log.c), with the multiply-adds Go's compiler fuses
 * there (checked against its disassembly) done as fma(). */
double ui_go_log(double x)
{
	const double ln2_hi = 6.93147180369123816490e-01, ln2_lo = 1.90821492927058770002e-10,
	             l1 = 6.666666666666735130e-01, l2 = 3.999999999940941908e-01, l3 = 2.857142874366239149e-01,
	             l4 = 2.222219843214978396e-01, l5 = 1.818357216161805012e-01, l6 = 1.531383769920937332e-01,
	             l7 = 1.479819860511658591e-01;
	/* special cases */
	if (isnan(x) || (isinf(x) && x > 0))
		return x;
	if (x < 0)
		return NAN;
	if (x == 0)
		return -INFINITY;
	/* reduce */
	int ki;
	double f1 = frexp(x, &ki);
	if (f1 < M_SQRT2 / 2) {
		f1 *= 2;
		ki--;
	}
	double f = f1 - 1;
	double k = (double)ki;
	/* compute */
	double s = f / (2 + f);
	double s2 = s * s;
	double s4 = s2 * s2;
	double p = fma(s4, fma(s4, fma(s4, l7, l5), l3), l1);
	double t2 = s4 * fma(s4, fma(s4, l6, l4), l2);
	double r = fma(s2, p, t2); /* t1 + t2, t1 = s2*p fused */
	double hf = 0.5 * f;       /* hfsq = hf*f, fused where it's used */
	double klo = k * ln2_lo;
	double x1 = fma(s, fma(hf, f, r), klo);
	double w = fma(hf, f, -x1) - f;
	return fma(k, ln2_hi, -w);
}

/* ui_go_exp is Go's math.Exp as the arm64 build computes it: Go's assembly
 * (exp_arm64.s), its fused multiply-adds as fma(). */
double ui_go_exp(double x)
{
	const double ln2_hi = 6.93147180369123816490e-01, ln2_lo = 1.90821492927058770002e-10,
	             log2e = 1.44269504088896338700e+00, overflow = 7.09782712893383973096e+02,
	             underflow = -7.45133219101941108420e+02, near_zero = 0x1p-28, p1 = 1.66666666666666657415e-01,
	             p2 = -2.77777777770155933842e-03, p3 = 6.61375632143793436117e-05,
	             p4 = -1.65339022054652515390e-06, p5 = 4.13813679705723846039e-08;
	if (isnan(x))
		return x;
	if (x > overflow)
		return INFINITY;
	if (x < underflow)
		return 0;
	if (fabs(x) < near_zero)
		return 1 + x;
	/* argument reduction, x = k*ln2 + r, |r| <= 0.5*ln2, computed as
	 * r = hi - lo for extra precision */
	double kf = x < 0 ? fma(log2e, x, -0.5) : fma(log2e, x, 0.5);
	int64_t k = (int64_t)kf; /* |kf| < 1100: in range */
	double kd = (double)k;
	double hi = fma(-kd, ln2_hi, x);
	double lo = kd * ln2_lo;
	double r = hi - lo;
	double t = r * r;
	double c = fma(t, p5, p4);
	c = fma(t, c, p3);
	c = fma(t, c, p2);
	c = fma(t, c, p1);
	c = fma(-t, c, r);
	double y = 1 - ((lo - (r * c) / (2 - c)) - hi);
	/* ldexp(y, k), inline, as the assembly does it */
	uint64_t b;
	memcpy(&b, &y, sizeof b);
	uint64_t frac = b & 0x000fffffffffffffULL;
	int64_t e = (int64_t)(b >> 52) + k;
	double m = 1;
	if (e < 1) {
		e += 52; /* denormal */
		m = 0x1p-52;
	}
	b = ((uint64_t)e << 52) | frac;
	double z;
	memcpy(&z, &b, sizeof z);
	return m * z;
}

/* fmtf is ui_fmt_float into a ui_text. */
static ui_text fmtf(int width, int prec, bool plus, double v, const char *suffix)
{
	ui_text t;
	ui_fmt_float(t.s, sizeof t.s, width, prec, plus, v);
	size_t k = strlen(t.s);
	snprintf(t.s + k, sizeof t.s - k, "%s", suffix);
	return t;
}

static ui_text textf(const char *fmt, ...) QC_PRINTF(1, 2);
static ui_text textf(const char *fmt, ...)
{
	ui_text t;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(t.s, sizeof t.s, fmt, ap);
	va_end(ap);
	return t;
}

/* --- UTF-8 ------------------------------------------------------------------ */

int32_t ui_utf8_decode(const char *str, size_t n, size_t *size)
{
	const unsigned char *s = (const unsigned char *)str;
	if (n == 0) {
		*size = 0;
		return UI_RUNE_ERROR;
	}
	unsigned c = s[0];
	if (c < 0x80) {
		*size = 1;
		return (int32_t)c;
	}
	size_t need;
	unsigned lo = 0x80, hi = 0xBF;
	int32_t r;
	if (c >= 0xC2 && c <= 0xDF) {
		need = 2;
		r = (int32_t)(c & 0x1F);
	} else if (c >= 0xE0 && c <= 0xEF) {
		need = 3;
		r = (int32_t)(c & 0x0F);
		if (c == 0xE0)
			lo = 0xA0;
		else if (c == 0xED)
			hi = 0x9F;
	} else if (c >= 0xF0 && c <= 0xF4) {
		need = 4;
		r = (int32_t)(c & 0x07);
		if (c == 0xF0)
			lo = 0x90;
		else if (c == 0xF4)
			hi = 0x8F;
	} else {
		*size = 1;
		return UI_RUNE_ERROR;
	}
	if (n < need || s[1] < lo || s[1] > hi) {
		*size = 1;
		return UI_RUNE_ERROR;
	}
	r = (r << 6) | (int32_t)(s[1] & 0x3F);
	for (size_t i = 2; i < need; i++) {
		if (s[i] < 0x80 || s[i] > 0xBF) {
			*size = 1;
			return UI_RUNE_ERROR;
		}
		r = (r << 6) | (int32_t)(s[i] & 0x3F);
	}
	*size = need;
	return r;
}

size_t ui_utf8_encode(int32_t r, char out[4])
{
	unsigned char *o = (unsigned char *)out;
	if (r >= 0 && r < 0x80) {
		o[0] = (unsigned char)r;
		return 1;
	}
	if (r >= 0x80 && r < 0x800) {
		o[0] = (unsigned char)(0xC0 | (r >> 6));
		o[1] = (unsigned char)(0x80 | (r & 0x3F));
		return 2;
	}
	if (r < 0 || r > 0x10FFFF || (r >= 0xD800 && r <= 0xDFFF))
		r = UI_RUNE_ERROR;
	if (r < 0x10000) {
		o[0] = (unsigned char)(0xE0 | (r >> 12));
		o[1] = (unsigned char)(0x80 | ((r >> 6) & 0x3F));
		o[2] = (unsigned char)(0x80 | (r & 0x3F));
		return 3;
	}
	o[0] = (unsigned char)(0xF0 | (r >> 18));
	o[1] = (unsigned char)(0x80 | ((r >> 12) & 0x3F));
	o[2] = (unsigned char)(0x80 | ((r >> 6) & 0x3F));
	o[3] = (unsigned char)(0x80 | (r & 0x3F));
	return 4;
}

size_t ui_rune_count(const char *s)
{
	size_t n = strlen(s), count = 0, size;
	for (size_t i = 0; i < n; i += size) {
		ui_utf8_decode(s + i, n - i, &size);
		count++;
	}
	return count;
}

int32_t *ui_runes(const char *s, size_t *n)
{
	size_t len = strlen(s), k = 0, size;
	int32_t *r = xmalloc((len + 1) * sizeof *r);
	for (size_t i = 0; i < len; i += size)
		r[k++] = ui_utf8_decode(s + i, len - i, &size);
	*n = k;
	return r;
}

char *ui_runes_str(const int32_t *r, size_t n)
{
	sbuf b = {0};
	char enc[4];
	for (size_t i = 0; i < n; i++)
		sb_addn(&b, enc, ui_utf8_encode(r[i], enc));
	return sb_take(&b);
}

/* --- the formatters ---------------------------------------------------------- */

static ui_text scaled(double v, const char *unit)
{
	static const char *const prefixes[] = {"k", "M", "G", "T", "P"};
	int i = -1;
	while (v >= 999.95 && i < (int)QC_LEN(prefixes) - 1) {
		v /= 1000;
		i++;
	}
	/* Go indexes prefixes[-1] and panics for a NaN; here it reads as no
	 * prefix. */
	const char *p = i < 0 ? "" : prefixes[i];
	char u[16];
	snprintf(u, sizeof u, " %s%s", p, unit);
	if (v < 9.995)
		return fmtf(0, 2, false, v, u);
	if (v < 99.95)
		return fmtf(0, 1, false, v, u);
	return fmtf(0, 0, false, v, u);
}

ui_text ui_bytes(int64_t n)
{
	if (n < 1000)
		return textf("%lld B", (long long)n);
	return scaled((double)n, "B");
}

ui_text ui_rate(double bps)
{
	if (bps <= 0)
		return textf("0 B/s");
	if (bps < 1)
		return textf("<1 B/s");
	if (bps < 1000)
		return fmtf(0, 0, false, bps, " B/s");
	return scaled(bps, "B/s");
}

ui_text ui_short(double v)
{
	static const char *const prefixes[] = {"", "k", "M", "G", "T"};
	int i = 0;
	while (v >= 999.5 && i < (int)QC_LEN(prefixes) - 1) {
		v /= 1000;
		i++;
	}
	ui_text t = fmtf(0, 1, false, v, "");
	if (v >= 9.95 || str_has_suffix(t.s, ".0"))
		t = fmtf(0, 0, false, v, "");
	size_t k = strlen(t.s);
	snprintf(t.s + k, sizeof t.s - k, "%s", prefixes[i]);
	return t;
}

ui_text ui_chunk(int64_t n)
{
	if (n >= 1 << 20 && n % (1 << 20) == 0)
		return textf("%lldM", (long long)(n >> 20));
	if (n >= 1 << 10 && n % (1 << 10) == 0)
		return textf("%lldK", (long long)(n >> 10));
	return textf("%lld", (long long)n);
}

ui_text ui_op_size(double n)
{
	if (n >= 1 << 20)
		return fmtf(0, 1, false, n / (1 << 20), "M");
	double k = n / (1 << 10);
	if (!isnan(k) && k < 1) /* Go's math.Max(1, k): NaN stays NaN */
		k = 1;
	return fmtf(0, 0, false, k, "K");
}

ui_text ui_count(int64_t n)
{
	char s[32];
	snprintf(s, sizeof s, "%lld", (long long)n);
	const char *d = s;
	bool neg = d[0] == '-';
	if (neg)
		d++;
	ui_text t;
	size_t w = 0, len = strlen(d);
	if (neg)
		t.s[w++] = '-';
	for (size_t i = 0; i < len; i++) {
		if (i > 0 && (len - i) % 3 == 0)
			t.s[w++] = ',';
		t.s[w++] = d[i];
	}
	t.s[w] = 0;
	return t;
}

int64_t ui_round_dur(int64_t d, int64_t m)
{
	if (m <= 0)
		return d;
	int64_t r = d % m;
	if (d < 0) {
		r = -r;
		if ((uint64_t)r + (uint64_t)r < (uint64_t)m)
			return d + r;
		if (d >= INT64_MIN + (m - r)) /* d - m + r doesn't overflow */
			return d - m + r;
		return INT64_MIN;
	}
	if ((uint64_t)r + (uint64_t)r < (uint64_t)m)
		return d - r;
	if (d <= INT64_MAX - (m - r))
		return d + m - r;
	return INT64_MAX;
}

ui_text ui_clock(int64_t d)
{
	if (d < 0)
		d = 0;
	long long s = (long long)(ui_round_dur(d, NS_S) / NS_S);
	return textf("%lld:%02lld:%02lld", s / 3600, s / 60 % 60, s % 60);
}

ui_text ui_ago(int64_t d)
{
	if (d < 60 * NS_S)
		return textf("%llds", (long long)ui_f2i(ui_dur_seconds(d)));
	if (d < 3600 * NS_S)
		return textf("%lldm", (long long)ui_f2i(ui_dur_minutes(d)));
	return textf("%lldh", (long long)ui_f2i(ui_dur_hours(d)));
}

ui_text ui_span(int64_t d)
{
	long long s = (long long)ui_f2i(ui_dur_seconds(ui_round_dur(d, NS_S)));
	if (s < 60)
		return textf("%llds", s);
	if (s < 3600) {
		if (s % 60 == 0)
			return textf("%lldm", s / 60);
		return textf("%lldm%02llds", s / 60, s % 60);
	}
	return textf("%lldh%02lldm", s / 3600, s / 60 % 60);
}

ui_text ui_percent(double f)
{
	if (isnan(f) || f < 0)
		f = 0;
	if (f >= 1)
		return textf("100%%");
	return fmtf(0, 1, false, floor(f * 1000) / 10, "%");
}

ui_text ui_gain(double g) { return fmtf(0, 0, true, g * 100, "%"); }

ui_text ui_rate_col(double bps)
{
	static const char *const units[] = {"  B/s", " kB/s", " MB/s", " GB/s", " TB/s"};
	double v = bps;
	int i = 0;
	while (v >= 999.95 && i < (int)QC_LEN(units) - 1) {
		v /= 1000;
		i++;
	}
	if (bps > 0 && v < 0.1)
		v = 0.1;
	return fmtf(5, 1, false, v, units[i]);
}

ui_text ui_left_col(int64_t n)
{
	/* Go's int64 arithmetic wraps; C's would be undefined. */
	int64_t k = (int64_t)((uint64_t)n + 500) / 1000;
	if (n > 0 && k == 0)
		k = 1;
	char s[48];
	if (k >= 1000)
		snprintf(s, sizeof s, "%s MB", ui_count((int64_t)((uint64_t)n + 500000) / 1000000).s);
	else
		snprintf(s, sizeof s, "%s kB", ui_count(k).s);
	return textf("%*s", UI_LEFT_COL_W, s);
}

ui_text ui_size_col(int64_t n)
{
	static const char *const units[] = {"kB", "MB", "GB", "TB", "PB"};
	double v = (n > 0 ? (double)n : 0) / 1000;
	int i = 0;
	while (v >= 999.95 && i < (int)QC_LEN(units) - 1) { /* 999.95 would print as 1000.0 */
		v /= 1000;
		i++;
	}
	char u[8];
	snprintf(u, sizeof u, " %s", units[i]);
	return fmtf(5, 1, false, v, u);
}

/* Go's time's fmtFrac and fmtInt, writing backward from the end of buf[0..w). */
static size_t fmt_frac(char *buf, size_t w, uint64_t *v, int prec)
{
	bool print = false;
	for (int i = 0; i < prec; i++) {
		uint64_t digit = *v % 10;
		print = print || digit != 0;
		if (print)
			buf[--w] = (char)('0' + digit);
		*v /= 10;
	}
	if (print)
		buf[--w] = '.';
	return w;
}

static size_t fmt_int(char *buf, size_t w, uint64_t v)
{
	if (v == 0) {
		buf[--w] = '0';
	} else {
		while (v > 0) {
			buf[--w] = (char)('0' + v % 10);
			v /= 10;
		}
	}
	return w;
}

ui_text ui_duration(int64_t d)
{
	char buf[32];
	size_t w = sizeof buf;
	uint64_t u = (uint64_t)d;
	bool neg = d < 0;
	if (neg)
		u = -u;
	if (u < (uint64_t)NS_S) {
		/* Special case: if duration is smaller than a second, use smaller
		 * units, like 1.2ms. */
		int prec;
		buf[--w] = 's';
		w--;
		if (u == 0) {
			buf[w] = '0';
			return textf("%.*s", (int)(sizeof buf - w), buf + w);
		} else if (u < (uint64_t)NS_US) {
			prec = 0;
			buf[w] = 'n';
		} else if (u < (uint64_t)NS_MS) {
			prec = 3;
			w--; /* U+00B5 'µ' micro sign == 0xC2 0xB5 */
			buf[w] = (char)0xC2;
			buf[w + 1] = (char)0xB5;
		} else {
			prec = 6;
			buf[w] = 'm';
		}
		w = fmt_frac(buf, w, &u, prec);
		w = fmt_int(buf, w, u);
	} else {
		buf[--w] = 's';
		w = fmt_frac(buf, w, &u, 9);
		/* u is now integer seconds */
		w = fmt_int(buf, w, u % 60);
		u /= 60;
		/* u is now integer minutes */
		if (u > 0) {
			buf[--w] = 'm';
			w = fmt_int(buf, w, u % 60);
			u /= 60;
			/* u is now integer hours; stop at hours because days can be
			 * different lengths */
			if (u > 0) {
				buf[--w] = 'h';
				w = fmt_int(buf, w, u);
			}
		}
	}
	if (neg)
		buf[--w] = '-';
	return textf("%.*s", (int)(sizeof buf - w), buf + w);
}

char *ui_trunc_left(const char *s, int n)
{
	if (n <= 0)
		return xstrdup("");
	size_t len;
	int32_t *r = ui_runes(s, &len);
	char *out;
	if (len <= (size_t)n)
		out = xstrdup(s);
	else if (n <= 3)
		out = ui_runes_str(r + len - (size_t)n, (size_t)n);
	else {
		char *tail = ui_runes_str(r + len - (size_t)(n - 3), (size_t)(n - 3));
		out = xasprintf("...%s", tail);
		free(tail);
	}
	free(r);
	return out;
}

char *ui_trunc_right(const char *s, int n)
{
	if (n <= 0)
		return xstrdup("");
	size_t len;
	int32_t *r = ui_runes(s, &len);
	char *out;
	if (len <= (size_t)n)
		out = xstrdup(s);
	else if (n <= 3)
		out = ui_runes_str(r, (size_t)n);
	else {
		char *head = ui_runes_str(r, (size_t)(n - 3));
		out = xasprintf("%s...", head);
		free(head);
	}
	free(r);
	return out;
}

char *ui_clean(const char *s)
{
	sbuf b = {0};
	size_t n = strlen(s), size;
	char enc[4];
	sb_add(&b, "");
	for (size_t i = 0; i < n; i += size) {
		int32_t r = ui_utf8_decode(s + i, n - i, &size);
		if (r < 0x20 || r == 0x7f || (r >= 0x80 && r < 0xa0))
			sb_addc(&b, '?');
		else if (r == UI_RUNE_ERROR && size == 1)
			sb_addn(&b, enc, ui_utf8_encode(r, enc)); /* strings.Map writes U+FFFD */
		else
			sb_addn(&b, s + i, size);
	}
	return sb_take(&b);
}

/* squeeze fits a file name into w columns, keeping its start and its end
 * (the extension and some of what comes before it) around "...". */
static char *squeeze(const char *s, int w)
{
	size_t len;
	int32_t *r = ui_runes(s, &len);
	if (len <= (size_t)w) {
		free(r);
		return xstrdup(s);
	}
	if (w < 5) {
		free(r);
		return ui_trunc_left(s, w);
	}
	int tail = (w - 3) / 2;
	const char *dot = strrchr(s, '.');
	if (dot != NULL && dot > s) {
		int ext = (int)ui_rune_count(dot);
		if (ext > tail && ext <= w - 3 - 2)
			tail = ext;
	}
	int head = w - 3 - tail;
	char *a = ui_runes_str(r, (size_t)head);
	char *z = ui_runes_str(r + len - (size_t)tail, (size_t)tail);
	char *out = xasprintf("%s...%s", a, z);
	free(a);
	free(z);
	free(r);
	return out;
}

char *ui_fit_path(const char *p, int n)
{
	if (n <= 0)
		return xstrdup("");
	if (ui_rune_count(p) <= (size_t)n)
		return xstrdup(p);
	/* strings.Split(p, "/"): the name is the last part, dirs the rest */
	const char *slash = strrchr(p, '/');
	const char *name = slash ? slash + 1 : p;
	strvec dirs = {0};
	if (slash) {
		const char *a = p;
		for (;;) {
			const char *e = strchr(a, '/');
			if (e == NULL || e > slash) {
				break;
			}
			char *part = xstrndup(a, (size_t)(e - a));
			vec_push(&dirs, part);
			if (e == slash)
				break;
			a = e + 1;
		}
	}
	int min_name = QC_MIN((int)ui_rune_count(name), 20);
	char *out = NULL;
	for (long keep = (long)dirs.n; keep >= 0 && out == NULL; keep--) {
		sbuf prefix = {0};
		for (long i = 0; i < keep; i++) {
			if (i > 0)
				sb_addc(&prefix, '/');
			sb_add(&prefix, dirs.v[i]);
		}
		if ((size_t)keep < dirs.n) {
			if (keep > 0)
				sb_addc(&prefix, '/');
			sb_add(&prefix, "...");
		}
		if (prefix.n > 0)
			sb_addc(&prefix, '/');
		int room = n - (int)ui_rune_count(sb_str(&prefix));
		if (room >= min_name) {
			char *sq = squeeze(name, room);
			out = xasprintf("%s%s", sb_str(&prefix), sq);
			free(sq);
		}
		sb_free(&prefix);
	}
	strvec_free(&dirs);
	return out ? out : squeeze(name, n);
}

char *ui_strip_ansi(const char *s)
{
	sbuf b = {0};
	sb_add(&b, "");
	size_t n = strlen(s);
	for (size_t i = 0; i < n; i++) {
		if (s[i] == 0x1b) {
			while (i < n && !((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= 'A' && s[i] <= 'Z')))
				i++;
			continue;
		}
		sb_addc(&b, s[i]);
	}
	return sb_take(&b);
}
