/* survey.c: see survey.h. */
#include "survey/survey.h"

#include "extent/extent.h"

static void per_file_buckets(survey_bucket *b)
{
	const survey_bucket v[SURVEY_BUCKETS] = {{"1", 1, 0},       {"2", 2, 0},         {"3-4", 4, 0},
	                                         {"5-8", 8, 0},     {"9-16", 16, 0},     {"17-64", 64, 0},
	                                         {"65-1k", 1024, 0}, {"over 1k", INT64_MAX, 0}};
	memcpy(b, v, sizeof v);
}

static void gap_buckets(survey_bucket *b)
{
	const survey_bucket v[SURVEY_BUCKETS] = {
	    {"none (touching)", 0, 0},          {"under 64 KiB", (64LL << 10) - 1, 0}, {"64 KiB-1 MiB", (1LL << 20) - 1, 0},
	    {"1-2 MiB", (2LL << 20) - 1, 0},    {"2-16 MiB", (16LL << 20) - 1, 0},     {"16-256 MiB", (256LL << 20) - 1, 0},
	    {"256 MiB-4 GiB", (4LL << 30) - 1, 0}, {"4 GiB and up", INT64_MAX, 0}};
	memcpy(b, v, sizeof v);
}

static void count(survey_bucket *bs, int64_t v)
{
	for (int i = 0; i < SURVEY_BUCKETS; i++) {
		if (v <= bs[i].max) {
			bs[i].count++;
			return;
		}
	}
}

typedef struct {
	survey_report *r;
	extent_vec in_s; /* every extent, files in S order, each file's in file order */
	survey_progress progress;
	void *arg;
} walk_state;

static bool visit(void *arg, const plan_entry *en)
{
	walk_state *w = arg;
	survey_report *r = w->r;
	if (en->err != NULL) {
		r->errors++;
		return false;
	}
	mode_t m = en->info->st_mode;
	if (S_ISDIR(m)) {
		r->dirs++;
	} else if (S_ISREG(m)) {
		r->files++;
		int64_t size = (int64_t)en->info->st_size;
		r->bytes += size;
		if (size == 0) {
			r->empty++;
		} else {
			extent_vec es = {0};
			qerr err = {0};
			if (extent_path(en->src, size, &es, &err) != 0) {
				if (extent_is_nomap(&err))
					r->unmapped++;
				else
					r->errors++;
			} else if (es.n == 0) {
				r->unmapped++;
			} else {
				count(r->per_file, (int64_t)es.n);
				for (size_t i = 0; i < es.n; i++)
					vec_push(&w->in_s, es.v[i]);
			}
			vec_free(&es);
		}
	}
	if (w->progress != NULL && S_ISREG(m))
		w->progress(w->arg, r->files, r->bytes);
	return S_ISDIR(m) || !S_ISLNK(m);
}

/* by_physical orders extents by where they start on the disk. Go's
 * sort.Slice leaves the order of extents that start at the same place to
 * its algorithm; here the shorter goes first. */
static int by_physical(const void *a, const void *b)
{
	const extent *x = a, *y = b;
	if (x->physical != y->physical)
		return x->physical < y->physical ? -1 : 1;
	if (x->length != y->length)
		return x->length < y->length ? -1 : 1;
	return 0;
}

survey_report *survey_run(stoptok *stop, const char *root, plan_layout layout, survey_progress progress, void *arg,
                          qerr *err)
{
	survey_report *r = xcalloc(1, sizeof *r);
	r->layout = layout;
	per_file_buckets(r->per_file);
	gap_buckets(r->gaps);
	plan *p = plan_new(root);
	plan_add_root(p, root, root, root, true, PLAN_DIR, "");
	int64_t t0 = mono_ns();
	walk_state w = {.r = r, .progress = progress, .arg = arg};
	int rc = plan_walk(stop, p, plan_layout_sort(layout), visit, &w, err);
	plan_free(p);
	if (rc != 0) {
		vec_free(&w.in_s);
		free(r);
		return NULL;
	}
	r->walk = mono_ns() - t0;
	extent *in_s = w.in_s.v;
	size_t n = w.in_s.n;
	r->extents = (int64_t)n;
	for (size_t i = 1; i < n; i++) {
		int64_t jump = in_s[i].physical - extent_end(in_s[i - 1]);
		if (jump == 0)
			continue;
		r->s_seeks++;
		if (jump < 0) {
			r->s_backward++;
			jump = -jump;
		}
		if (jump > SURVEY_LONG_SEEK)
			r->s_long++;
		r->s_distance += jump;
	}
	extent *disk = xmalloc((n + 1) * sizeof *disk);
	if (n)
		memcpy(disk, in_s, n * sizeof *disk);
	qsort(disk, n, sizeof *disk, by_physical);
	for (size_t i = 1; i < n; i++) {
		int64_t gap = disk[i].physical - extent_end(disk[i - 1]);
		if (gap < 0) /* overlap: shared blocks (clones) */
			gap = 0;
		count(r->gaps, gap);
		if (gap > 0) {
			r->disk_seeks++;
			r->disk_distance += gap;
		}
		if (gap > SURVEY_LONG_SEEK)
			r->disk_long++;
	}
	free(disk);
	vec_free(&w.in_s);
	return r;
}

void survey_report_free(survey_report *r) { free(r); }

/* --- the report's text --------------------------------------------------------
 * Go's time.Duration.String and Round, which base doesn't have (ui has its
 * own: ui_duration). */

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

