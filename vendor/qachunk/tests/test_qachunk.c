/* test_qachunk.c: the library's tests. Every check here is against
 * something independent of the code under test: published vectors (AES,
 * BLAKE3), a slow reference written from the definitions (the digests, the
 * cut test at every position, the framing), or the statistics the
 * parameters predict.
 *
 *   test_qachunk [--vectors FILE]   run everything; with FILE, also compare
 *                                   the shared vectors (tests/vectors/chunks.txt)
 *   test_qachunk --write-vectors    print the shared vectors to stdout
 */
#include "qachunk.h"
#include "blake3.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...)                                                   \
	do {                                                                   \
		if (!(cond)) {                                                     \
			failures++;                                                    \
			fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
			fprintf(stderr, __VA_ARGS__);                                  \
			fputc('\n', stderr);                                           \
		}                                                                  \
	} while (0)

static void hex(const uint8_t *b, size_t n, char *out)
{
	for (size_t i = 0; i < n; i++)
		sprintf(out + 2 * i, "%02x", b[i]);
}

static int unhex(const char *s, uint8_t *out, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned v;
		if (sscanf(s + 2 * i, "%2x", &v) != 1)
			return -1;
		out[i] = (uint8_t)v;
	}
	return 0;
}

/* xorshift64*: deterministic test data. */
static void fill(uint8_t *b, size_t n, uint64_t seed)
{
	uint64_t x = seed * 0x9E3779B97F4A7C15ULL + 1;
	for (size_t i = 0; i < n; i++) {
		x ^= x >> 12;
		x ^= x << 25;
		x ^= x >> 27;
		b[i] = (uint8_t)((x * 0x2545F4914F6CDD1DULL) >> 56);
	}
}

static void test_aes(void)
{
	/* FIPS-197 appendix C.1. */
	uint8_t key[16], pt[16], ct[16], want[16];
	for (int i = 0; i < 16; i++) {
		key[i] = (uint8_t)i;
		pt[i] = (uint8_t)(i * 0x11);
	}
	unhex("69c4e0d86a7b0430d8cdb78070b4c55a", want, 16);
	qac_aes128_encrypt_portable(key, pt, ct);
	CHECK(memcmp(ct, want, 16) == 0, "AES-128 FIPS-197 C.1");

	/* AES-256 of the zero block under the zero key is the CTR keystream's
	 * first block; its second is the encryption of counter 1. */
	uint8_t k256[32] = {0}, ks[32];
	qac_aes256_ctr_keystream(k256, ks, 32);
	unhex("dc95c078a2408989ad48a21492842087", want, 16);
	CHECK(memcmp(ks, want, 16) == 0, "AES-256 zero key, zero block");
	/* FIPS-197 C.3, through the keystream: encrypting a counter block that
	 * equals the plaintext isn't reachable, so check the schedule another
	 * way: the same key gives the same stream in pieces. */
	uint8_t ks2[32];
	qac_aes256_ctr_keystream(k256, ks2, 7);
	qac_aes256_ctr_keystream(k256, ks2, 32);
	CHECK(memcmp(ks, ks2, 32) == 0, "keystream repeatable");
}

/* The official BLAKE3 vectors: input i is the bytes 0..250 repeating. */
static void test_blake3(const char *path)
{
	FILE *f = fopen(path, "r");
	CHECK(f != NULL, "open %s", path);
	if (f == NULL)
		return;
	static char text[1 << 20];
	size_t n = fread(text, 1, sizeof text - 1, f);
	fclose(f);
	text[n] = 0;
	int cases = 0;
	char *p = text;
	uint8_t *in = malloc(110000);
	for (int i = 0; i < 110000; i++)
		in[i] = (uint8_t)(i % 251);
	while ((p = strstr(p, "\"input_len\":")) != NULL) {
		size_t len = strtoul(p + 12, &p, 10);
		char *h = strstr(p, "\"hash\": \"");
		if (h == NULL)
			break;
		h += 9;
		uint8_t want[32], got[32];
		unhex(h, want, 32);
		qac_name(in, len, got);
		CHECK(memcmp(want, got, 32) == 0, "BLAKE3 vector, input_len %zu", len);
		cases++;
	}
	free(in);
	CHECK(cases == 35, "BLAKE3 vectors read: %d", cases);
}

