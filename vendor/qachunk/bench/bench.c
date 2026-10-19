/* bench.c: how fast the chunker and BLAKE3 run, from memory, per core and
 * on every core (RevFS v6.1 W4's logged MB/s per core; qclone v8's CPU
 * ceiling, Behavior 6).
 *
 *   bench [MiB per thread] [max threads]
 *
 * Each thread chunks and names its own buffer of random data (so no thread
 * waits on another's memory), several passes, best pass kept. Numbers only;
 * nothing is read from or written to disk. */
#include "qachunk.h"
#include "blake3.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#include <unistd.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

/* A barrier of our own: macOS has no pthread_barrier_t. */
typedef struct {
	pthread_mutex_t m;
	pthread_cond_t c;
	int count, waiting, gen;
} barrier;

static void barrier_init(barrier *b, int n)
{
	pthread_mutex_init(&b->m, NULL);
	pthread_cond_init(&b->c, NULL);
	b->count = n;
	b->waiting = 0;
	b->gen = 0;
}

static void barrier_wait(barrier *b)
{
	pthread_mutex_lock(&b->m);
	int g = b->gen;
	if (++b->waiting == b->count) {
		b->waiting = 0;
		b->gen++;
		pthread_cond_broadcast(&b->c);
	} else {
		while (g == b->gen)
			pthread_cond_wait(&b->c, &b->m);
	}
	pthread_mutex_unlock(&b->m);
}

typedef struct {
	const qac_key *k;
	const qac_params *p;
	uint8_t *buf;
	size_t n;
	int what; /* 0 chunk, 1 name, 2 chunk and name */
	barrier *bar;
	double secs;
	size_t chunks;
} job;

static void *run(void *arg)
{
	job *j = arg;
#if defined(__APPLE__)
	pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#endif
	barrier_wait(j->bar);
	double t0 = now();
	qac_chunker c;
	qac_chunker_init(&c, j->k, j->p);
	size_t off = 0, chunks = 0;
	uint8_t name[32];
	if (j->what == 1) {
		for (size_t o = 0; o < j->n; o += 65536) {
			size_t m = j->n - o < 65536 ? j->n - o : 65536;
			qac_name(j->buf + o, m, name);
			chunks++;
		}
	} else {
		size_t start = 0;
		for (;;) {
			ptrdiff_t r = qac_next(&c, j->buf + off, j->n - off, NULL);
			if (r < 0)
				break;
			off += (size_t)r;
			if (j->what == 2)
				qac_name(j->buf + start, off - start, name);
			start = off;
			chunks++;
		}
	}
	j->secs = now() - t0;
	j->chunks = chunks + name[0] * 0;
	return NULL;
}

static double measure(const qac_key *k, const qac_params *p, uint8_t **bufs, size_t n, int threads,
                      int what)
{
	double best = 0;
	for (int pass = 0; pass < 3; pass++) {
		pthread_t t[64];
		job j[64];
		barrier bar;
		barrier_init(&bar, threads);
		for (int i = 0; i < threads; i++) {
			j[i] = (job){k, p, bufs[i], n, what, &bar, 0, 0};
			pthread_create(&t[i], NULL, run, &j[i]);
		}
		double slowest = 0;
		for (int i = 0; i < threads; i++) {
			pthread_join(t[i], NULL);
			if (j[i].secs > slowest)
				slowest = j[i].secs;
		}
		double rate = (double)n * threads / slowest / 1e6;
		if (rate > best)
			best = rate;
	}
	return best;
}

static int ncpu(const char *name, int fallback)
{
#if defined(__APPLE__)
	int v = 0;
	size_t len = sizeof v;
	if (sysctlbyname(name, &v, &len, NULL, 0) == 0 && v > 0)
		return v;
#else
	(void)name;
#endif
	return fallback;
}

int main(int argc, char **argv)
{
	size_t mib = argc > 1 ? strtoul(argv[1], NULL, 10) : 128;
	int all = (int)sysconf(_SC_NPROCESSORS_ONLN);
	int maxt = argc > 2 ? atoi(argv[2]) : all;
	if (maxt > 64)
		maxt = 64;
	int pcores = ncpu("hw.perflevel0.physicalcpu", all);
	size_t n = mib << 20;
	uint8_t **bufs = malloc(sizeof *bufs * (size_t)maxt);
	for (int i = 0; i < maxt; i++) {
		bufs[i] = malloc(n);
		uint64_t x = 0x1234567ULL + (uint64_t)i;
		for (size_t o = 0; o < n; o++) {
			x ^= x << 13;
			x ^= x >> 7;
			x ^= x << 17;
			bufs[i][o] = (uint8_t)x;
		}
	}
	qac_params p = qac_params_default();
	uint8_t key[QAC_KEY_BYTES];
	qac_random_key(key);
	printf("qachunk %s bench: %zu MiB per thread from memory, %d CPUs (%d performance), best of 3\n",
	       QAC_VERSION, mib, all, pcores);
	int counts[] = {1, pcores, all};
	const char *names[] = {"chunk only", "BLAKE3 only (64 KiB pieces)", "chunk + BLAKE3"};
	for (int h = 1; h <= 2; h++) {
		qac_key *k = qac_key_new((qac_hash)h, key, QAC_KERNEL_AUTO);
		printf("%s (%s)\n", qac_hash_name((qac_hash)h), qac_key_kernel(k));
		for (int w = 0; w < 3; w++) {
			if (w == 1 && h == 2)
				continue; /* BLAKE3 alone doesn't depend on the hash */
			printf("  %-28s", names[w]);
			for (int c = 0; c < 3; c++) {
				int t = counts[c] > maxt ? maxt : counts[c];
				if (c > 0 && t == counts[c - 1])
					continue;
				double r = measure(k, &p, bufs, n, t, w);
				printf("  %2d thr %8.0f MB/s (%5.0f per thread)", t, r, r / t);
			}
			printf("\n");
		}
		qac_key_free(k);
	}
	return 0;
}
