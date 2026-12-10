/* hashrec.h: the treeflow.ai file record (spec qclone-9.1 W2, D8 and D11 as
 * Q re-ruled on December 10th, 2026): a file's keyed hash, kept in its
 * extended attribute user.ai.treeflow.file.hmac-sha256, which every
 * treeflow.ai tool holding the file key can read, check and write.
 *
 * Keys. The 32-byte file key (key.h) is never used directly. Three values
 * are derived from it with HKDF-SHA256 (RFC 5869, no salt, one block each):
 *
 *   key id       8 bytes,  info "ai.treeflow key id"
 *   content key  32 bytes, info "ai.treeflow file record v1 content"
 *   record key   32 bytes, info "ai.treeflow file record v1 record"
 *
 * The value. 97 bytes, integers little-endian:
 *
 *   0     1   version, 1
 *   1     8   the key id
 *   9     8   size (bytes)
 *   17    8   modification time (ns since 1970, signed)
 *   25    8   hash time (ns since 1970, signed): the system clock when the
 *             read began (call 6)
 *   33    32  the content tag: HMAC-SHA256(content key, the whole file)
 *   65    32  the record tag: HMAC-SHA256(record key, bytes 0 to 64)
 *
 * The content tag depends on the bytes alone, so two files with the same
 * bytes have the same tag whatever their names, times or sizes on disk
 * (D2): it's what matches. The record tag binds the size, the times and the
 * content tag together under the key, so none of them can be edited, or
 * damaged, without the record failing its check (call 3: "include a
 * timestamp of the hash").
 *
 * Fresh (D11): the value parses, its key id is this key's, its record tag
 * checks, its size and modification time are the file's now, and its hash
 * time is later than the file's modification time. A fresh record is taken
 * as the file's hash without reading the file. */
#ifndef QCLONE_HASHREC_H
#define QCLONE_HASHREC_H

#include "base/base.h"

#define HASHREC_ATTR "user.ai.treeflow.file.hmac-sha256"
#define HASHREC_VERSION 1
#define HASHREC_LEN 97
#define HASHREC_ID_LEN 8
#define HASHREC_TAG_LEN 32

/* hashrec_keys is what's derived from the file key; wipe it with
 * hashrec_keys_wipe. */
typedef struct {
	uint8_t id[HASHREC_ID_LEN];
	uint8_t content[32];
	uint8_t record[32];
} hashrec_keys;

/* hashrec_derive derives the three values from the 32-byte file key. */
void hashrec_derive(const uint8_t key[32], hashrec_keys *out);
void hashrec_keys_wipe(hashrec_keys *k);

/* hashrec_hkdf is HKDF-SHA256 (RFC 5869) with up to 32 bytes of output (one
 * block): salt may be NULL (then 32 zero bytes). Exposed for its test
 * vectors. */
void hashrec_hkdf(const uint8_t *salt, size_t nsalt, const uint8_t *ikm, size_t nikm, const uint8_t *info,
                  size_t ninfo, uint8_t *out, size_t nout);

/* hashrec_hmac is HMAC-SHA256 in one call. */
void hashrec_hmac(const uint8_t *key, size_t nkey, const void *p, size_t n, uint8_t out[32]);

/* hashrec_stream is a content tag being made, a file's bytes in order. */
typedef struct hashrec_stream hashrec_stream;
hashrec_stream *hashrec_stream_new(const hashrec_keys *k);
void hashrec_stream_update(hashrec_stream *h, const void *p, size_t n);
/* hashrec_stream_final writes the tag and frees h (it's wiped first). */
void hashrec_stream_final(hashrec_stream *h, uint8_t tag[HASHREC_TAG_LEN]);
void hashrec_stream_free(hashrec_stream *h); /* without a tag; NULL-safe */

/* hashrec is one record, parsed. */
typedef struct {
	int version;
	uint8_t id[HASHREC_ID_LEN];
	int64_t size, mtime, hashed;
	uint8_t content[HASHREC_TAG_LEN];
} hashrec;

/* hashrec_encode is r's value under k (its id is k's, whatever r->id is). */
void hashrec_encode(const hashrec_keys *k, const hashrec *r, uint8_t out[HASHREC_LEN]);

/* What a value is, to a key. */
typedef enum {
	HASHREC_OK,        /* well formed, this key's, and its tag checks */
	HASHREC_MALFORMED, /* not a record this code can read (length or version) */
	HASHREC_OTHER_KEY, /* well formed, under another key */
	HASHREC_BAD_TAG,   /* this key's id, and the tag doesn't check: damaged or edited */
} hashrec_check;

/* hashrec_decode parses and checks a value; *out is filled for
 * HASHREC_OK only. */
hashrec_check hashrec_decode(const hashrec_keys *k, const uint8_t *v, size_t n, hashrec *out);

/* hashrec_fresh: r (HASHREC_OK) vouches for a file of this size and
 * modification time (D11). */
bool hashrec_fresh(const hashrec *r, int64_t size, int64_t mtime);

/* hashrec_check_word is a check result in a word or two, for the error
 * file and the summary. */
const char *hashrec_check_word(hashrec_check c);

#endif
