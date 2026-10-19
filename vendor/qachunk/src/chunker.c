/* chunker.c: keys, framing, and the streaming chunker.
 *
 * The framing is Borg 2.0's (chunkers/base.pyx, ChunkerBase.process):
 *   - offsets 0 to min-1 of a chunk are never tested;
 *   - the digest is warmed up over the 64 bytes before offset min, and
 *     offset min is the first one tested (its window is offsets min-63..min);
 *   - a pass at offset i cuts right after it: the chunk is i+1 bytes;
 *   - offsets below normal are tested with mask_s, the rest with mask_l;
 *   - a chunk that reaches max bytes untested-out is cut there;
 *   - whatever is left at the end of the file is the last chunk.
 * Streaming adds only bookkeeping: the 64 bytes before the current buffer
 * are kept in hist, so a window can reach back across buffers.
 */
#include "internal.h"

#include <stdlib.h>

#if defined(__APPLE__)
#include <stdlib.h> /* arc4random_buf */
#elif defined(__linux__)
#include <sys/auxv.h>
#include <sys/random.h>
#ifndef HWCAP_AES
#define HWCAP_AES (1 << 3)
#endif
#endif

#include "blake3.h"

#if defined(QAC_X86)
#include <cpuid.h>
#endif

int qac_hw_available(void)
{
#if defined(QAC_ARM64)
#if defined(__APPLE__)
	return 1; /* every Apple Silicon CPU has the crypto extension */
#elif defined(__linux__)
	return (getauxval(AT_HWCAP) & HWCAP_AES) != 0;
#elif defined(__ARM_FEATURE_AES)
	return 1;
#else
	return 0;
#endif
#elif defined(QAC_X86)
	/* CPUID leaf 1, ECX: bit 25 AES, bit 19 SSE4.1. Asked directly rather than
	 * through __builtin_cpu_supports, whose runtime support not every
	 * toolchain links in. */
	unsigned a, b, c, d;
	if (!__get_cpuid(1, &a, &b, &c, &d))
		return 0;
	return (c >> 25 & 1) && (c >> 19 & 1);
#else
	return 0;
#endif
}

uint64_t qac_mask_low(int bits)
{
	if (bits <= 0)
		return 0;
	if (bits >= 64)
		return ~0ULL;
	return (1ULL << bits) - 1;
}

int qac_params_make(qac_params *p, int min_exp, int max_exp, int mask_bits, int nc,
                    uint32_t normal)
{
	if (min_exp < 6 || max_exp > 30 || min_exp >= max_exp)
		return -1; /* the window needs 64 bytes of chunk before the first test */
	if (nc < 0 || mask_bits - nc < 1 || mask_bits + nc > 48)
		return -1;
	p->min = 1u << min_exp;
	p->max = 1u << max_exp;
	if (nc) {
		p->mask_s = qac_mask_low(mask_bits + nc);
		p->mask_l = qac_mask_low(mask_bits - nc);
		p->normal = normal ? normal : (uint32_t)((1ULL << mask_bits) - (1ULL << (mask_bits - nc)));
	} else {
		p->mask_s = p->mask_l = qac_mask_low(mask_bits);
		p->normal = 0;
	}
	return 0;
}

qac_params qac_params_default(void)
{
	qac_params p;
	qac_params_make(&p, 14, 18, 16, 2, 0);
	return p;
}

const char *qac_hash_name(qac_hash hash)
{
	switch (hash) {
	case QAC_GOLDILOCKS:
		return "goldilocks";
	case QAC_TOEPLITZ:
		return "toeplitz";
	}
	return "unknown";
}

qac_key *qac_key_new(qac_hash hash, const uint8_t key[QAC_KEY_BYTES], qac_kernel kernel)
{
	qac_key *k = calloc(1, sizeof *k);
	if (k == NULL)
		return NULL;
	k->hash = hash;
	int ok = 0;
	if (hash == QAC_GOLDILOCKS)
		ok = qac_goldilocks_setup(k, key, kernel);
	else if (hash == QAC_TOEPLITZ)
		ok = qac_toeplitz_setup(k, key, kernel);
	if (!ok) {
		qac_key_free(k);
		return NULL;
	}
	return k;
}

void qac_key_free(qac_key *k)
{
	if (k == NULL)
		return;
	volatile uint8_t *v = (volatile uint8_t *)k;
	for (size_t i = 0; i < sizeof *k; i++)
		v[i] = 0;
	free(k);
}

const char *qac_key_kernel(const qac_key *k) { return k->kernel; }
qac_hash qac_key_hash(const qac_key *k) { return k->hash; }

void qac_random_key(uint8_t key[QAC_KEY_BYTES])
{
#if defined(__APPLE__)
	arc4random_buf(key, QAC_KEY_BYTES);
#elif defined(__linux__)
	size_t got = 0;
	while (got < QAC_KEY_BYTES) {
		ssize_t n = getrandom(key + got, QAC_KEY_BYTES - got, 0);
		if (n > 0)
			got += (size_t)n;
	}
#else
#error "no system random source"
#endif
}

void qac_chunker_init(qac_chunker *c, const qac_key *k, const qac_params *p)
{
	memset(c, 0, sizeof *c);
	c->k = k;
	c->p = *p;
}

