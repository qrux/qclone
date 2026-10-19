/* driver.c: prints the shared vectors (tests/vectors/chunks.txt's format)
 * using Borg 2.0's own Chk-PHTE kernels, so qachunk's cuts can be diffed
 * against an independent implementation.
 *
 * Only the scan kernels are Borg's C (goldilocks_aes_impl.c or
 * toeplitz_aes_impl.c, picked at compile time with -DBORG_GL or -DBORG_TP).
 * The rest is transcribed from Borg's Python and Cython, not taken from
 * qachunk: the key derivation (crypto/low_level.pyx CSPRNG, here with
 * OpenSSL's AES-256-CTR), the table building (_build_tables in
 * goldilocks_aes.pyx and toeplitz_aes.pyx, with Python's big integers
 * replaced by 128-bit arithmetic and a bit loop), and the framing
 * (ChunkerBase.process in base.pyx, over one in-memory buffer). The vector
 * keys and inputs are rebuilt the way test_qachunk.c builds them, with
 * BLAKE3 (checked against its official vectors there). */
#include <openssl/evp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "blake3.h"
#include "phte_kernel.h"
#ifdef BORG_GL
#include "goldilocks_aes_impl.h"
#define HASHNAME "goldilocks"
#else
#include "toeplitz_aes_impl.h"
#define HASHNAME "toeplitz"
#endif

/* CSPRNG(key).random_bytes(n): AES-256-CTR over zeros, zero IV. */
static void csprng(const uint8_t key[32], uint8_t *out, size_t n)
{
	static const uint8_t iv[16];
	uint8_t *zeros = calloc(1, n);
	int len = 0;
	EVP_CIPHER_CTX *c = EVP_CIPHER_CTX_new();
	if (!c || !EVP_EncryptInit_ex(c, EVP_aes_256_ctr(), NULL, key, iv) ||
	    !EVP_EncryptUpdate(c, out, &len, zeros, (int)n) || len != (int)n) {
		fprintf(stderr, "driver: OpenSSL AES-256-CTR failed\n");
		exit(2);
	}
	EVP_CIPHER_CTX_free(c);
	free(zeros);
}

static uint64_t le64(const uint8_t *b)
{
	uint64_t v = 0;
	for (int j = 0; j < 8; j++)
		v |= (uint64_t)b[j] << (8 * j);
	return v;
}

#ifdef BORG_GL
#define P 0xFFFFFFFF00000001ULL
static uint64_t mulmod(uint64_t a, uint64_t b) { return (uint64_t)(((__uint128_t)a * b) % P); }
static uint64_t powmod(uint64_t a, unsigned e)
{
	uint64_t r = 1;
	while (e--)
		r = mulmod(r, a);
	return r;
}
typedef GL_CTX CTX;
static CTX *make(const uint8_t key[32])
{
	uint8_t ks[16 + 8 * 64];
	csprng(key, ks, sizeof ks);
	uint64_t k = 0;
	for (size_t off = 16;; off += 8) {
		if (off + 8 > sizeof ks) {
			fprintf(stderr, "driver: no K\n");
			exit(2);
		}
		k = le64(ks + off);
		if (k < P)
			break;
	}
	uint64_t k64 = powmod(k, 64), k65 = mulmod(k64, k);
	static uint64_t t[3 * 256];
	for (uint64_t b = 0; b < 256; b++) {
		/* (-b * K^64) % p, as Python's % gives it: in 0..p-1 */
		uint64_t m64 = mulmod(b, k64), m65 = mulmod(b, k65);
		t[b] = m64 ? P - m64 : 0;
		t[256 + b] = m65 ? P - m65 : 0;
		t[512 + b] = mulmod(b, k);
	}
	return gl_new(t, k, mulmod(k, k), ks, phte_kernel_default());
}
#define SCAN gl_scan
#define DIGEST64 gl_digest64
#define KIND gl_kind
#else
/* v * x^s mod P in GF(2)[x], one bit at a time (Python's _poly_mod). */
static uint64_t polymod_shift(uint64_t v, int s)
{
	for (int i = 0; i < s; i++) {
		uint64_t top = v >> 63;
		v = (v << 1) ^ (top ? 0x1BULL : 0);
	}
	return v;
}
typedef TP_CTX CTX;
static CTX *make(const uint8_t key[32])
{
	uint8_t ks[16 + 2048];
	csprng(key, ks, sizeof ks);
	static uint64_t t[4 * 256];
	for (int b = 0; b < 256; b++) {
		uint64_t v = le64(ks + 16 + 8 * b);
		t[b] = v;
		t[256 + b] = polymod_shift(v, 1);
		t[512 + b] = polymod_shift(v, 64);
		t[768 + b] = polymod_shift(v, 65);
	}
	return tp_new(t, ks, phte_kernel_default());
}
#define SCAN tp_scan
#define DIGEST64 tp_digest64
#define KIND tp_kind
#endif

