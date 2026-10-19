/* internal.h: what the library's own files share. */
#ifndef QAC_INTERNAL_H
#define QAC_INTERNAL_H

#include "qachunk.h"

#include <stdint.h>
#include <string.h>

#if defined(__aarch64__) || defined(__arm64__)
#define QAC_ARM64 1
#endif
#if defined(__x86_64__)
#define QAC_X86 1
#endif

/* scan: tests positions 0..n-1 of p (reading the outgoing bytes at p[i-64],
 * which the caller guarantees are there), with *digest on entry the digest at
 * position -1. Returns the first position that passes, or -1 (then *digest
 * is the digest at n-1). At a pass, *digest is left unspecified: the chunker
 * warms up afresh for the next chunk. */
typedef int64_t (*qac_scan_fn)(const qac_key *k, const uint8_t *p, size_t n, uint64_t *digest,
                               uint64_t mask);

struct qac_key {
	qac_hash hash;
	const char *kernel;
	qac_scan_fn scan;
	uint64_t (*digest64)(const qac_key *k, const uint8_t *q);
	uint8_t rk[11][16]; /* AES-128 round keys */
	/* Goldilocks: t0 = -b*K^64, t1 = -b*K^65, t2 = b*K (mod p), k1 = K, k2 = K^2.
	 * Toeplitz:   t0 = T[b], t1 = x*T[b], t2 = x^64*T[b], t3 = x^65*T[b] (mod P). */
	uint64_t t0[256], t1[256], t2[256], t3[256];
	uint64_t k1, k2;
};

static inline void qac_store_le64(uint8_t *b, uint64_t v)
{
	for (int j = 0; j < 8; j++)
		b[j] = (uint8_t)(v >> (8 * j));
}

static inline uint64_t qac_load_le64(const uint8_t *b)
{
	uint64_t v = 0;
	for (int j = 0; j < 8; j++)
		v |= (uint64_t)b[j] << (8 * j);
	return v;
}

/* aes.c */
void qac_aes128_expand(const uint8_t key[16], uint8_t rk[11][16]);
void qac_aes128_block(const uint8_t rk[11][16], const uint8_t in[16], uint8_t out[16]);

/* goldilocks.c, toeplitz.c */
int qac_goldilocks_setup(qac_key *k, const uint8_t key[QAC_KEY_BYTES], qac_kernel kernel);
int qac_toeplitz_setup(qac_key *k, const uint8_t key[QAC_KEY_BYTES], qac_kernel kernel);

/* Whether this CPU has the AES instructions the HW kernels use. */
int qac_hw_available(void);

#endif