void qac_chunker_reset(qac_chunker *c)
{
	c->pending = 0;
	c->digest = 0;
	c->hist_len = 0;
}

/* The 64 bytes just before b[pos], from hist and b. */
static void before(const qac_chunker *c, const uint8_t *b, size_t pos, uint8_t out[QAC_WINDOW])
{
	if (pos >= QAC_WINDOW) {
		memcpy(out, b + pos - QAC_WINDOW, QAC_WINDOW);
		return;
	}
	size_t from_hist = QAC_WINDOW - pos;
	memcpy(out, c->hist + QAC_WINDOW - from_hist, from_hist);
	memcpy(out + from_hist, b, pos);
}

static void keep_tail(qac_chunker *c, const uint8_t *b, size_t n)
{
	if (n >= QAC_WINDOW) {
		memcpy(c->hist, b + n - QAC_WINDOW, QAC_WINDOW);
	} else {
		memmove(c->hist, c->hist + n, QAC_WINDOW - n);
		memcpy(c->hist + QAC_WINDOW - n, b, n);
	}
	c->hist_len = c->hist_len + n >= QAC_WINDOW ? QAC_WINDOW : c->hist_len + (uint32_t)n;
}

static ptrdiff_t cut(qac_chunker *c, size_t at, int how, int *howp)
{
	c->pending = 0;
	c->hist_len = 0;
	if (howp)
		*howp = how;
	return (ptrdiff_t)at;
}

ptrdiff_t qac_next(qac_chunker *c, const uint8_t *b, size_t n, int *how)
{
	const qac_params *p = &c->p;
	const uint64_t start = c->pending; /* chunk offset of b[0] */
	size_t pos = 0;

	if (start < p->min) {
		uint64_t skip = p->min - start;
		if (skip > n) {
			keep_tail(c, b, n);
			c->pending += n;
			return -1;
		}
		pos = (size_t)skip;
		uint8_t w[QAC_WINDOW];
		before(c, b, pos, w);
		c->digest = c->k->digest64(c->k, w);
	}

	while (pos < n) {
		uint64_t off = start + pos;
		uint64_t mask = p->mask_l;
		size_t lim = n;
		if (off < p->normal) {
			mask = p->mask_s;
			if (p->normal - off < lim - pos)
				lim = pos + (size_t)(p->normal - off);
		}
		if (p->max - off < lim - pos)
			lim = pos + (size_t)(p->max - off);
		size_t span = lim - pos;
		int64_t r;
		if (pos < QAC_WINDOW) {
			/* The window still reaches back before b: scan a copy that has
			 * the 64 bytes before b[pos] in front. */
			uint8_t tmp[2 * QAC_WINDOW];
			size_t m = QAC_WINDOW - pos < span ? QAC_WINDOW - pos : span;
			before(c, b, pos, tmp);
			memcpy(tmp + QAC_WINDOW, b + pos, m);
			span = m;
			r = c->k->scan(c->k, tmp + QAC_WINDOW, span, &c->digest, mask);
		} else {
			r = c->k->scan(c->k, b + pos, span, &c->digest, mask);
		}
		if (r >= 0)
			return cut(c, pos + (size_t)r + 1, QAC_CUT_TEST, how);
		pos += span;
		if (start + pos == p->max)
			return cut(c, pos, QAC_CUT_MAX, how);
	}
	keep_tail(c, b, n);
	c->pending += n;
	return -1;
}

size_t qac_cuts(const qac_key *k, const qac_params *p, const uint8_t *data, size_t n,
                uint64_t *ends, size_t cap)
{
	qac_chunker c;
	qac_chunker_init(&c, k, p);
	size_t off = 0, count = 0;
	for (;;) {
		ptrdiff_t r = qac_next(&c, data + off, n - off, NULL);
		if (r < 0)
			break;
		off += (size_t)r;
		if (count < cap)
			ends[count] = off;
		count++;
	}
	if (qac_pending(&c) > 0) {
		if (count < cap)
			ends[count] = n;
		count++;
	}
	return count;
}

size_t qac_scan_all(const qac_key *k, const uint8_t *data, size_t n, uint64_t mask,
                    uint64_t *pos, size_t cap)
{
	size_t count = 0;
	if (n <= QAC_WINDOW)
		return 0;
	uint64_t d = k->digest64(k, data); /* the digest at position 63 */
	size_t at = QAC_WINDOW;
	while (at < n) {
		int64_t r = k->scan(k, data + at, n - at, &d, mask);
		if (r < 0)
			break;
		size_t hit = at + (size_t)r;
		if (count < cap)
			pos[count] = hit;
		count++;
		/* the digest at a pass is unspecified; recompute it */
		d = k->digest64(k, data + hit - (QAC_WINDOW - 1));
		at = hit + 1;
	}
	return count;
}

uint64_t qac_digest64(const qac_key *k, const uint8_t window[QAC_WINDOW])
{
	return k->digest64(k, window);
}

void qac_name(const void *data, size_t n, uint8_t out[QAC_NAME_BYTES])
{
	blake3_hasher h;
	blake3_hasher_init(&h);
	blake3_hasher_update(&h, data, n);
	blake3_hasher_finalize(&h, out, QAC_NAME_BYTES);
}

uint64_t qac_padded_len(uint64_t len) { return len; }
