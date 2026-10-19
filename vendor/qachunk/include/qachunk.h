/* qachunk.h: the one chunker and the one chunk hash that RevFS and qclone
 * both link (RevFS v6.1 W4, qclone v8 Behavior 8).
 *
 * Chunking is Chk-PHTE (Truong, Merz, Scarlata, Günther and Paterson,
 * "Breaking and Fixing Content-Defined Chunking", CCS 2025, ePrint 2025/558):
 * a rolling universal hash over the last 64 bytes, AES-128 on its 64-bit
 * digest at every position, and a cut where the low bits of the ciphertext
 * are zero. Two universal hashes sit behind one call, Goldilocks (the paper's
 * polynomial hash) and Toeplitz, until Q picks one (RevFS v6.1 Q17).
 *
 * Every detail that decides where a cut falls follows Borg 2.0's
 * goldilocks-aes and toeplitz-aes chunkers (borgbackup 2.0.0b25), so the
 * cuts can be checked against an independent implementation: the key
 * derivation (AES-256-CTR keystream from the 32-byte key), the AES block
 * (digest little-endian in bytes 0 to 7, zeros after), the cut test (the
 * first 8 ciphertext bytes, little-endian, masked), and the framing (no cut
 * test before the minimum, the cut right after the matching byte, the mask
 * switching at the normal size, a forced cut at the maximum).
 *
 * Chunk names are BLAKE3-256 from the official C library (vendor/blake3),
 * whose header blake3.h is installed beside this one.
 */
#ifndef QACHUNK_H
#define QACHUNK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define QAC_VERSION "1.0.0"
#define QAC_KEY_BYTES 32 /* the one chunker key both secrets come from */
#define QAC_WINDOW 64    /* bytes the rolling hash covers */
#define QAC_NAME_BYTES 32

/* The universal hash under the AES step. */
typedef enum {
	QAC_GOLDILOCKS = 1, /* polynomial hash in GF(2^64 - 2^32 + 1), secret point K */
	QAC_TOEPLITZ = 2,   /* LFSR Toeplitz hash, secret 256-entry table, public x^64+x^4+x^3+x+1 */
} qac_hash;

/* Which AES path runs. Every path cuts identically; AUTO takes the fastest
 * this CPU has. */
typedef enum {
	QAC_KERNEL_AUTO = 0,
	QAC_KERNEL_PORTABLE = 1, /* plain C AES, any CPU */
	QAC_KERNEL_HW = 2,       /* ARMv8 crypto instructions, or AES-NI */
} qac_kernel;

/* Sizes and masks. A chunk cut by the test is min+1 to max bytes long; one
 * forced at the maximum is exactly max; a file's last chunk can be shorter.
 * Offsets in the chunk below normal are tested with mask_s, the rest with
 * mask_l. A cut needs (ciphertext & mask) == 0. */
typedef struct {
	uint32_t min, normal, max;
	uint64_t mask_s, mask_l;
} qac_params;

/* The default: 16 KiB minimum, 256 KiB maximum, 16 mask bits at normalization
 * level 2 (18 bits before the normal size, 14 after), normal size
 * 2^16 - 2^14 = 49152, which Borg's formula picks so the mean lands near
 * 64 KiB. */
qac_params qac_params_default(void);

/* Borg's way of naming the same numbers: min 2^min_exp, max 2^max_exp,
 * mask_bits low bits, normalization level nc (0 = one mask), normal size
 * (0 = Borg's default formula). Returns 0, or -1 if they don't make sense. */
int qac_params_make(qac_params *p, int min_exp, int max_exp, int mask_bits, int nc,
                    uint32_t normal);

/* A mask of the low bits ones. */
uint64_t qac_mask_low(int bits);

/* The derived secrets: AES round keys and the hash's tables. Immutable once
 * made, so any number of threads may share one. */
typedef struct qac_key qac_key;

