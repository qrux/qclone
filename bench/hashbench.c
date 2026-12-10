/* hashbench.c: BLAKE3 against SHA-256 on this Mac, for the shared file-hash
 * record (user.ai.treeflow.file.blake3 or .sha256; Q, December 10th: "Do
 * the bench."). Not part of qclone.
 *
 * From memory (as from the page cache, without the copy): for each size, a
 * buffer of pseudo-random bytes is hashed whole, again and again, the best of
 * 3 timed passes of at least 0.25 s each. Each pass counts what a file of
 * that size costs: init, update, finalize.
 *   blake3-1t   the official BLAKE3 C library 1.8.7 (vendored in qachunk),
 *               NEON, one thread
 *   sha256-1t   Apple's CommonCrypto CC_SHA256 (its arm64 code uses the
 *               ARMv8 SHA-256 instructions), one thread
 *   blake3-8f / sha256-8f
 *               8 threads, each hashing its own copy: 8 files at once, the
 *               way qclone's 8 workers hash (the aggregate)
 * Then from a file: the 1 GiB buffer written to a file in the folder given,
 * read back with read() (from the page cache: it was just written) and hashed,
 * one thread.
 *
 * Output: CSV on stdout, one line per measurement: algo,size,GB/s (10^9). */
#include "blake3.h"

#include <CommonCrypto/CommonDigest.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static uint8_t sink[32];

static void b3(const uint8_t *p, size_t n)
{
	blake3_hasher h;
	blake3_hasher_init(&h);
	blake3_hasher_update(&h, p, n);
	blake3_hasher_finalize(&h, sink, 32);
}

static void s256(const uint8_t *p, size_t n)
{
	CC_SHA256_CTX c;
	CC_SHA256_Init(&c);
	for (size_t off = 0; off < n;) { /* CC_LONG is 32 bits */
		size_t k = n - off > (1u << 30) ? (1u << 30) : n - off;
		CC_SHA256_Update(&c, p + off, (CC_LONG)k);
		off += k;
	}
	CC_SHA256_Final(sink, &c);
}

typedef void (*hash_fn)(const uint8_t *, size_t);

/* rate is the best GB/s of 3 passes of fn over buf, each at least 0.25 s. */
static double rate(hash_fn fn, const uint8_t *buf, size_t n)
{
	double best = 0;
	for (int pass = 0; pass < 3; pass++) {
		long reps = 0;
		double t0 = now(), t;
		do {
			fn(buf, n);
			reps++;
		} while ((t = now() - t0) < 0.25);
		double r = (double)n * (double)reps / t / 1e9;
		if (r > best)
			best = r;
	}
	return best;
}

typedef struct {
	hash_fn fn;
	uint8_t *buf;
	size_t n;
	double secs;
	long reps;
	atomic_int *ready;
} job;

static void *worker(void *arg)
{
	job *j = arg;
	/* start together: macOS has no pthread barriers */
	atomic_fetch_add(j->ready, 1);
	while (atomic_load(j->ready) < 8)
		;
	double t0 = now();
	do {
		j->fn(j->buf, j->n);
		j->reps++;
	} while ((j->secs = now() - t0) < 0.5);
	return NULL;
}

/* rate8 is 8 threads at once, each on its own copy: the aggregate GB/s. */
static double rate8(hash_fn fn, const uint8_t *src, size_t n)
{
	enum { T = 8 };
	job j[T];
	pthread_t th[T];
	atomic_int ready = 0;
	for (int i = 0; i < T; i++) {
		j[i] = (job){.fn = fn, .buf = malloc(n), .n = n, .ready = &ready};
		memcpy(j[i].buf, src, n);
		pthread_create(&th[i], NULL, worker, &j[i]);
	}
	double total = 0;
	for (int i = 0; i < T; i++) {
		pthread_join(th[i], NULL);
		total += (double)n * (double)j[i].reps / j[i].secs / 1e9;
		free(j[i].buf);
	}
	return total;
}

static const char *size_name(size_t n)
{
	static char s[32];
	if (n >= 1u << 30)
		snprintf(s, sizeof s, "%zuGiB", n >> 30);
	else if (n >= 1u << 20)
		snprintf(s, sizeof s, "%zuMiB", n >> 20);
	else
		snprintf(s, sizeof s, "%zuKiB", n >> 10);
	return s;
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: hashbench SCRATCH_FOLDER\n");
		return 2;
	}
	const size_t sizes[] = {4u << 10, 64u << 10, 1u << 20, 64u << 20, 1u << 30};
	const size_t big = sizes[4];
	uint8_t *buf = malloc(big);
	uint64_t x = 0x9e3779b97f4a7c15ULL;
	for (size_t i = 0; i < big; i += 8) {
		x ^= x << 13, x ^= x >> 7, x ^= x << 17;
		memcpy(buf + i, &x, 8);
	}
	printf("algo,size,GBps\n");
	for (size_t s = 0; s < 5; s++) {
		printf("blake3-1t,%s,%.2f\n", size_name(sizes[s]), rate(b3, buf, sizes[s]));
		printf("sha256-1t,%s,%.2f\n", size_name(sizes[s]), rate(s256, buf, sizes[s]));
		fflush(stdout);
	}
	for (size_t s = 0; s < 4; s++) { /* 8 copies of 1 GiB is too much memory to be fair */
		printf("blake3-8f,%s,%.2f\n", size_name(sizes[s]), rate8(b3, buf, sizes[s]));
		printf("sha256-8f,%s,%.2f\n", size_name(sizes[s]), rate8(s256, buf, sizes[s]));
		fflush(stdout);
	}

	/* from a file, through the page cache */
	char path[4096];
	snprintf(path, sizeof path, "%s/hashbench.bin", argv[1]);
	int fd = open(path, O_RDWR | O_CREAT | O_EXCL, 0600);
	if (fd < 0 || write(fd, buf, big) != (ssize_t)big) {
		fprintf(stderr, "hashbench: can't write the scratch file\n");
		return 1;
	}
	uint8_t *rd = malloc(big);
	hash_fn fns[] = {b3, s256};
	const char *names[] = {"blake3-file", "sha256-file"};
	for (int f = 0; f < 2; f++) {
		double best = 0;
		for (int pass = 0; pass < 3; pass++) {
			double t0 = now();
			size_t got = 0;
			while (got < big) {
				ssize_t r = pread(fd, rd + got, big - got, (off_t)got);
				if (r <= 0)
					return 1;
				got += (size_t)r;
			}
			fns[f](rd, big);
			double r = (double)big / (now() - t0) / 1e9;
			if (r > best)
				best = r;
		}
		printf("%s,1GiB,%.2f\n", names[f], best);
	}
	close(fd);
	unlink(path);
	return 0;
}