/* --- slow references, straight from the definitions ---------------------- */

#define GL_P 0xFFFFFFFF00000001ULL

static uint64_t ref_mulmod(uint64_t a, uint64_t b)
{
	return (uint64_t)(((__uint128_t)a * b) % GL_P);
}

/* What Borg derives from a key, the slow way: the AES key, K (the first
 * little-endian 8-byte value below p after it) and T (the 256 values after
 * the AES key). */
typedef struct {
	qac_hash h;
	uint8_t aes[16];
	uint64_t K, T[256];
} ref_key;

static uint64_t le64(const uint8_t *b)
{
	uint64_t v = 0;
	for (int j = 0; j < 8; j++)
		v |= (uint64_t)b[j] << (8 * j);
	return v;
}

static void ref_derive(qac_hash h, const uint8_t key[32], ref_key *r)
{
	uint8_t ks[16 + 2048];
	qac_aes256_ctr_keystream(key, ks, sizeof ks);
	r->h = h;
	memcpy(r->aes, ks, 16);
	r->K = 0;
	for (size_t off = 16; off + 8 <= sizeof ks; off += 8)
		if (le64(ks + off) < GL_P) {
			r->K = le64(ks + off);
			break;
		}
	for (int b = 0; b < 256; b++)
		r->T[b] = le64(ks + 16 + 8 * b);
}

static uint64_t ref_gl_digest(uint64_t K, const uint8_t *w)
{
	uint64_t d = 0, pw = 1;
	for (int j = 63; j >= 0; j--) {
		d = (uint64_t)(((__uint128_t)d + ref_mulmod(w[j], pw)) % GL_P);
		pw = ref_mulmod(pw, K);
	}
	return d;
}

/* GF(2)[x] mod x^64+x^4+x^3+x+1, bit by bit. */
static uint64_t ref_tp_digest(const uint64_t *T, const uint8_t *w)
{
	uint64_t d = 0;
	for (int j = 0; j < 64; j++) {
		uint64_t top = d >> 63; /* d = d*x + T[w_j] */
		d = (d << 1) ^ (top ? 0x1BULL : 0) ^ T[w[j]];
	}
	return d;
}

static uint64_t ref_digest(const ref_key *r, const uint8_t *w)
{
	return r->h == QAC_GOLDILOCKS ? ref_gl_digest(r->K, w) : ref_tp_digest(r->T, w);
}

/* The cut test at window w: AES-128 of the digest, little-endian in bytes
 * 0..7, and the first 8 ciphertext bytes, little-endian, masked. */
static int ref_pass(const ref_key *r, const uint8_t *w, uint64_t mask)
{
	uint8_t in[16] = {0}, out[16];
	uint64_t d = ref_digest(r, w);
	for (int j = 0; j < 8; j++)
		in[j] = (uint8_t)(d >> (8 * j));
	qac_aes128_encrypt_portable(r->aes, in, out);
	return (le64(out) & mask) == 0;
}

/* The framing, one position at a time, with ref_pass deciding. */
static size_t ref_cuts(const ref_key *r, const qac_params *p, const uint8_t *d,
                       size_t n, uint64_t *ends, size_t cap)
{
	size_t start = 0, count = 0;
	while (start < n) {
		size_t len = n - start, end = n;
		for (size_t i = p->min; i < p->max && i < len; i++) {
			uint64_t mask = i < p->normal ? p->mask_s : p->mask_l;
			if (ref_pass(r, d + start + i - 63, mask)) {
				end = start + i + 1;
				break;
			}
		}
		if (end == n && len > p->max)
			end = start + p->max;
		if (count < cap)
			ends[count] = end;
		count++;
		start = end;
	}
	return count;
}

