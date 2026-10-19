/* goldilocks.c: Chk-PHTE with the paper's universal hash, a polynomial over
 * GF(p), p = 2^64 - 2^32 + 1, evaluated at a secret point K. Over the 64-byte
 * window the digest is sum b_j * K^(63-j) (the oldest byte at K^63), so one
 * byte's step is d' = d*K - out*K^64 + in. Two windows collide with
 * probability at most 63/p over the choice of K.
 *
 * The digest goes to AES verbatim, so it must always be the canonical
 * representative (< p): a different representative of the same element
 * would change the cuts. The field arithmetic is Borg 2.0's
 * (goldilocks_aes_impl.c, BSD-3-Clause): branchless, with the multiply
 * allowed to hand on a merely reduced value because the add after it
 * canonicalizes. */
#include "hw.h"

#include <stdlib.h>

#define GL_P 0xFFFFFFFF00000001ULL
#define GL_EPS 0xFFFFFFFFULL /* 2^64 mod p */

static inline uint64_t gl_add(uint64_t a, uint64_t b)
{
	uint64_t s, u;
	unsigned char carry = __builtin_add_overflow(a, b, &s);
	s += ((uint64_t)0 - (uint64_t)carry) & GL_EPS; /* cannot carry again */
	return __builtin_sub_overflow(s, GL_P, &u) ? s : u;
}

/* a*b, reduced below 2^64 but not necessarily below p: with the product
 * lo + hi*2^64 and hi = hh*2^32 + hl, 2^64 = eps and 2^96 = -1 give
 * lo - hh + hl*eps. */
static inline uint64_t gl_mul_lazy(uint64_t a, uint64_t b)
{
	__uint128_t t = (__uint128_t)a * b;
	uint64_t lo = (uint64_t)t, hi = (uint64_t)(t >> 64);
	uint64_t hh = hi >> 32, hl = hi & GL_EPS, t0, r;
	unsigned char borrow = __builtin_sub_overflow(lo, hh, &t0);
	t0 -= ((uint64_t)0 - (uint64_t)borrow) & GL_EPS;
	unsigned char carry = __builtin_add_overflow(t0, hl * GL_EPS, &r);
	r += ((uint64_t)0 - (uint64_t)carry) & GL_EPS;
	return r;
}

static inline uint64_t gl_mul(uint64_t a, uint64_t b)
{
	uint64_t r = gl_mul_lazy(a, b), u;
	return __builtin_sub_overflow(r, GL_P, &u) ? r : u;
}

static inline uint64_t gl_pow(uint64_t a, unsigned e)
{
	uint64_t r = 1;
	while (e) {
		if (e & 1)
			r = gl_mul(r, a);
		a = gl_mul(a, a);
		e >>= 1;
	}
	return r;
}

/* t0[b] = -b*K^64, t1[b] = -b*K^65, t2[b] = b*K (all mod p). */
static inline uint64_t gl_roll(const qac_key *k, uint64_t d, uint8_t o, uint8_t i)
{
	uint64_t delta = gl_add(k->t0[o], i);
	return gl_add(gl_mul_lazy(d, k->k1), delta);
}

/* Two steps at once: d' = d*K^2 - o0*K^65 - o1*K^64 + i0*K + i1. */
static inline uint64_t gl_roll2(const qac_key *k, uint64_t d, uint8_t o0, uint8_t o1, uint8_t i0,
                                uint8_t i1)
{
	uint64_t delta = gl_add(gl_add(k->t1[o0], k->t0[o1]), gl_add(k->t2[i0], i1));
	return gl_add(gl_mul_lazy(d, k->k2), delta);
}

static inline uint64_t gl_digest64(const qac_key *k, const uint8_t *q)
{
	uint64_t d = 0;
	for (int j = 0; j < QAC_WINDOW; j++)
		d = gl_add(gl_mul(d, k->k1), q[j]);
	return d;
}

#define SC(name) gl_##name
#define ROLL gl_roll
#define ROLL2 gl_roll2
#define DIGEST64 gl_digest64
#include "scan_template.h"

int qac_goldilocks_setup(qac_key *k, const uint8_t key[QAC_KEY_BYTES], qac_kernel kernel)
{
	/* Borg's frozen order: 16 bytes of AES key, then 8 bytes at a time
	 * (little-endian) until one is below p. A candidate is rejected with
	 * probability about 2^-32, so 64 bytes of keystream is plenty; more is
	 * drawn if ever needed. */
	size_t have = 16 + 8 * 6;
	uint8_t *ks = malloc(have);
	if (ks == NULL)
		return 0;
	qac_aes256_ctr_keystream(key, ks, have);
	qac_aes128_expand(ks, k->rk);
	uint64_t K = 0;
	for (size_t off = 16;; off += 8) {
		if (off + 8 > have) {
			uint8_t *more = realloc(ks, have * 2);
			if (more == NULL) {
				memset(ks, 0, have);
				free(ks);
				return 0;
			}
			ks = more;
			have *= 2;
			qac_aes256_ctr_keystream(key, ks, have);
		}
		K = qac_load_le64(ks + off);
		if (K < GL_P)
			break;
	}
	memset(ks, 0, have);
	free(ks);

	uint64_t k64 = gl_pow(K, 64), k65 = gl_mul(k64, K);
	for (unsigned b = 0; b < 256; b++) {
		uint64_t m64 = gl_mul(b, k64), m65 = gl_mul(b, k65);
		k->t0[b] = m64 ? GL_P - m64 : 0;
		k->t1[b] = m65 ? GL_P - m65 : 0;
		k->t2[b] = gl_mul(b, K);
		k->t3[b] = 0;
	}
	k->k1 = K;
	k->k2 = gl_mul(K, K);
	return gl_pick(k, kernel);
}
