/* test_queue.c: the queue between the walk and the dispatcher (hash order
 * within its window, holding out for a full window while the walk runs),
 * the gate, and aligned buffers. Go had no tests of its own for queue.go;
 * these cover what copy mode's tests leaned on. */
#include "fake.h"

static dispatch_file *mk(uint64_t key, uint64_t seq)
{
	dispatch_file *f = xmalloc(sizeof *f);
	dispatch_file_init(f, 0, key, seq, NULL);
	return f;
}

/* The lowest key among the next `window` found goes first; the rest wait
 * their turn as the window slides. */
TEST(queue_hash_order)
{
	dispatch_queue *q = dispatch_queue_new(4);
	uint64_t keys[] = {5, 3, 9, 1, 7, 2};
	dispatch_file *fs[6];
	for (int i = 0; i < 6; i++) {
		fs[i] = mk(keys[i], (uint64_t)i);
		dispatch_queue_push(q, fs[i]);
	}
	dispatch_queue_close(q);
	/* window 4: {5,3,9,1} -> 1; +7 -> 3; +2 -> 2; then 5, 7, 9. */
	static const uint64_t want[] = {1, 3, 2, 5, 7, 9};
	bool done = false;
	for (size_t i = 0; i < QC_LEN(want); i++) {
		dispatch_file *f = dispatch_queue_try_pop(q, mono_ns(), &done);
		REQUIRE(f != NULL, "pop %zu: nothing", i);
		CHECK(f->key == want[i], "pop %zu: key %llu; want %llu", i, (unsigned long long)f->key,
		      (unsigned long long)want[i]);
		CHECK(!done, "done with files left");
	}
	CHECK(dispatch_queue_try_pop(q, mono_ns(), &done) == NULL && done, "not done once empty and closed");
	dispatch_queue_free(q);
	for (int i = 0; i < 6; i++)
		free(fs[i]);
}

/* Equal keys go in the order found (seq). */
TEST(queue_ties_by_seq)
{
	dispatch_queue *q = dispatch_queue_new(DISPATCH_HASH_WINDOW);
	dispatch_file *fs[5];
	for (int i = 0; i < 5; i++) {
		fs[i] = mk(42, (uint64_t)(10 - i));
		dispatch_queue_push(q, fs[i]);
	}
	dispatch_queue_close(q);
	uint64_t last = 0;
	for (int i = 0; i < 5; i++) {
		dispatch_file *f = dispatch_queue_try_pop(q, mono_ns(), NULL);
		REQUIRE(f != NULL, "pop %d: nothing", i);
		CHECK(f->seq > last, "seq %llu after %llu", (unsigned long long)f->seq, (unsigned long long)last);
		last = f->seq;
	}
	dispatch_queue_free(q);
	for (int i = 0; i < 5; i++)
		free(fs[i]);
}

/* While the walk runs, the queue holds out for a full window, unless
 * nothing new has turned up for 500 ms. */
TEST(queue_waits_for_a_full_window)
{
	dispatch_queue *q = dispatch_queue_new(3);
	dispatch_file *a = mk(2, 0), *b = mk(1, 1), *c = mk(0, 2);
	dispatch_queue_push(q, a);
	dispatch_queue_push(q, b);
	bool done = true;
	int64_t now = mono_ns();
	CHECK(dispatch_queue_try_pop(q, now, &done) == NULL && !done, "a file went out of a partial window at once");
	dispatch_file *f = dispatch_queue_try_pop(q, now + 600 * NS_MS, &done);
	CHECK(f == b, "after the walk went quiet, the lowest key should go");
	CHECK(dispatch_queue_wait_kick(q, 0), "the pushes didn't kick");
	CHECK(!dispatch_queue_wait_kick(q, 10 * NS_MS), "a kick with nothing new");
	dispatch_queue_push(q, c);
	dispatch_queue_push(q, mk(5, 3)); /* the window is full again: {2, 0, 5} */
	f = dispatch_queue_try_pop(q, mono_ns(), &done);
	CHECK(f == c, "a full window should hand out its lowest at once");
	dispatch_queue_close(q);
	CHECK(dispatch_queue_wait_kick(q, 0), "closing didn't kick");
	f = dispatch_queue_try_pop(q, mono_ns(), &done);
	CHECK(f == a, "closed: the rest go at once");
	dispatch_file *last = dispatch_queue_try_pop(q, mono_ns(), &done);
	CHECK(last && last->key == 5, "the last file");
	CHECK(dispatch_queue_try_pop(q, mono_ns(), &done) == NULL && done, "not done");
	dispatch_queue_free(q);
	free(a);
	free(b);
	free(c);
	free(last);
}

