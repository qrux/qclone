/* test_base.c: the shared base: paths against Go's filepath cases, the
 * channel, the wait group, the stop token, the map, the string builder. */
#include "t.h"

#include <sys/resource.h>

TEST(path_clean_matches_go)
{
	/* Go's path/filepath cleantests (Unix). */
	static const char *cases[][2] = {
	    {"abc", "abc"}, {"abc/def", "abc/def"}, {"a/b/c", "a/b/c"}, {".", "."}, {"..", ".."},
	    {"../..", "../.."}, {"../../abc", "../../abc"}, {"/abc", "/abc"}, {"/", "/"}, {"", "."},
	    {"abc/", "abc"}, {"abc/def/", "abc/def"}, {"a/b/c/", "a/b/c"}, {"./", "."}, {"../", ".."},
	    {"../../", "../.."}, {"/abc/", "/abc"}, {"abc//def//ghi", "abc/def/ghi"}, {"//abc", "/abc"},
	    {"///abc", "/abc"}, {"//abc//", "/abc"}, {"abc//", "abc"}, {"abc/./def", "abc/def"},
	    {"/./abc/def", "/abc/def"}, {"abc/.", "abc"}, {"abc/def/ghi/../jkl", "abc/def/jkl"},
	    {"abc/def/../ghi/../jkl", "abc/jkl"}, {"abc/def/..", "abc"}, {"abc/def/../..", "."},
	    {"/abc/def/../..", "/"}, {"abc/def/../../..", ".."}, {"/abc/def/../../..", "/"},
	    {"abc/def/../../../ghi/jkl/../../../mno", "../../mno"}, {"/../abc", "/abc"},
	    {"abc/./../def", "def"}, {"abc//./../def", "def"}, {"abc/../../././../def", "../../def"},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		char *c = path_clean(cases[i][0]);
		CHECK_STR(c, cases[i][1]);
		free(c);
	}
}

TEST(path_parts)
{
	char *s;
	CHECK_STR(s = path_base("/a/b/c"), "c");
	free(s);
	CHECK_STR(s = path_base("/a/b/c/"), "c");
	free(s);
	CHECK_STR(s = path_base("/"), "/");
	free(s);
	CHECK_STR(s = path_base(""), ".");
	free(s);
	CHECK_STR(s = path_dir("/a/b/c"), "/a/b");
	free(s);
	CHECK_STR(s = path_dir("c"), ".");
	free(s);
	CHECK_STR(s = path_dir("/c"), "/");
	free(s);
	CHECK_STR(s = path_join("/a/", "../b"), "/b");
	free(s);
	CHECK_STR(s = path_join("", "x"), "x");
	free(s);
	CHECK_STR(s = path_join("", ""), "");
	free(s);
}

TEST(sbuf_and_strvec)
{
	sbuf b = {0};
	CHECK_STR(sb_str(&b), "");
	for (int i = 0; i < 1000; i++)
		sb_printf(&b, "%d,", i);
	CHECK(b.n == strlen(b.s), "length kept");
	CHECK(str_has_prefix(b.s, "0,1,2,"), "prefix");
	CHECK(str_has_suffix(b.s, "999,"), "suffix");
	sb_free(&b);
	strvec v = {0};
	strvec_push(&v, "a");
	strvec_push(&v, "b c");
	char *j = strvec_join(&v, " ");
	CHECK_STR(j, "a b c");
	free(j);
	strvec_free(&v);
}

TEST(qerr_formats)
{
	qerr e;
	qerr_sys(&e, ENOENT, "open", "/x");
	CHECK_STR(e.msg, "open /x: no such file or directory");
	qerr_wrap(&e, "root %d", 2);
	CHECK_STR(e.msg, "root 2: open /x: no such file or directory");
	CHECK_INT(e.code, ENOENT);
}

static chan *ch;
static void *producer(void *arg)
{
	long n = (long)arg;
	for (long i = 1; i <= n; i++)
		chan_send(ch, (void *)i);
	return NULL;
}