/* duration writes d as Go's Duration.String into out. */
static const char *duration(int64_t d, char out[40])
{
	char buf[32];
	size_t w = sizeof buf;
	uint64_t u = (uint64_t)d;
	bool neg = d < 0;
	if (neg)
		u = -u;
	if (u < (uint64_t)NS_S) {
		int prec;
		buf[--w] = 's';
		w--;
		if (u == 0) {
			buf[w] = '0';
			snprintf(out, 40, "%.*s", (int)(sizeof buf - w), buf + w);
			return out;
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
		w = fmt_int(buf, w, u % 60);
		u /= 60;
		if (u > 0) {
			buf[--w] = 'm';
			w = fmt_int(buf, w, u % 60);
			u /= 60;
			if (u > 0) {
				buf[--w] = 'h';
				w = fmt_int(buf, w, u);
			}
		}
	}
	if (neg)
		buf[--w] = '-';
	snprintf(out, 40, "%.*s", (int)(sizeof buf - w), buf + w);
	return out;
}

/* round_dur is Go's Duration.Round. */
static int64_t round_dur(int64_t d, int64_t m)
{
	if (m <= 0)
		return d;
	int64_t r = d % m;
	if (d < 0) {
		r = -r;
		if ((uint64_t)r + (uint64_t)r < (uint64_t)m)
			return d + r;
		if (d >= INT64_MIN + (m - r))
			return d - m + r;
		return INT64_MIN;
	}
	if ((uint64_t)r + (uint64_t)r < (uint64_t)m)
		return d - r;
	if (d <= INT64_MAX - (m - r))
		return d + m - r;
	return INT64_MAX;
}

/* f2i is Go's float64 to int64 conversion as arm64 does it (saturating, NaN
 * as 0). */
static int64_t f2i(double v)
{
	if (v != v)
		return 0;
	if (v >= 9223372036854775807.0)
		return INT64_MAX;
	if (v <= -9223372036854775808.0)
		return INT64_MIN;
	return (int64_t)v;
}

static const char *pct(int64_t n, int64_t of, char out[32])
{
	if (of == 0)
		snprintf(out, 32, "-");
	else
		snprintf(out, 32, "%.1f%%", 100 * (double)n / (double)of);
	return out;
}

static const char *gb(int64_t b, char out[64])
{
	snprintf(out, 64, "%.1f GB", (double)b / 1e9);
	return out;
}

/* est is an estimate, with its assumptions in the line: 12 ms a long jump,
 * 150 MB/s streaming. Go's Duration arithmetic wraps; so does this. */
static int64_t est(const survey_report *r, int64_t long_jumps)
{
	uint64_t stream = (uint64_t)f2i((double)r->bytes / 150e6 * (double)NS_S);
	uint64_t jumps = (uint64_t)long_jumps * 12u * (uint64_t)NS_MS;
	return (int64_t)(stream + jumps);
}

strvec survey_report_lines(const survey_report *r)
{
	strvec out = {0};
	char a[64], b[64], c[64], d[40], e[40];
	int64_t mapped = r->files - r->empty - r->unmapped;
	vec_push(&out, xasprintf("survey: %lld files (%s) in %lld folders, walked and mapped in %s; S is the %s layout",
	                         (long long)r->files, gb(r->bytes, a), (long long)r->dirs,
	                         duration(round_dur(r->walk, NS_MS), d), plan_layout_string(r->layout)));
	vec_push(&out, xasprintf("survey: %lld mapped, %lld empty, %lld the file system wouldn't map, %lld unreadable",
	                         (long long)mapped, (long long)r->empty, (long long)r->unmapped, (long long)r->errors));
	strvec_push(&out, "survey: extents per file");
	for (int i = 0; i < SURVEY_BUCKETS; i++) {
		const survey_bucket *k = &r->per_file[i];
		vec_push(&out, xasprintf("  %-8s %10lld  %6s", k->label, (long long)k->count, pct(k->count, mapped, a)));
	}
	if (mapped > 0)
		vec_push(&out, xasprintf("  average %.2f extents a file", (double)r->extents / (double)mapped));
	strvec_push(&out, "survey: gaps between neighboring extents, in disk order");
	for (int i = 0; i < SURVEY_BUCKETS; i++) {
		const survey_bucket *k = &r->gaps[i];
		vec_push(&out, xasprintf("  %-16s %10lld  %6s", k->label, (long long)k->count,
		                         pct(k->count, r->extents - 1 > 0 ? r->extents - 1 : 0, a)));
	}
	strvec_push(&out, "survey: reading every file in S order, against one sweep in disk order");
	vec_push(&out, xasprintf("  S order:    %10lld jumps (%lld backward, %lld over 2 MiB), the head travels %s",
	                         (long long)r->s_seeks, (long long)r->s_backward, (long long)r->s_long, gb(r->s_distance, b)));
	vec_push(&out, xasprintf("  disk order: %10lld jumps (%lld over 2 MiB), the head travels %s", (long long)r->disk_seeks,
	                         (long long)r->disk_long, gb(r->disk_distance, c)));
	if (r->disk_distance > 0)
		vec_push(&out, xasprintf("  S order moves the head %.1f times as far",
		                         (double)r->s_distance / (double)r->disk_distance));
	vec_push(&out, xasprintf("  estimate at 150 MB/s and 12 ms per jump over 2 MiB: S order %s, disk order %s",
	                         duration(round_dur(est(r, r->s_long), NS_S), d),
	                         duration(round_dur(est(r, r->disk_long), NS_S), e)));
	return out;
}