/* Many files through a window of one: the order found, and the fifo's
 * compaction keeps every file. */
TEST(queue_order_found_many)
{
	dispatch_queue *q = dispatch_queue_new(1);
	enum { N = 20000 };
	dispatch_file *fs = xcalloc(N, sizeof *fs);
	for (int i = 0; i < N; i++) {
		dispatch_file_init(&fs[i], 0, (uint64_t)(N - i), (uint64_t)i, NULL);
		dispatch_queue_push(q, &fs[i]);
	}
	for (int i = 0; i < N; i++) {
		dispatch_file *f = dispatch_queue_try_pop(q, mono_ns(), NULL);
		REQUIRE(f == &fs[i], "pop %d is the wrong file", i);
		if (i == N / 2) {
			for (int k = 0; k < 3; k++)
				dispatch_queue_push(q, &fs[k]); /* pushed again while the fifo compacts */
		}
	}
	for (int k = 0; k < 3; k++)
		REQUIRE(dispatch_queue_try_pop(q, mono_ns(), NULL) == &fs[k], "a file pushed late was lost");
	dispatch_queue_free(q);
	free(fs);
}

/* Aligned buffers: 16 KiB boundaries, at least 64 KiB, a power of two. */
TEST(aligned_buf)
{
	dispatch_buf b = {0};
	void *p = dispatch_aligned_buf(&b, 4 << 10);
	CHECK(((uintptr_t)p & ((16 << 10) - 1)) == 0, "not on a 16 KiB boundary");
	CHECK_INT(b.cap, 64 << 10);
	memset(p, 1, 4 << 10);
	p = dispatch_aligned_buf(&b, 300 << 10);
	CHECK(((uintptr_t)p & ((16 << 10) - 1)) == 0, "not on a 16 KiB boundary");
	CHECK_INT(b.cap, 512 << 10);
	memset(p, 2, 300 << 10);
	void *again = dispatch_aligned_buf(&b, 100 << 10);
	CHECK(again == p, "a smaller ask grew the buffer");
	dispatch_buf_free(&b);
	CHECK(b.p == NULL && b.cap == 0, "not freed");
}

/* The gate admits up to its limit; raising it lets more in; open_all lets
 * everyone through. */
typedef struct {
	dispatch_gate *g;
	atomic_int in;
	atomic_bool hold;
} gate_ctx;

static void *gate_user(void *arg)
{
	gate_ctx *c = arg;
	dispatch_gate_acquire(c->g);
	atomic_fetch_add(&c->in, 1);
	while (atomic_load(&c->hold))
		sleep_ns(NS_MS);
	dispatch_gate_release(c->g);
	return NULL;
}

static bool wait_for(atomic_int *v, int want)
{
	for (int i = 0; i < 2000; i++) {
		if (atomic_load(v) == want)
			return true;
		sleep_ns(NS_MS);
	}
	return atomic_load(v) == want;
}

TEST(gate)
{
	dispatch_gate g;
	dispatch_gate_init(&g, 2);
	gate_ctx c = {.g = &g};
	atomic_init(&c.in, 0);
	atomic_init(&c.hold, true);
	pthread_t ts[6];
	for (int i = 0; i < 6; i++)
		ts[i] = thread_start(gate_user, &c);
	CHECK(wait_for(&c.in, 2), "%d in with a limit of 2", atomic_load(&c.in));
	sleep_ns(20 * NS_MS);
	CHECK_INT(atomic_load(&c.in), 2);
	dispatch_gate_set_limit(&g, 4);
	CHECK(wait_for(&c.in, 4), "%d in with a limit of 4", atomic_load(&c.in));
	dispatch_gate_open_all(&g);
	CHECK(wait_for(&c.in, 6), "%d in with the gate open", atomic_load(&c.in));
	atomic_store(&c.hold, false);
	for (int i = 0; i < 6; i++)
		pthread_join(ts[i], NULL);
	dispatch_gate_destroy(&g);
}