static const qac_hash hashes[] = {QAC_GOLDILOCKS, QAC_TOEPLITZ};

static void test_digests(void)
{
	uint8_t key[32], w[64];
	for (int t = 0; t < 2; t++) {
		qac_hash h = hashes[t];
		for (int round = 0; round < 20; round++) {
			fill(key, 32, 100 + round);
			fill(w, 64, 200 + round);
			if (round == 0)
				memset(w, 0xff, 64);
			qac_key *k = qac_key_new(h, key, QAC_KERNEL_PORTABLE);
			CHECK(k != NULL, "key");
			ref_key r;
			ref_derive(h, key, &r);
			uint64_t got = qac_digest64(k, w), want = ref_digest(&r, w);
			CHECK(got == want, "%s digest round %d: %016" PRIx64 " vs %016" PRIx64,
			      qac_hash_name(h), round, got, want);
			qac_key_free(k);
		}
	}
}

/* Every kernel finds exactly the positions the reference finds. */
static void test_scan(void)
{
	enum { N = 20000 };
	uint8_t *d = malloc(N), key[32];
	uint64_t want[N], got[N];
	for (int t = 0; t < 2; t++) {
		qac_hash h = hashes[t];
		fill(key, 32, 7 + t);
		fill(d, N, 11 + t);
		memset(d + 5000, 0, 3000); /* a run of zeros: colliding windows */
		uint64_t mask = qac_mask_low(5);
		ref_key r;
		ref_derive(h, key, &r);
		size_t nw = 0;
		for (size_t i = 64; i < N; i++)
			if (ref_pass(&r, d + i - 63, mask))
				want[nw++] = i;
		for (int kern = QAC_KERNEL_PORTABLE; kern <= QAC_KERNEL_HW; kern++) {
			qac_key *k = qac_key_new(h, key, (qac_kernel)kern);
			if (k == NULL) {
				CHECK(kern == QAC_KERNEL_HW, "key");
				continue;
			}
			size_t ng = qac_scan_all(k, d, N, mask, got, N);
			CHECK(ng == nw, "%s %s: %zu positions, reference %zu", qac_hash_name(h),
			      qac_key_kernel(k), ng, nw);
			CHECK(ng == nw && memcmp(got, want, ng * 8) == 0, "%s %s: positions differ",
			      qac_hash_name(h), qac_key_kernel(k));
			qac_key_free(k);
		}
	}
	free(d);
}

/* The framing, against the reference, with small sizes so the reference's
 * per-position AES stays quick; then the streaming chunker in every kind of
 * buffer split. */