TEST(chan_many_producers)
{
	ch = chan_new(4);
	pthread_t t[4];
	for (int i = 0; i < 4; i++)
		t[i] = thread_start(producer, (void *)1000L);
	long sum = 0;
	for (int i = 0; i < 4000; i++) {
		void *v;
		REQUIRE(chan_recv(ch, &v), "recv");
		sum += (long)v;
	}
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	CHECK_INT(sum, 4 * 500500L);
	void *v;
	CHECK_INT(chan_recv_ns(ch, &v, 10 * NS_MS), 0);
	chan_send(ch, (void *)7L);
	chan_close(ch);
	CHECK(!chan_send(ch, (void *)8L), "send after close");
	CHECK(chan_recv(ch, &v) && (long)v == 7, "drains after close");
	CHECK(!chan_recv(ch, &v), "closed and empty");
	CHECK_INT(chan_recv_ns(ch, &v, NS_MS), -1);
	chan_free(ch);
}

static stoptok tok;
static void *canceller(void *arg)
{
	sleep_ns(20 * NS_MS);
	stop_cancel(&tok);
	return arg;
}

TEST(stop_token_wakes_sleeper)
{
	stop_init(&tok);
	pthread_t t = thread_start(canceller, NULL);
	int64_t s = mono_ns();
	CHECK(stop_sleep(&tok, 10 * NS_S), "cancelled");
	CHECK(mono_ns() - s < 5 * NS_S, "woke early");
	pthread_join(t, NULL);
	CHECK(stop_done(&tok), "done");
	stop_destroy(&tok);
}

static waitgroup wg;
static atomic_int counter;
static void *worker(void *arg)
{
	atomic_fetch_add(&counter, 1);
	wg_done(&wg);
	return arg;
}

TEST(waitgroup_waits)
{
	wg_init(&wg);
	pthread_t t[8];
	wg_add(&wg, 8);
	for (int i = 0; i < 8; i++)
		t[i] = thread_start(worker, NULL);
	wg_wait(&wg);
	CHECK_INT(atomic_load(&counter), 8);
	for (int i = 0; i < 8; i++)
		pthread_join(t[i], NULL);
	wg_destroy(&wg);
}

TEST(u64map_insert_delete)
{
	u64map m;
	u64map_init(&m);
	for (uint64_t i = 0; i < 10000; i++)
		u64map_put(&m, i * 7919, (void *)(uintptr_t)(i + 1));
	CHECK_INT(m.n, 10000);
	for (uint64_t i = 0; i < 10000; i += 2)
		CHECK(u64map_del(&m, i * 7919), "del %llu", (unsigned long long)i);
	CHECK_INT(m.n, 5000);
	bool f;
	for (uint64_t i = 0; i < 10000; i++) {
		void *v = u64map_get(&m, i * 7919, &f);
		CHECK(f == (i % 2 == 1), "found %llu", (unsigned long long)i);
		if (f)
			CHECK((uintptr_t)v == i + 1, "value");
	}
	u64map_free(&m);
}

TEST(time_formats)
{
	char a[40], b[20];
	fmt_rfc3339(a, 0);
	CHECK(strlen(a) >= 20, "rfc3339 %s", a);
	fmt_stamp(b, wall_ns());
	CHECK_INT(strlen(b), 15);
}

/* Puts and deletes forever in a small map: deleted slots must not fill it
 * (a lookup of a missing key would never stop). */
TEST(u64map_churn)
{
	u64map m;
	u64map_init(&m);
	for (uint64_t i = 0; i < 200000; i++) {
		u64map_put(&m, i, (void *)1);
		if (i >= 8)
			CHECK(u64map_del(&m, i - 8), "del");
		bool f;
		u64map_get(&m, i + 1000000, &f);
		CHECK(!f, "found a missing key");
	}
	CHECK_INT(m.n, 8);
	CHECK(m.cap <= 64, "the map grew to %zu for 8 entries", m.cap);
	u64map_free(&m);
}

/* fd_limit_raise lifts a soft open-files limit of 256 (macOS's default for a
 * program started from a shell) as far as the hard limit allows. */
TEST(fd_limit_raises)
{
	struct rlimit lim;
	REQUIRE(getrlimit(RLIMIT_NOFILE, &lim) == 0, "getrlimit");
	if (lim.rlim_max != RLIM_INFINITY && lim.rlim_max <= 256)
		t_skip("the hard limit is %llu", (unsigned long long)lim.rlim_max);
	lim.rlim_cur = 256;
	REQUIRE(setrlimit(RLIMIT_NOFILE, &lim) == 0, "setrlimit 256");
	CHECK(fd_limit() == 256, "fd_limit says %d", fd_limit());
	int n = fd_limit_raise();
	CHECK(n > 256 && n == fd_limit(), "raised to %d; fd_limit says %d", n, fd_limit());
}
