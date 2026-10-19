/* test_hdd.c: the simulated spinning disk (C additions: the Go package has
 * no tests of its own for it; copy mode's and the scan's tests drive it).
 * Where files sit and what a head move costs, against the Go version's
 * numbers; the real time a read takes; weak stretches; one actuator serving
 * the nearest queued read first; the drive interface. */
#include "t.h"

#include "sim/internal.h"

#include <fcntl.h>
#include <unistd.h>

static double ms(int64_t d) { return (double)d / (double)NS_MS; }

/* fastSpinning, as copy mode's and the scan's tests make it: 8 GiB at
 * 1/100th of real time. */
static sim_hdd_profile fast_spinning(void)
{
	sim_hdd_profile p = sim_spinning();
	p.size = 8LL << 30;
	p.scale = 0.01;
	return p;
}

/* A file of n bytes, each its offset's low byte; open for reading. */
static int data_file(size_t n)
{
	char *path = path_join(t_tmpdir(), "data.bin");
	unsigned char *b = xmalloc(n);
	for (size_t i = 0; i < n; i++)
		b[i] = (unsigned char)i;
	t_write_file(path, b, n);
	free(b);
	int fd = open(path, O_RDONLY);
	REQUIRE(fd >= 0, "open: %s", strerror(errno));
	free(path);
	return fd;
}

/* Where files sit, what a head move costs and WeakSpinning's stretches are
 * the Go version's (printed by the Go code itself). */
TEST(placement_and_cost_match_go)
{
	sim_hdd *d = sim_hdd_new(sim_spinning());
	struct {
		const char *key;
		int64_t p1, len1, p2; /* p2 0: one piece */
	} want[] = {
	    {"a", 3636279418880, 150000, 0},
	    {"d1/f05.bin", 3103602610176, 150000, 0},
	    {"d2/f10.bin", 756328042496, 150000, 0},
	    {"big/one.bin", 272194277376, 73728, 3071593525248},
	    {"x/y/z.dat", 2239945097216, 150000, 0},
	    {"f000.bin", 2940404105216, 73728, 2540203905024},
	    {"f001.bin", 1711852396544, 73728, 2112052596736},
	    {"f002.bin", 1438156652544, 150000, 0},
	    {"f003.bin", 3783625940992, 150000, 0},
	    {"f004.bin", 3637088751616, 150000, 0},
	    {"f005.bin", 1040545492992, 73728, 1440745693184},
	    {"f006.bin", 3658270998528, 73728, 858871750656},
	    {"f007.bin", 2471628300288, 150000, 0},
	};
	extent_vec es = {0};
	for (size_t i = 0; i < QC_LEN(want); i++) {
		sim_hdd_extents(d, want[i].key, 150000, &es);
		size_t n = want[i].p2 ? 2 : 1;
		REQUIRE(es.n == n, "%s: %zu extents, want %zu", want[i].key, es.n, n);
		CHECK(es.v[0].logical == 0 && es.v[0].physical == want[i].p1 && es.v[0].length == want[i].len1,
		      "%s: first extent {%lld %lld %lld}", want[i].key, (long long)es.v[0].logical,
		      (long long)es.v[0].physical, (long long)es.v[0].length);
		if (n == 2)
			CHECK(es.v[1].logical == want[i].len1 && es.v[1].physical == want[i].p2 &&
			          es.v[1].length == 150000 - want[i].len1,
			      "%s: second extent {%lld %lld %lld}", want[i].key, (long long)es.v[1].logical,
			      (long long)es.v[1].physical, (long long)es.v[1].length);
	}
	sim_hdd_extents(d, "a", 0, &es);
	CHECK_INT(es.n, 0);
	sim_hdd_extents(d, "a", 4096, &es); /* too small to be in two pieces */
	CHECK_INT(es.n, 1);
	vec_free(&es);

	/* From the head at 0: read through 1 MiB, seek out to 1 GiB, seek back. */
	CHECK_INT(sim_hdd_cost(d, 1 << 20, 65536), 7427412);
	CHECK_INT(sim_hdd_cost(d, 1 << 30, 65536), 5832662);
	CHECK_INT(sim_hdd_cost(d, 4096, 4096), 5423188);
	int64_t seeks, travel;
	sim_hdd_seeks(d, &seeks, &travel);
	CHECK_INT(seeks, 2);
	CHECK_INT(travel, ((1LL << 30) - ((1 << 20) + 65536)) + ((1LL << 30) + 65536 - 4096));
	sim_hdd_free(d);

	sim_hdd_profile w = sim_weak_spinning();
	CHECK_INT(w.size, 2LL << 30);
	CHECK_INT(w.nweak, 24);
	CHECK(w.weak[0].at == 1048576 && w.weak[0].len == 65536 && w.weak[0].stall == 1500 * NS_MS &&
	      w.weak[0].fails == -1);
	CHECK(w.weak[23].at == 2059051008 && w.weak[23].len == 65536 && w.weak[23].fails == 1);
	CHECK_INT(w.weak[6].fails, -1);
	CHECK_INT(w.weak[7].fails, 1);
}

