/* scan_template.h: the scan loops, once per universal hash.
 *
 * Included by goldilocks.c and toeplitz.c after they define:
 *   SC(name)       the hash's prefix on each function this defines
 *   ROLL(k, d, o, i)              digest advanced one byte (o leaves, i enters)
 *   ROLL2(k, d, o0, o1, i0, i1)   digest advanced two bytes, the same as ROLL twice
 *   DIGEST64(k, q)                digest of the 64 bytes at q
 *
 * Every path tests the same positions with the same AES and returns the same
 * answer. The hardware paths follow the shape of Borg 2.0's phte_scan.h
 * (borgbackup, BSD-3-Clause): two rolling lanes (even and odd positions) that
 * step two bytes at a time, so the two multiply or shift chains overlap, and
 * eight AES blocks in flight at once, so the cipher hides behind the rolling.
 */

/* Portable: one position at a time, plain C AES. */
static int64_t SC(scan_portable)(const qac_key *k, const uint8_t *p, size_t n, uint64_t *digest,
                                 uint64_t mask)
{
	uint64_t d = *digest;
	uint8_t in[16] = {0}, out[16];
	for (size_t i = 0; i < n; i++) {
		d = ROLL(k, d, p[(ptrdiff_t)i - 64], p[i]);
		qac_store_le64(in, d);
		qac_aes128_block(k->rk, in, out);
		if ((qac_load_le64(out) & mask) == 0)
			return (int64_t)i;
	}
	*digest = d;
	return -1;
}

/* The tail of a hardware scan, and short scans: single steps, with enc(d)
 * giving the cut word. */
#define SC_TAIL(ENC1)                                                             \
	while (i < n) {                                                              \
		d = ROLL(k, d, p[(ptrdiff_t)i - 64], p[i]);                              \
		if ((ENC1(d) & mask) == 0)                                               \
			return (int64_t)i;                                                   \
		i++;                                                                     \
	}                                                                            \
	*digest = d;                                                                 \
	return -1;

/* The eight digests of one group: entering at position i, db is the digest at
 * i and da at i+1; leaving, db is at i+8 and da at i+9 (bytes up to p[i+9]
 * are read, hence the i + 10 <= n bound on the loops). */
#define SC_GROUP(dg)                                                                    \
	dg[0] = db;                                                                       \
	dg[1] = da;                                                                       \
	db = ROLL2(k, db, qo[i + 1], qo[i + 2], p[i + 1], p[i + 2]); dg[2] = db;         \
	da = ROLL2(k, da, qo[i + 2], qo[i + 3], p[i + 2], p[i + 3]); dg[3] = da;         \
	db = ROLL2(k, db, qo[i + 3], qo[i + 4], p[i + 3], p[i + 4]); dg[4] = db;         \
	da = ROLL2(k, da, qo[i + 4], qo[i + 5], p[i + 4], p[i + 5]); dg[5] = da;         \
	db = ROLL2(k, db, qo[i + 5], qo[i + 6], p[i + 5], p[i + 6]); dg[6] = db;         \
	da = ROLL2(k, da, qo[i + 6], qo[i + 7], p[i + 6], p[i + 7]); dg[7] = da;         \
	db = ROLL2(k, db, qo[i + 7], qo[i + 8], p[i + 7], p[i + 8]);                     \
	da = ROLL2(k, da, qo[i + 8], qo[i + 9], p[i + 8], p[i + 9]);

#if defined(QAC_ARM64)

QAC_HW_TARGET static inline uint64_t SC(enc1_arm)(const uint8x16_t *rk, uint64_t d)
{
	uint8x16_t b = vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(d), vcreate_u64(0)));
	for (int r = 0; r < 9; r++)
		b = vaesmcq_u8(vaeseq_u8(b, rk[r]));
	b = veorq_u8(vaeseq_u8(b, rk[9]), rk[10]);
	return vgetq_lane_u64(vreinterpretq_u64_u8(b), 0);
}

