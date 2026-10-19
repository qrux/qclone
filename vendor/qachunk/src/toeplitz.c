/* toeplitz.c: Chk-PHTE with a Toeplitz universal hash. The digest of the
 * window is sum_j x^(63-j) * T[b_j] in GF(2)[x] mod P (the oldest byte at
 * x^63), P = x^64 + x^4 + x^3 + x + 1 public, T a secret table of 256
 * uniform 64-bit values; one byte's step is d' = d*x + x^64*T[out] + T[in].
 * Collision probability 2^-64. Every table index is a plaintext byte, so no
 * load waits on the digest chain (the shape of Borg 2.0's
 * toeplitz_aes_impl.c, BSD-3-Clause). */
#include "hw.h"

#include <stdlib.h>

#define TP_PLO 0x1BULL /* P without its x^64 term */

static inline uint64_t tp_mulx(uint64_t d)
{
	return (d << 1) ^ (((uint64_t)((int64_t)d >> 63)) & TP_PLO);
}

static inline uint64_t tp_mulx2(uint64_t d)
{
	return (d << 2) ^ (((uint64_t)((int64_t)d >> 63)) & (TP_PLO << 1)) ^
	       (((uint64_t)((int64_t)(d << 1) >> 63)) & TP_PLO);
}

/* t0 = T, t1 = x*T, t2 = x^64*T, t3 = x^65*T (mod P). */
static inline uint64_t tp_roll(const qac_key *k, uint64_t d, uint8_t o, uint8_t i)
{
	return tp_mulx(d) ^ k->t2[o] ^ k->t0[i];
}

static inline uint64_t tp_roll2(const qac_key *k, uint64_t d, uint8_t o0, uint8_t o1, uint8_t i0,
                                uint8_t i1)
{
	return tp_mulx2(d) ^ k->t3[o0] ^ k->t2[o1] ^ k->t1[i0] ^ k->t0[i1];
}

static inline uint64_t tp_digest64(const qac_key *k, const uint8_t *q)
{
	uint64_t d = 0;
	for (int j = 0; j < QAC_WINDOW; j++)
		d = tp_mulx(d) ^ k->t0[q[j]];
	return d;
}

#define SC(name) tp_##name
#define ROLL tp_roll
#define ROLL2 tp_roll2
#define DIGEST64 tp_digest64
#include "scan_template.h"

int qac_toeplitz_setup(qac_key *k, const uint8_t key[QAC_KEY_BYTES], qac_kernel kernel)
{
	/* Borg's frozen order: 16 bytes of AES key, then T as 2048 bytes, 256
	 * little-endian values. */
	enum { N = 16 + 8 * 256 };
	uint8_t *ks = malloc(N);
	if (ks == NULL)
		return 0;
	qac_aes256_ctr_keystream(key, ks, N);
	qac_aes128_expand(ks, k->rk);
	for (int b = 0; b < 256; b++) {
		uint64_t t = qac_load_le64(ks + 16 + 8 * b), x = t;
		k->t0[b] = t;
		k->t1[b] = tp_mulx(t);
		for (int j = 0; j < 64; j++)
			x = tp_mulx(x);
		k->t2[b] = x;
		k->t3[b] = tp_mulx(x);
	}
	memset(ks, 0, N);
	free(ks);
	k->k1 = k->k2 = 0;
	return tp_pick(k, kernel);
}
