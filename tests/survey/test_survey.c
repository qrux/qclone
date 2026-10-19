/* test_survey.c: Go's survey_test.go, and new checks of the report's text
 * (byte for byte what the Go version printed for the same numbers), the
 * progress callback and stopping. */
#include "t.h"

#include "survey/survey.h"

static void write_sized(const char *root, const char *name, size_t n)
{
	char *p = path_join(root, name);
	char *data = xcalloc(n + 1, 1);
	t_write_file(p, data, n);
	free(data);
	free(p);
}

TEST(survey)
{
	const char *root = t_tmpdir();
	const char *names[] = {"a/zqalpha", "a/zqbeta", "b/zqgamma", "zqempty"};
	for (size_t i = 0; i < QC_LEN(names); i++)
		write_sized(root, names[i], i * 100000);
	qerr err = {0};
	survey_report *r = survey_run(NULL, root, PLAN_LAYOUT_FINDER, NULL, NULL, &err);
	REQUIRE(r != NULL, "%s", err.msg);
	REQUIRE(r->files == 4 && r->empty == 1 && r->dirs == 3 && r->bytes == 600000,
	        "files %lld empty %lld dirs %lld bytes %lld", (long long)r->files, (long long)r->empty, (long long)r->dirs,
	        (long long)r->bytes);
	int64_t mapped = 0;
	for (int i = 0; i < SURVEY_BUCKETS; i++)
		mapped += r->per_file[i].count;
	REQUIRE(mapped + r->unmapped + r->empty == r->files, "buckets %lld + unmapped %lld + empty %lld != %lld files",
	        (long long)mapped, (long long)r->unmapped, (long long)r->empty, (long long)r->files);
	strvec lines = survey_report_lines(r);
	char *text = strvec_join(&lines, "\n");
	const char *never[] = {"zqalpha", "zqbeta", "zqgamma", "zqempty", root};
	for (size_t i = 0; i < QC_LEN(never); i++)
		REQUIRE(strstr(text, never[i]) == NULL, "the report names \"%s\":\n%s", never[i], text);
	REQUIRE(strstr(text, "extents per file") != NULL, "report:\n%s", text);
	free(text);
	strvec_free(&lines);
	survey_report_free(r);
}

typedef struct {
	int calls;
	int64_t files, bytes;
} progress_seen;

static void progress(void *arg, int64_t files, int64_t bytes)
{
	progress_seen *p = arg;
	p->calls++;
	p->files = files;
	p->bytes = bytes;
}

/* survey_progress: called once per file, with the running totals. */
TEST(survey_progress)
{
	const char *root = t_tmpdir();
	write_sized(root, "x/one", 1000);
	write_sized(root, "x/two", 0);
	write_sized(root, "three", 5000);
	progress_seen seen = {0};
	qerr err = {0};
	survey_report *r = survey_run(NULL, root, PLAN_LAYOUT_UNIX, progress, &seen, &err);
	REQUIRE(r != NULL, "%s", err.msg);
	CHECK(seen.calls == 3 && seen.files == 3 && seen.bytes == 6000, "progress called %d times, last %lld files %lld bytes",
	      seen.calls, (long long)seen.files, (long long)seen.bytes);
	survey_report_free(r);
}

/* survey_stops: a cancelled walk ends the survey with Go's context error. */
TEST(survey_stops)
{
	const char *root = t_tmpdir();
	write_sized(root, "f", 10);
	stoptok stop;
	stop_init(&stop);
	stop_cancel(&stop);
	qerr err = {0};
	survey_report *r = survey_run(&stop, root, PLAN_LAYOUT_FINDER, NULL, NULL, &err);
	CHECK(r == NULL, "a cancelled survey returned a report");
	CHECK(strstr(err.msg, "context canceled") != NULL, "error \"%s\"", err.msg);
	survey_report_free(r);
	stop_destroy(&stop);
}

/* fresh is a report with Go's empty buckets: the survey of an empty
 * folder. */
static survey_report *fresh(void)
{
	qerr err = {0};
	survey_report *r = survey_run(NULL, t_tmpdir(), PLAN_LAYOUT_FINDER, NULL, NULL, &err);
	REQUIRE(r != NULL, "%s", err.msg);
	return r;
}

static void check_lines(const survey_report *r, const char *const *want, size_t n)
{
	strvec got = survey_report_lines(r);
	CHECK(got.n == n, "%zu lines, want %zu", got.n, n);
	for (size_t i = 0; i < got.n && i < n; i++)
		CHECK_STR(got.v[i], want[i]);
	strvec_free(&got);
}