static void test_framing(void)
{
	enum { N = 60000 };
	uint8_t *d = malloc(N), key[32];
	uint64_t want[4096], got[4096];
	qac_params p;
	qac_params_make(&p, 8, 12, 9, 2, 0); /* 256 B min, 4 KiB max, normal 384 */
	for (int t = 0; t < 2; t++) {
		qac_hash h = hashes[t];
		fill(key, 32, 31 + t);
		fill(d, N, 41 + t);
		memset(d + 20000, 7, 9000); /* forced cuts at max */
		ref_key r;
		ref_derive(h, key, &r);
		size_t lens[] = {0, 1, 63, 64, 65, 255, 256, 257, 4095, 4096, 4097, N};
		for (size_t li = 0; li < sizeof lens / sizeof lens[0]; li++) {
			size_t n = lens[li];
			size_t nw = ref_cuts(&r, &p, d, n, want, 4096);
			qac_key *k = qac_key_new(h, key, QAC_KERNEL_AUTO);
			size_t ng = qac_cuts(k, &p, d, n, got, 4096);
			CHECK(ng == nw && memcmp(got, want, ng * 8) == 0,
			      "%s framing, %zu bytes: %zu chunks, reference %zu", qac_hash_name(h), n, ng, nw);
			/* streaming: the same cuts whatever the buffer sizes */
			size_t splits[] = {1, 2, 7, 63, 64, 65, 100, 1000, 4096, 0};
			for (size_t si = 0; si < sizeof splits / sizeof splits[0]; si++) {
				qac_chunker c;
				qac_chunker_init(&c, k, &p);
				uint64_t s[4096];
				size_t ns = 0, off = 0, chunk_start = 0;
				uint64_t rnd = 99 + si;
				while (off < n) {
					size_t step = splits[si];
					if (step == 0) { /* random sizes */
						rnd = rnd * 6364136223846793005ULL + 1442695040888963407ULL;
						step = 1 + (size_t)((rnd >> 33) % 700);
					}
					if (step > n - off)
						step = n - off;
					size_t q = 0;
					while (q < step) {
						int how = 0;
						ptrdiff_t cut = qac_next(&c, d + off + q, step - q, &how);
						if (cut < 0)
							break;
						CHECK(cut >= 1, "a cut of zero bytes");
						q += (size_t)cut;
						s[ns++] = off + q;
						CHECK(off + q - chunk_start <= p.max, "chunk over max");
						CHECK(how == QAC_CUT_MAX ? off + q - chunk_start == p.max : 1, "max cut");
						chunk_start = off + q;
					}
					off += step;
				}
				if (qac_pending(&c) > 0)
					s[ns++] = n;
				CHECK(ns == nw && memcmp(s, want, ns * 8) == 0,
				      "%s streaming, %zu bytes, split %zu: %zu chunks, reference %zu",
				      qac_hash_name(h), n, splits[si], ns, nw);
			}
			qac_key_free(k);
		}
	}
	free(d);
}

/* Default parameters on 256 MiB of random data: every chunk within bounds,
 * and the mean where the parameters put it. With p_s = 2^-18 at offsets
 * min..normal-1 and p_l = 2^-14 from normal to max-1, the expected length is
 * min + 1 + sum over offsets of the survival probability. */
static double expected_mean(const qac_params *p)
{
	double ps = 1.0 / (double)(p->mask_s + 1), pl = 1.0 / (double)(p->mask_l + 1);
	double surv = 1.0, mean = p->min; /* offsets 0..min-1 always in the chunk */
	for (uint64_t i = p->min; i < p->max; i++) {
		mean += surv; /* offset i is in the chunk if no cut before it */
		surv *= 1.0 - (i < p->normal ? ps : pl);
	}
	return mean;
}

static void test_distribution(void)
{
	size_t n = (size_t)256 << 20;
	uint8_t *d = malloc(n), key[32];
	fill(d, n, 5);
	qac_params p = qac_params_default();
	size_t cap = n / p.min + 2;
	uint64_t *ends = malloc(cap * 8);
	double want = expected_mean(&p);
	for (int t = 0; t < 2; t++) {
		fill(key, 32, 77);
		qac_key *k = qac_key_new(hashes[t], key, QAC_KERNEL_AUTO);
		size_t nc = qac_cuts(k, &p, d, n, ends, cap);
		uint64_t prev = 0, below = 0, over = 0;
		for (size_t i = 0; i + 1 < nc; i++) { /* the last chunk may be short */
			uint64_t len = ends[i] - prev;
			prev = ends[i];
			if (len <= p.min)
				below++;
			if (len > p.max)
				over++;
		}
		double mean = (double)n / (double)nc;
		CHECK(below == 0 && over == 0, "%s: %" PRIu64 " chunks below min, %" PRIu64 " over max",
		      qac_hash_name(hashes[t]), below, over);
		/* 4,000-odd chunks: the standard error of the mean is under 1%. */
		CHECK(mean > want * 0.96 && mean < want * 1.04, "%s: mean %.0f, expected %.0f",
		      qac_hash_name(hashes[t]), mean, want);
		printf("  %s: %zu chunks, mean %.0f bytes (expected %.0f)\n", qac_hash_name(hashes[t]),
		       nc, mean, want);
		qac_key_free(k);
	}
	free(ends);
	free(d);
}