/* A read takes its modeled time, really, at full speed: the seek from the
 * head at 0 to the file, half a turn, and the transfer; a second read that
 * starts where the head stopped costs only its transfer. The counters count
 * both. */
TEST(hdd_read_takes_the_models_time)
{
	int fd = data_file(256 << 10);
	sim_hdd_profile p = sim_spinning();
	p.size = 8LL << 30;
	sim_hdd *probe = sim_hdd_new(p);
	sim_hdd *d = sim_hdd_new(p);
	extent_vec es = {0};
	sim_hdd_extents(d, "f002.bin", 256 << 10, &es);
	REQUIRE(es.n == 1, "f002.bin is in %zu pieces", es.n);
	int64_t want1 = sim_hdd_cost(probe, es.v[0].physical, 64 << 10);
	int64_t want2 = sim_hdd_cost(probe, es.v[0].physical + (64 << 10), 64 << 10);

	unsigned char buf[64 << 10];
	int64_t t0 = mono_ns();
	ssize_t got = sim_hdd_read_at(d, "f002.bin", 256 << 10, fd, buf, sizeof buf, 0, NULL);
	int64_t took1 = mono_ns() - t0;
	t0 = mono_ns();
	ssize_t got2 = sim_hdd_read_at(d, "f002.bin", 256 << 10, fd, buf, sizeof buf, 64 << 10, NULL);
	int64_t took2 = mono_ns() - t0;
	CHECK_INT(got, sizeof buf);
	CHECK_INT(got2, sizeof buf);
	CHECK(buf[0] == 0 && buf[1] == 1, "the bytes aren't the file's");
	t_logf("seek and read %.2f ms (model %.2f); the next %.2f ms (model %.2f)", ms(took1), ms(want1), ms(took2),
	       ms(want2));
	CHECK(took1 >= want1 && took1 < want1 + 100 * NS_MS, "the first read took %.2f ms, model %.2f", ms(took1),
	      ms(want1));
	CHECK(took2 >= want2 && took2 < want2 + 100 * NS_MS, "the second read took %.2f ms, model %.2f",
	      ms(took2), ms(want2));
	int64_t seeks, travel;
	sim_hdd_seeks(d, &seeks, &travel);
	CHECK_INT(seeks, 1);
	CHECK_INT(travel, es.v[0].physical);
	devstat_stats s;
	CHECK_INT(sim_hdd_stats(d, &s, NULL), 0);
	CHECK_INT(s.read_ops, 2);
	CHECK_INT(s.read_bytes, 2 * sizeof buf);
	CHECK(s.read_time >= want1 + want2 && s.read_time <= took1 + took2, "read time %.2f ms", ms(s.read_time));
	vec_free(&es);
	sim_hdd_free(probe);
	sim_hdd_free(d);
	close(fd);
}

/* A weak stretch stalls each read touching it: one with fails 1 fails once,
 * then reads; one with fails -1 never reads. Reads beside them don't stall. */