/* survey_lines_as_go_printed: the report's text for the same numbers, as the
 * Go version printed it. */
TEST(survey_lines_as_go_printed)
{
	survey_report *r = fresh();
	r->layout = PLAN_LAYOUT_FINDER;
	r->walk = 1234567891;
	r->files = 12345;
	r->bytes = 987654321000LL;
	r->empty = 45;
	r->unmapped = 3;
	r->errors = 2;
	r->dirs = 678;
	r->s_seeks = 4000;
	r->s_backward = 1500;
	r->s_long = 900;
	r->s_distance = 55500000000LL;
	r->disk_seeks = 2500;
	r->disk_long = 300;
	r->disk_distance = 7250000000LL;
	r->extents = 16000;
	for (int i = 0; i < SURVEY_BUCKETS; i++) {
		r->per_file[i].count = i * i * 37;
		r->gaps[i].count = 1000 - i * 90;
	}
	const char *want[] = {
	    "survey: 12345 files (987.7 GB) in 678 folders, walked and mapped in 1.235s; S is the finder layout",
	    "survey: 12297 mapped, 45 empty, 3 the file system wouldn't map, 2 unreadable",
	    "survey: extents per file",
	    "  1                 0    0.0%",
	    "  2                37    0.3%",
	    "  3-4             148    1.2%",
	    "  5-8             333    2.7%",
	    "  9-16            592    4.8%",
	    "  17-64           925    7.5%",
	    "  65-1k          1332   10.8%",
	    "  over 1k        1813   14.7%",
	    "  average 1.30 extents a file",
	    "survey: gaps between neighboring extents, in disk order",
	    "  none (touching)        1000    6.3%",
	    "  under 64 KiB            910    5.7%",
	    "  64 KiB-1 MiB            820    5.1%",
	    "  1-2 MiB                 730    4.6%",
	    "  2-16 MiB                640    4.0%",
	    "  16-256 MiB              550    3.4%",
	    "  256 MiB-4 GiB           460    2.9%",
	    "  4 GiB and up            370    2.3%",
	    "survey: reading every file in S order, against one sweep in disk order",
	    "  S order:          4000 jumps (1500 backward, 900 over 2 MiB), the head travels 55.5 GB",
	    "  disk order:       2500 jumps (300 over 2 MiB), the head travels 7.2 GB",
	    "  S order moves the head 7.7 times as far",
	    "  estimate at 150 MB/s and 12 ms per jump over 2 MiB: S order 1h49m55s, disk order 1h49m48s",
	};
	check_lines(r, want, QC_LEN(want));

	survey_report z = *r;
	z.layout = PLAN_LAYOUT_UNIX;
	z.walk = 499 * NS_US;
	z.files = z.bytes = z.empty = z.unmapped = z.errors = z.dirs = 0;
	z.s_seeks = z.s_backward = z.s_long = z.s_distance = z.disk_seeks = z.disk_long = z.disk_distance = z.extents = 0;
	for (int i = 0; i < SURVEY_BUCKETS; i++)
		z.per_file[i].count = z.gaps[i].count = 0;
	const char *zwant[] = {
	    "survey: 0 files (0.0 GB) in 0 folders, walked and mapped in 0s; S is the unix layout",
	    "survey: 0 mapped, 0 empty, 0 the file system wouldn't map, 0 unreadable",
	    "survey: extents per file",
	    "  1                 0       -",
	    "  2                 0       -",
	    "  3-4               0       -",
	    "  5-8               0       -",
	    "  9-16              0       -",
	    "  17-64             0       -",
	    "  65-1k             0       -",
	    "  over 1k           0       -",
	    "survey: gaps between neighboring extents, in disk order",
	    "  none (touching)           0       -",
	    "  under 64 KiB              0       -",
	    "  64 KiB-1 MiB              0       -",
	    "  1-2 MiB                   0       -",
	    "  2-16 MiB                  0       -",
	    "  16-256 MiB                0       -",
	    "  256 MiB-4 GiB             0       -",
	    "  4 GiB and up              0       -",
	    "survey: reading every file in S order, against one sweep in disk order",
	    "  S order:             0 jumps (0 backward, 0 over 2 MiB), the head travels 0.0 GB",
	    "  disk order:          0 jumps (0 over 2 MiB), the head travels 0.0 GB",
	    "  estimate at 150 MB/s and 12 ms per jump over 2 MiB: S order 0s, disk order 0s",
	};
	check_lines(&z, zwant, QC_LEN(zwant));
	survey_report_free(r);
}