/* Two keys cut differently; one inserted byte moves only nearby cuts. */
static void test_keys_and_shift(void)
{
	size_t n = 8 << 20;
	uint8_t *d = malloc(n + 1), key[32], key2[32];
	fill(d, n, 3);
	fill(key, 32, 1);
	fill(key2, 32, 2);
	qac_params p = qac_params_default();
	size_t cap = n / p.min + 2;
	uint64_t *a = malloc(cap * 8), *b = malloc(cap * 8);
	for (int t = 0; t < 2; t++) {
		qac_key *k = qac_key_new(hashes[t], key, QAC_KERNEL_AUTO);
		qac_key *k2 = qac_key_new(hashes[t], key2, QAC_KERNEL_AUTO);
		size_t na = qac_cuts(k, &p, d, n, a, cap), nb = qac_cuts(k2, &p, d, n, b, cap);
		size_t same = 0;
		for (size_t i = 0, j = 0; i < na && j < nb;) {
			if (a[i] == b[j]) {
				same++;
				i++;
				j++;
			} else if (a[i] < b[j]) {
				i++;
			} else {
				j++;
			}
		}
		CHECK(same < na / 20, "%s: two keys share %zu of %zu cuts", qac_hash_name(hashes[t]), same,
		      na);

		/* insert one byte at offset 1000 */
		uint8_t *e = malloc(n + 1);
		memcpy(e, d, 1000);
		e[1000] = 0x5a;
		memcpy(e + 1001, d + 1000, n - 1000);
		nb = qac_cuts(k, &p, e, n + 1, b, cap);
		/* every cut after the first two must reappear, shifted by one */
		size_t moved = 0;
		for (size_t i = 0, j = 0; i < na; i++) {
			while (j < nb && b[j] < a[i] + 1)
				j++;
			if (!(j < nb && b[j] == a[i] + 1))
				moved++;
		}
		CHECK(moved <= 2, "%s: one inserted byte moved %zu cuts", qac_hash_name(hashes[t]), moved);
		free(e);
		qac_key_free(k);
		qac_key_free(k2);
	}
	free(a);
	free(b);
	free(d);
}

/* --- the shared vectors ---------------------------------------------------
 *
 * Fixed keys and fixed inputs; for each, every chunk's end offset and name,
 * under both hashes, with the default parameters. RevFS and qclone each run
 * this file through their own build of the library, so any drift between
 * builds fails loudly. One line per chunk:
 *   <hash> <key#> <input#> <end> <blake3 name>
 * and a line "<hash> <key#> <input#> chunks <count>" before each set. */

static void vector_key(int i, uint8_t key[32])
{
	if (i == 0) {
		for (int j = 0; j < 32; j++)
			key[j] = (uint8_t)j;
	} else {
		static const char s[] = "qachunk shared vector key 1";
		qac_name(s, sizeof s - 1, key);
	}
}

static size_t vector_input(int i, uint8_t **out)
{
	/* 0: empty. 1: one byte. 2: min+1 bytes of 0..250 repeating. 3: 3 MiB of
	 * BLAKE3 output from the seed "qachunk shared vector input" with a 300
	 * KiB run of zeros in the middle (forced cuts at max). */
	static const size_t lens[] = {0, 1, 16385, 3 << 20};
	size_t n = lens[i];
	uint8_t *d = malloc(n ? n : 1);
	if (i == 1)
		d[0] = 0x42;
	if (i == 2)
		for (size_t j = 0; j < n; j++)
			d[j] = (uint8_t)(j % 251);
	if (i == 3) {
		static const char s[] = "qachunk shared vector input";
		blake3_hasher h;
		blake3_hasher_init(&h);
		blake3_hasher_update(&h, s, sizeof s - 1);
		blake3_hasher_finalize(&h, d, n);
		memset(d + (1 << 20), 0, 300 << 10);
	}
	*out = d;
	return n;
}

