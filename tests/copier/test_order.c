/* test_order.c: Go's order_test.go. */
#include "helpers.h"

typedef struct {
	pthread_mutex_t mu;
	strvec got;
} seen_log;

static int record_show(void *ctx, const char *show, int64_t off, int64_t n, qerr *err)
{
	(void)off, (void)n, (void)err;
	seen_log *l = ctx;
	pthread_mutex_lock(&l->mu);
	strvec_push(&l->got, show);
	pthread_mutex_unlock(&l->mu);
	return 0;
}

static char *seen(const char *src, const char *base, plan_order order)
{
	seen_log l = {PTHREAD_MUTEX_INITIALIZER, {0}};
	char name[32];
	snprintf(name, sizeof name, "d-%s", plan_order_string(order));
	RUN_WITH(in_order(jn(base, "e.txt"), 1, order), record_show, &l, slash(src), jn(base, name));
	char *s = joined(&l.got, " ");
	strvec_free(&l.got);
	return s;
}

static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int cmp_hash(const void *a, const void *b)
{
	uint64_t x = hash_str(*(char *const *)a), y = hash_str(*(char *const *)b);
	return x < y ? -1 : x > y;
}

TEST(orders)
{
	const char *base = t_tmpdir();
	char *src = jn(base, "s");
	spec specs[40];
	char names[40][32];
	strvec all = {0};
	for (int i = 0; i < 40; i++) {
		snprintf(names[i], sizeof names[i], "d%d/f%02d.txt", i % 4, i);
		specs[i] = (spec){names[i], 100, 0};
		strvec_push(&all, names[i]);
	}
	make_tree(src, specs, 40);
	qsort(all.v, all.n, sizeof all.v[0], cmp_str);
	char *dfs = joined(&all, " ");
	char *got = seen(src, base, PLAN_ORDER_DFS);
	CHECK(strcmp(got, dfs) == 0, "dfs order:\n got %s\nwant %s", got, dfs);
	qsort(all.v, all.n, sizeof all.v[0], cmp_hash);
	char *by_hash = joined(&all, " ");
	got = seen(src, base, PLAN_ORDER_HASH);
	CHECK(strcmp(got, by_hash) == 0, "hash order:\n got %s\nwant %s", got, by_hash);
	got = seen(src, base, PLAN_ORDER_DIRENT);
	int words = got[0] ? 1 : 0;
	for (const char *p = got; *p; p++)
		words += *p == ' ';
	CHECK(words == 40, "dirent order copied %d files, want 40", words);
}