TEST(hdd_weak_stretch_stalls_then_fails_or_reads)
{
	int fd = data_file(256 << 10);
	sim_hdd_profile p = fast_spinning();
	sim_hdd *probe = sim_hdd_new(p);
	extent_vec a = {0}, b = {0};
	sim_hdd_extents(probe, "f002.bin", 256 << 10, &a);
	sim_hdd_extents(probe, "f003.bin", 256 << 10, &b);
	/* 20 s of retries: 200 ms at this scale, as copy mode's tests have it. */
	sim_hdd_profile_add_weak(&p, (sim_weak){.at = a.v[0].physical + 8192, .len = 8192, .stall = 20 * NS_S, .fails = 1});
	sim_hdd_profile_add_weak(&p, (sim_weak){.at = b.v[0].physical, .len = 8192, .stall = 20 * NS_S, .fails = -1});
	sim_hdd *d = sim_hdd_new(p);
	unsigned char buf[16 << 10];
	qerr err = {0};

	int64_t t0 = mono_ns();
	ssize_t got = sim_hdd_read_at(d, "f002.bin", 256 << 10, fd, buf, sizeof buf, 0, &err);
	int64_t took = mono_ns() - t0;
	CHECK_INT(got, -1);
	CHECK_INT(err.code, EIO);
	CHECK_STR(err.msg, "input/output error");
	CHECK(took >= 200 * NS_MS && took < 400 * NS_MS, "the stalled read took %.1f ms", ms(took));

	t0 = mono_ns();
	got = sim_hdd_read_at(d, "f002.bin", 256 << 10, fd, buf, sizeof buf, 0, &err);
	took = mono_ns() - t0;
	CHECK_INT(got, sizeof buf);
	CHECK(took >= 200 * NS_MS && took < 400 * NS_MS, "the retry took %.1f ms", ms(took));

	t0 = mono_ns();
	got = sim_hdd_read_at(d, "f002.bin", 256 << 10, fd, buf, sizeof buf, 32 << 10, &err);
	took = mono_ns() - t0;
	CHECK_INT(got, sizeof buf);
	CHECK(took < 100 * NS_MS, "a read past the weak stretch took %.1f ms", ms(took));

	for (int i = 0; i < 3; i++) {
		got = sim_hdd_read_at(d, "f003.bin", 256 << 10, fd, buf, 4096, 0, &err);
		CHECK_INT(got, -1);
	}
	devstat_stats s;
	sim_hdd_stats(d, &s, NULL);
	CHECK_INT(s.read_errors, 4);
	CHECK_INT(s.read_ops, 2);
	CHECK_INT(s.read_bytes, 2 * sizeof buf);
	vec_free(&a);
	vec_free(&b);
	sim_hdd_free(probe);
	sim_hdd_free(d);
}

/* --- one actuator, nearest first ---------------------------------------- */

#define NQ 6

typedef struct {
	sim_hdd *d;
	int fd;
	const char *key;
	atomic_int *served; /* the order reads finished in */
	int order;
	ssize_t got;
} queued_read;

static void *do_read(void *arg)
{
	queued_read *q = arg;
	unsigned char buf[4096];
	q->got = sim_hdd_read_at(q->d, q->key, 256 << 10, q->fd, buf, sizeof buf, 0, NULL);
	q->order = atomic_fetch_add(q->served, 1);
	return NULL;
}

/* While one read holds the actuator (stalled 300 ms on a weak stretch),
 * others queue; when it's done the drive serves them one at a time, each
 * time the one nearest the head, not the one that came first. */
TEST(hdd_serves_the_nearest_read_first)
{
	int fd = data_file(256 << 10);
	sim_hdd_profile p = fast_spinning();
	sim_hdd *probe = sim_hdd_new(p);
	const char *keys[NQ] = {"f002.bin", "f003.bin", "f004.bin", "f007.bin", "d1/f05.bin", "d2/f10.bin"};
	int64_t at[NQ];
	extent_vec es = {0};
	for (int i = 0; i < NQ; i++) {
		sim_hdd_extents(probe, keys[i], 256 << 10, &es);
		at[i] = es.v[0].physical;
	}
	sim_hdd_extents(probe, "a", 256 << 10, &es);
	int64_t head = es.v[0].physical + 4096; /* where the blocking read leaves it */
	sim_hdd_profile_add_weak(&p, (sim_weak){.at = es.v[0].physical, .len = 4096, .stall = 30 * NS_S, .fails = 0});
	vec_free(&es);

	/* The order a nearest-first queue serves them in. */
	int want[NQ];
	bool done[NQ] = {0};
	for (int k = 0; k < NQ; k++) {
		int best = -1;
		int64_t best_dist = 0;
		for (int i = 0; i < NQ; i++) {
			int64_t dist = at[i] > head ? at[i] - head : head - at[i];
			if (!done[i] && (best < 0 || dist < best_dist)) {
				best = i;
				best_dist = dist;
			}
		}
		done[best] = true;
		want[k] = best;
		head = at[best] + 4096;
	}

	sim_hdd *d = sim_hdd_new(p);
	atomic_int served = 0;
	queued_read blocker = {d, fd, "a", &served, -1, 0};
	queued_read q[NQ];
	pthread_t bt = thread_start(do_read, &blocker), th[NQ];
	sleep_ns(20 * NS_MS);
	for (int i = 0; i < NQ; i++) { /* in key order, 5 ms apart: all queued well inside the 300 ms */
		q[i] = (queued_read){d, fd, keys[i], &served, -1, 0};
		th[i] = thread_start(do_read, &q[i]);
		sleep_ns(5 * NS_MS);
	}
	pthread_join(bt, NULL);
	for (int i = 0; i < NQ; i++)
		pthread_join(th[i], NULL);
	CHECK_INT(blocker.order, 0);
	CHECK_INT(blocker.got, 4096);
	for (int k = 0; k < NQ; k++) {
		CHECK_INT(q[want[k]].got, 4096);
		CHECK(q[want[k]].order == k + 1, "%s was served %d of %d; nearest first would make it %d", keys[want[k]],
		      q[want[k]].order, NQ, k + 1);
	}
	sim_hdd_free(probe);
	sim_hdd_free(d);
	close(fd);
}