/* ChunkerBase.process over data[0..n), whole: min 2^14, max 2^18, 16 mask
 * bits, nc_level 2, Borg's default normal size, low masks. */
static size_t chunkify(CTX *c, const uint8_t *data, size_t n, uint64_t *ends, size_t cap)
{
	const size_t min_size = 1 << 14, max_size = 1 << 18;
	const int bits = 16, nc = 2;
	const uint64_t mask_s = (1ULL << (bits + nc)) - 1, mask_l = (1ULL << (bits - nc)) - 1;
	const size_t normal_size = (1ULL << bits) - (1ULL << (bits - nc));
	size_t last = 0, count = 0;
	while (last < n) {
		size_t remaining = n - last;
		if (remaining > max_size)
			remaining = max_size; /* the buffer holds at most max_size of the chunk */
		size_t position = last, end;
		if (n - last < min_size + 1) {
			end = n;
		} else {
			position += min_size;
			remaining -= min_size;
			uint64_t digest = DIGEST64(c, data + position - 64);
			for (;;) {
				size_t chunk_len = position - last;
				uint64_t mask = chunk_len < normal_size ? mask_s : mask_l;
				if (remaining == 0)
					break; /* end of data, or the chunk reached max_size */
				size_t stop = position + remaining;
				if (chunk_len < normal_size && last + normal_size < stop)
					stop = last + normal_size;
				size_t span = stop - position;
				int64_t r = SCAN(c, data + position, span, &digest, mask);
				if (r == -2) {
					fprintf(stderr, "driver: EVP failed\n");
					exit(2);
				}
				if (r >= 0) {
					position += (size_t)r + 1;
					break;
				}
				position += span;
				remaining -= span;
			}
			end = position;
		}
		if (count < cap)
			ends[count] = end;
		count++;
		last = end;
	}
	return count;
}

static void name(const uint8_t *d, size_t n, char hx[65])
{
	uint8_t out[32];
	blake3_hasher h;
	blake3_hasher_init(&h);
	blake3_hasher_update(&h, d, n);
	blake3_hasher_finalize(&h, out, 32);
	for (int i = 0; i < 32; i++)
		sprintf(hx + 2 * i, "%02x", out[i]);
}

int main(void)
{
	for (int ki = 0; ki < 2; ki++) {
		uint8_t key[32];
		if (ki == 0) {
			for (int j = 0; j < 32; j++)
				key[j] = (uint8_t)j;
		} else {
			static const char s[] = "qachunk shared vector key 1";
			blake3_hasher h;
			blake3_hasher_init(&h);
			blake3_hasher_update(&h, s, sizeof s - 1);
			blake3_hasher_finalize(&h, key, 32);
		}
		CTX *c = make(key);
		if (ki == 0)
			fprintf(stderr, "Borg %s kernel: %s\n", HASHNAME, KIND(c));
		static const size_t lens[] = {0, 1, 16385, 3 << 20};
		for (int ii = 0; ii < 4; ii++) {
			size_t n = lens[ii];
			uint8_t *d = malloc(n ? n : 1);
			if (ii == 1)
				d[0] = 0x42;
			if (ii == 2)
				for (size_t j = 0; j < n; j++)
					d[j] = (uint8_t)(j % 251);
			if (ii == 3) {
				static const char s[] = "qachunk shared vector input";
				blake3_hasher h;
				blake3_hasher_init(&h);
				blake3_hasher_update(&h, s, sizeof s - 1);
				blake3_hasher_finalize(&h, d, n);
				memset(d + (1 << 20), 0, 300 << 10);
			}
			uint64_t ends[256];
			size_t nc = chunkify(c, d, n, ends, 256);
			printf("%s %d %d chunks %zu\n", HASHNAME, ki, ii, nc);
			uint64_t prev = 0;
			for (size_t i = 0; i < nc && i < 256; i++) {
				char hx[65];
				name(d + prev, ends[i] - prev, hx);
				printf("%s %d %d %llu %s\n", HASHNAME, ki, ii, (unsigned long long)ends[i], hx);
				prev = ends[i];
			}
			free(d);
		}
	}
	return 0;
}