QAC_HW_TARGET static int64_t SC(scan_hw)(const qac_key *k, const uint8_t *p, size_t n,
                                         uint64_t *digest, uint64_t mask)
{
	uint8x16_t rk[11];
	for (int j = 0; j < 11; j++)
		rk[j] = vld1q_u8(k->rk[j]);
	const uint8_t *qo = p - 64;
	uint64_t d = *digest;
	size_t i = 0;
	if (n >= 10) {
		const uint64x2_t maskv = vdupq_n_u64(mask);
		uint64_t db = ROLL(k, d, qo[0], p[0]);
		uint64_t da = ROLL2(k, d, qo[0], qo[1], p[0], p[1]);
		for (; i + 10 <= n; i += 8) {
			uint64_t dg[8];
			SC_GROUP(dg)
			uint8x16_t b[8];
			for (int j = 0; j < 8; j++)
				b[j] = vreinterpretq_u8_u64(vcombine_u64(vcreate_u64(dg[j]), vcreate_u64(0)));
			for (int r = 0; r < 9; r++)
				for (int j = 0; j < 8; j++)
					b[j] = vaesmcq_u8(vaeseq_u8(b[j], rk[r]));
			for (int j = 0; j < 8; j++)
				b[j] = veorq_u8(vaeseq_u8(b[j], rk[9]), rk[10]);
			/* The low halves (the cut words) of pairs of blocks, masked and
			 * compared with zero without leaving the vector registers. */
			uint64x2_t h01 = vuzp1q_u64(vreinterpretq_u64_u8(b[0]), vreinterpretq_u64_u8(b[1]));
			uint64x2_t h23 = vuzp1q_u64(vreinterpretq_u64_u8(b[2]), vreinterpretq_u64_u8(b[3]));
			uint64x2_t h45 = vuzp1q_u64(vreinterpretq_u64_u8(b[4]), vreinterpretq_u64_u8(b[5]));
			uint64x2_t h67 = vuzp1q_u64(vreinterpretq_u64_u8(b[6]), vreinterpretq_u64_u8(b[7]));
			uint64x2_t any = vorrq_u64(vorrq_u64(vceqzq_u64(vandq_u64(h01, maskv)),
			                                     vceqzq_u64(vandq_u64(h23, maskv))),
			                           vorrq_u64(vceqzq_u64(vandq_u64(h45, maskv)),
			                                     vceqzq_u64(vandq_u64(h67, maskv))));
			if (vmaxvq_u32(vreinterpretq_u32_u64(any)) != 0) {
				for (int j = 0; j < 8; j++)
					if ((vgetq_lane_u64(vreinterpretq_u64_u8(b[j]), 0) & mask) == 0)
						return (int64_t)(i + (size_t)j);
			}
		}
		/* db is the digest at i; test it, then single steps from there. */
		d = db;
		if ((SC(enc1_arm)(rk, d) & mask) == 0)
			return (int64_t)i;
		i++;
	}
#define SC_ENC1(x) SC(enc1_arm)(rk, x)
	SC_TAIL(SC_ENC1)
#undef SC_ENC1
}

#elif defined(QAC_X86)

QAC_HW_TARGET static inline uint64_t SC(enc1_ni)(const __m128i *rk, uint64_t d)
{
	__m128i b = _mm_xor_si128(_mm_set_epi64x(0, (long long)d), rk[0]);
	for (int r = 1; r < 10; r++)
		b = _mm_aesenc_si128(b, rk[r]);
	b = _mm_aesenclast_si128(b, rk[10]);
	return (uint64_t)_mm_cvtsi128_si64(b);
}

QAC_HW_TARGET static int64_t SC(scan_hw)(const qac_key *k, const uint8_t *p, size_t n,
                                         uint64_t *digest, uint64_t mask)
{
	__m128i rk[11];
	for (int j = 0; j < 11; j++)
		rk[j] = _mm_loadu_si128((const __m128i *)k->rk[j]);
	const uint8_t *qo = p - 64;
	uint64_t d = *digest;
	size_t i = 0;
	if (n >= 10) {
		uint64_t db = ROLL(k, d, qo[0], p[0]);
		uint64_t da = ROLL2(k, d, qo[0], qo[1], p[0], p[1]);
		for (; i + 10 <= n; i += 8) {
			uint64_t dg[8];
			SC_GROUP(dg)
			__m128i b[8];
			for (int j = 0; j < 8; j++)
				b[j] = _mm_xor_si128(_mm_set_epi64x(0, (long long)dg[j]), rk[0]);
			for (int r = 1; r < 10; r++)
				for (int j = 0; j < 8; j++)
					b[j] = _mm_aesenc_si128(b[j], rk[r]);
			for (int j = 0; j < 8; j++) {
				b[j] = _mm_aesenclast_si128(b[j], rk[10]);
				if (((uint64_t)_mm_cvtsi128_si64(b[j]) & mask) == 0)
					return (int64_t)(i + (size_t)j);
			}
		}
		d = db;
		if ((SC(enc1_ni)(rk, d) & mask) == 0)
			return (int64_t)i;
		i++;
	}
#define SC_ENC1(x) SC(enc1_ni)(rk, x)
	SC_TAIL(SC_ENC1)
#undef SC_ENC1
}

#endif

static uint64_t SC(digest64_fn)(const qac_key *k, const uint8_t *q) { return DIGEST64(k, q); }

/* Picks the scan for the kernel asked for; 0 if this CPU can't run it. */
static int SC(pick)(qac_key *k, qac_kernel kernel)
{
	k->digest64 = SC(digest64_fn);
#if defined(QAC_ARM64) || defined(QAC_X86)
	if (kernel != QAC_KERNEL_PORTABLE && qac_hw_available()) {
		k->scan = SC(scan_hw);
		k->kernel = QAC_HW_NAME;
		return 1;
	}
#endif
	if (kernel == QAC_KERNEL_HW)
		return 0;
	k->scan = SC(scan_portable);
	k->kernel = "portable";
	return 1;
}