typedef struct {
	sim_hdd *d;
	int fd;
	const char *key;
} stall_read;

static void *read_stalled(void *arg)
{
	stall_read *r = arg;
	unsigned char buf[4096];
	sim_hdd_read_at(r->d, r->key, 256 << 10, r->fd, buf, sizeof buf, 0, NULL);
	return NULL;
}

/* One actuator: two reads that each stall 100 ms take 200 ms together, and
 * the stall holds up the other read too; the counters can be read meanwhile
 * without waiting for it. */
TEST(hdd_one_read_at_a_time)
{
	int fd = data_file(256 << 10);
	sim_hdd_profile p = fast_spinning();
	sim_hdd *probe = sim_hdd_new(p);
	extent_vec es = {0};
	const char *keys[2] = {"f002.bin", "f003.bin"};
	for (int i = 0; i < 2; i++) {
		sim_hdd_extents(probe, keys[i], 256 << 10, &es);
		sim_hdd_profile_add_weak(&p, (sim_weak){.at = es.v[0].physical, .len = 4096, .stall = 10 * NS_S, .fails = 0});
	}
	vec_free(&es);
	sim_hdd *d = sim_hdd_new(p);
	stall_read r[2] = {{d, fd, keys[0]}, {d, fd, keys[1]}};
	pthread_t th[2];
	int64_t t0 = mono_ns();
	for (int i = 0; i < 2; i++)
		th[i] = thread_start(read_stalled, &r[i]);
	sleep_ns(50 * NS_MS);
	devstat_stats s;
	int64_t s0 = mono_ns();
	sim_hdd_stats(d, &s, NULL);
	CHECK(mono_ns() - s0 < 20 * NS_MS, "reading the counters waited for the actuator");
	for (int i = 0; i < 2; i++)
		pthread_join(th[i], NULL);
	int64_t took = mono_ns() - t0;
	t_logf("two stalled reads took %.1f ms", ms(took));
	CHECK(took >= 200 * NS_MS && took < 400 * NS_MS, "two reads of 100 ms each took %.1f ms", ms(took));
	sim_hdd_stats(d, &s, NULL);
	CHECK_INT(s.read_ops, 2);
	sim_hdd_free(probe);
	sim_hdd_free(d);
	close(fd);
}

/* The disk as a drive: it maps files (the mapper gives sim_hdd_extents'
 * answer), its info says Rotational, and release frees it. */
TEST(hdd_drive_interface)
{
	sim_hdd *d = sim_hdd_new(fast_spinning());
	sim_drive dr = sim_hdd_drive(d);
	sim_drive same = dr;
	CHECK(same.ctx == dr.ctx, "copies are the same drive");
	sim_mapper m;
	REQUIRE(sim_drive_mapper(&dr, &m), "a spinning disk maps files");
	extent_vec a = {0}, b = {0};
	m.extents(m.ctx, "big/one.bin", 150000, &a);
	sim_hdd_extents(d, "big/one.bin", 150000, &b);
	REQUIRE(a.n == b.n && a.n > 0);
	CHECK(memcmp(a.v, b.v, a.n * sizeof *a.v) == 0, "the mapper's extents differ");
	vec_free(&a);
	vec_free(&b);
	devstat_source src = sim_drive_source(&dr);
	devstat_info i = devstat_source_info(&src);
	CHECK_STR(i.name, "sim0");
	CHECK_STR(i.model, "simulated spinning disk");
	CHECK_STR(i.interconnect, "simulated");
	CHECK_STR(i.medium, "Rotational");
	CHECK_INT(i.max_read, 0);
	CHECK(i.simulated);

	int fd = data_file(8192);
	unsigned char buf[8192];
	CHECK_INT(sim_drive_read_at(&dr, "a", 8192, fd, buf, sizeof buf, 0, NULL), sizeof buf);
	devstat_stats s;
	CHECK_INT(devstat_source_stats(&src, &s, NULL), 0);
	CHECK_INT(s.read_ops, 1);
	CHECK_INT(s.read_bytes, sizeof buf);
	close(fd);
	sim_drive_release(&dr);
	sim_hdd_free(NULL);

	/* A scale of zero is full speed. */
	sim_hdd_profile p = sim_spinning();
	p.scale = 0;
	d = sim_hdd_new(p);
	CHECK(d->p.scale == 1);
	sim_hdd_free(d);
}