static void write_vectors(FILE *f)
{
	qac_params p = qac_params_default();
	fprintf(f, "# qachunk shared vectors, format 1: default parameters (min %u, normal %u,"
	           " max %u, mask_s %016" PRIx64 ", mask_l %016" PRIx64 ")\n",
	        p.min, p.normal, p.max, p.mask_s, p.mask_l);
	fprintf(f, "# <hash> <key#> <input#> <end offset> <BLAKE3-256 of the chunk>\n");
	for (int t = 0; t < 2; t++)
		for (int ki = 0; ki < 2; ki++) {
			uint8_t key[32];
			vector_key(ki, key);
			qac_key *k = qac_key_new(hashes[t], key, QAC_KERNEL_AUTO);
			for (int ii = 0; ii < 4; ii++) {
				uint8_t *d;
				size_t n = vector_input(ii, &d);
				uint64_t ends[256];
				size_t nc = qac_cuts(k, &p, d, n, ends, 256);
				fprintf(f, "%s %d %d chunks %zu\n", qac_hash_name(hashes[t]), ki, ii, nc);
				uint64_t prev = 0;
				for (size_t c = 0; c < nc && c < 256; c++) {
					uint8_t name[32];
					char hx[65];
					qac_name(d + prev, ends[c] - prev, name);
					hex(name, 32, hx);
					fprintf(f, "%s %d %d %" PRIu64 " %s\n", qac_hash_name(hashes[t]), ki, ii,
					        ends[c], hx);
					prev = ends[c];
				}
				free(d);
			}
			qac_key_free(k);
		}
}

static void test_vectors(const char *path)
{
	FILE *f = fopen(path, "r");
	CHECK(f != NULL, "open %s", path);
	if (f == NULL)
		return;
	char *want = NULL, *got = NULL;
	size_t wn = 0, gn = 0;
	FILE *w = open_memstream(&want, &wn);
	int ch;
	while ((ch = fgetc(f)) != EOF)
		fputc(ch, w);
	fclose(f);
	fclose(w);
	FILE *g = open_memstream(&got, &gn);
	write_vectors(g);
	fclose(g);
	CHECK(wn == gn && memcmp(want, got, wn) == 0, "shared vectors differ from %s", path);
	free(want);
	free(got);
}

int main(int argc, char **argv)
{
	if (argc == 2 && strcmp(argv[1], "--write-vectors") == 0) {
		write_vectors(stdout);
		return 0;
	}
	const char *vectors = NULL, *b3 = "tests/vectors/blake3_test_vectors.json";
	for (int i = 1; i + 1 < argc; i++) {
		if (strcmp(argv[i], "--vectors") == 0)
			vectors = argv[++i];
		else if (strcmp(argv[i], "--blake3") == 0)
			b3 = argv[++i];
	}
	uint8_t key[32] = {0};
	qac_key *k = qac_key_new(QAC_GOLDILOCKS, key, QAC_KERNEL_AUTO);
	printf("qachunk %s, kernel %s\n", QAC_VERSION, qac_key_kernel(k));
	qac_key_free(k);

	printf("aes\n");
	test_aes();
	printf("blake3\n");
	test_blake3(b3);
	printf("digests\n");
	test_digests();
	printf("scan kernels against the reference\n");
	test_scan();
	printf("framing and streaming against the reference\n");
	test_framing();
	printf("distribution\n");
	test_distribution();
	printf("keys and one-byte shift\n");
	test_keys_and_shift();
	if (vectors) {
		printf("shared vectors\n");
		test_vectors(vectors);
	}
	if (failures) {
		printf("%d FAILED\n", failures);
		return 1;
	}
	printf("all passed\n");
	return 0;
}