/* Derives both secrets from key (Borg's order: the 16-byte AES key, then K
 * by rejection, or the 2 KiB Toeplitz table). NULL if out of memory or the
 * hash or kernel is unknown, or the CPU lacks a kernel asked for by name. */
qac_key *qac_key_new(qac_hash hash, const uint8_t key[QAC_KEY_BYTES], qac_kernel kernel);

/* Wipes and frees. NULL is fine. */
void qac_key_free(qac_key *k);

/* "aes-arm64", "aes-ni" or "portable". */
const char *qac_key_kernel(const qac_key *k);
qac_hash qac_key_hash(const qac_key *k);
const char *qac_hash_name(qac_hash hash); /* "goldilocks" or "toeplitz" */

/* Fills key with fresh random bytes from the system (qclone's per-run key,
 * never written anywhere). */
void qac_random_key(uint8_t key[QAC_KEY_BYTES]);

/* How a chunk ended. */
enum { QAC_CUT_TEST = 1, QAC_CUT_MAX = 2, QAC_CUT_END = 3 };

/* One file's chunking state. Feed it the file's bytes in buffers of any
 * size; the cuts don't depend on how the bytes were split. Plain data: put
 * it anywhere, one per file being chunked at a time. */
typedef struct {
	const qac_key *k;
	qac_params p;
	uint64_t pending;   /* bytes in the current, unfinished chunk */
	uint64_t digest;    /* rolling digest at the last position tested */
	uint32_t hist_len;  /* valid bytes in hist */
	uint8_t hist[QAC_WINDOW]; /* the chunk's last bytes fed before this buffer */
} qac_chunker;

void qac_chunker_init(qac_chunker *c, const qac_key *k, const qac_params *p);

/* Starts a new file. */
void qac_chunker_reset(qac_chunker *c);

/* Looks at b[0..n), the file's next bytes. If they finish the current chunk,
 * returns how many of them do (1 to n; the cut falls after b[ret-1]) and sets
 * *how to QAC_CUT_TEST or QAC_CUT_MAX; the next chunk starts at b[ret], so
 * call again on the rest. Otherwise all of b joins the chunk and it returns
 * -1. At the end of the file, a nonzero qac_pending() is the last chunk
 * (QAC_CUT_END). */
ptrdiff_t qac_next(qac_chunker *c, const uint8_t *b, size_t n, int *how);

static inline uint64_t qac_pending(const qac_chunker *c) { return c->pending; }

/* Chunks all of data (one file) and writes each chunk's end offset, the last
 * chunk's included, to ends (which holds at most cap); returns the number of
 * chunks, which may exceed cap (the rest are counted, not written). */
size_t qac_cuts(const qac_key *k, const qac_params *p, const uint8_t *data, size_t n,
                uint64_t *ends, size_t cap);

/* Where the cut test passes in data, with no framing at all: every position
 * i >= 64 whose window data[i-63..i] passes (ciphertext & mask) == 0. Up to
 * cap written; returns the count. For checking the kernels against Borg's. */
size_t qac_scan_all(const qac_key *k, const uint8_t *data, size_t n, uint64_t mask,
                    uint64_t *pos, size_t cap);

/* The rolling digest of one 64-byte window, as the hash defines it. */
uint64_t qac_digest64(const qac_key *k, const uint8_t window[QAC_WINDOW]);

/* The chunk name: unkeyed BLAKE3-256. */
void qac_name(const void *data, size_t n, uint8_t out[QAC_NAME_BYTES]);

/* Padding (RevFS v6.1 W4: a separate call, never part of chunking; its
 * specifics are Q18, open). Until Q18 is settled this returns len unchanged.
 * qclone never pads. */
uint64_t qac_padded_len(uint64_t len);

/* The building blocks, exposed for tests and for anyone checking them. */
void qac_aes128_encrypt_portable(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void qac_aes256_ctr_keystream(const uint8_t key[32], uint8_t *out, size_t n);

#ifdef __cplusplus
}
#endif
#endif
