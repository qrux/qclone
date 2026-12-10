/* hashrec.c: see hashrec.h. HMAC-SHA256 is CommonCrypto's on macOS. Off
 * macOS qclone has no file key (src/key/se_other.c), so nothing here is
 * reached there; it aborts if it ever is. */
#include "hashrec/hashrec.h"

#ifdef __APPLE__
#include <CommonCrypto/CommonHMAC.h>
#endif

static void wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n-- > 0)
		*v++ = 0;
}

#ifdef __APPLE__

void hashrec_hmac(const uint8_t *key, size_t nkey, const void *p, size_t n, uint8_t out[32])
{
	CCHmac(kCCHmacAlgSHA256, key, nkey, p, n, out);
}

struct hashrec_stream {
	CCHmacContext c;
};

hashrec_stream *hashrec_stream_new(const hashrec_keys *k)
{
	hashrec_stream *h = xcalloc(1, sizeof *h);
	CCHmacInit(&h->c, kCCHmacAlgSHA256, k->content, sizeof k->content);
	return h;
}

void hashrec_stream_update(hashrec_stream *h, const void *p, size_t n) { CCHmacUpdate(&h->c, p, n); }

void hashrec_stream_final(hashrec_stream *h, uint8_t tag[HASHREC_TAG_LEN])
{
	CCHmacFinal(&h->c, tag);
	hashrec_stream_free(h);
}

#else

void hashrec_hmac(const uint8_t *key, size_t nkey, const void *p, size_t n, uint8_t out[32])
{
	(void)key, (void)nkey, (void)p, (void)n, (void)out;
	qc_fatal("hash records need CommonCrypto (macOS)");
}

struct hashrec_stream {
	int unused;
};

hashrec_stream *hashrec_stream_new(const hashrec_keys *k)
{
	(void)k;
	qc_fatal("hash records need CommonCrypto (macOS)");
}

void hashrec_stream_update(hashrec_stream *h, const void *p, size_t n) { (void)h, (void)p, (void)n; }

void hashrec_stream_final(hashrec_stream *h, uint8_t tag[HASHREC_TAG_LEN])
{
	(void)tag;
	hashrec_stream_free(h);
}

#endif

void hashrec_stream_free(hashrec_stream *h)
{
	if (h == NULL)
		return;
	wipe(h, sizeof *h);
	free(h);
}

void hashrec_hkdf(const uint8_t *salt, size_t nsalt, const uint8_t *ikm, size_t nikm, const uint8_t *info,
                  size_t ninfo, uint8_t *out, size_t nout)
{
	static const uint8_t zeros[32];
	if (salt == NULL) {
		salt = zeros;
		nsalt = sizeof zeros;
	}
	if (nout > 32)
		qc_fatal("hashrec_hkdf: one block at most");
	uint8_t prk[32], t[32];
	hashrec_hmac(salt, nsalt, ikm, nikm, prk);
	/* T(1) = HMAC(PRK, info || 0x01) */
	uint8_t *m = xmalloc(ninfo + 1);
	memcpy(m, info, ninfo);
	m[ninfo] = 1;
	hashrec_hmac(prk, sizeof prk, m, ninfo + 1, t);
	memcpy(out, t, nout);
	wipe(prk, sizeof prk);
	wipe(t, sizeof t);
	free(m);
}

static void derive(const uint8_t key[32], const char *info, uint8_t *out, size_t n)
{
	hashrec_hkdf(NULL, 0, key, 32, (const uint8_t *)info, strlen(info), out, n);
}

void hashrec_derive(const uint8_t key[32], hashrec_keys *out)
{
	derive(key, "ai.treeflow key id", out->id, sizeof out->id);
	derive(key, "ai.treeflow file record v1 content", out->content, sizeof out->content);
	derive(key, "ai.treeflow file record v1 record", out->record, sizeof out->record);
}

void hashrec_keys_wipe(hashrec_keys *k) { wipe(k, sizeof *k); }

static void put64(uint8_t *b, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		b[i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get64(const uint8_t *b)
{
	uint64_t v = 0;
	for (int i = 0; i < 8; i++)
		v |= (uint64_t)b[i] << (8 * i);
	return v;
}

/* The layout's offsets. */
enum { AT_ID = 1, AT_SIZE = 9, AT_MTIME = 17, AT_HASHED = 25, AT_CONTENT = 33, AT_TAG = 65 };

void hashrec_encode(const hashrec_keys *k, const hashrec *r, uint8_t out[HASHREC_LEN])
{
	out[0] = HASHREC_VERSION;
	memcpy(out + AT_ID, k->id, HASHREC_ID_LEN);
	put64(out + AT_SIZE, (uint64_t)r->size);
	put64(out + AT_MTIME, (uint64_t)r->mtime);
	put64(out + AT_HASHED, (uint64_t)r->hashed);
	memcpy(out + AT_CONTENT, r->content, HASHREC_TAG_LEN);
	hashrec_hmac(k->record, sizeof k->record, out, AT_TAG, out + AT_TAG);
}

/* same compares in time that doesn't depend on where they differ. */
static bool same(const uint8_t *a, const uint8_t *b, size_t n)
{
	uint8_t d = 0;
	for (size_t i = 0; i < n; i++)
		d |= a[i] ^ b[i];
	return d == 0;
}

hashrec_check hashrec_decode(const hashrec_keys *k, const uint8_t *v, size_t n, hashrec *out)
{
	if (n != HASHREC_LEN || v[0] != HASHREC_VERSION)
		return HASHREC_MALFORMED;
	if (!same(v + AT_ID, k->id, HASHREC_ID_LEN))
		return HASHREC_OTHER_KEY;
	uint8_t tag[32];
	hashrec_hmac(k->record, sizeof k->record, v, AT_TAG, tag);
	if (!same(tag, v + AT_TAG, sizeof tag))
		return HASHREC_BAD_TAG;
	out->version = v[0];
	memcpy(out->id, v + AT_ID, HASHREC_ID_LEN);
	out->size = (int64_t)get64(v + AT_SIZE);
	out->mtime = (int64_t)get64(v + AT_MTIME);
	out->hashed = (int64_t)get64(v + AT_HASHED);
	memcpy(out->content, v + AT_CONTENT, HASHREC_TAG_LEN);
	return HASHREC_OK;
}

bool hashrec_fresh(const hashrec *r, int64_t size, int64_t mtime)
{
	return r->size == size && r->mtime == mtime && r->hashed > mtime;
}

const char *hashrec_check_word(hashrec_check c)
{
	switch (c) {
	case HASHREC_OK:
		return "good";
	case HASHREC_MALFORMED:
		return "malformed";
	case HASHREC_OTHER_KEY:
		return "under another key";
	case HASHREC_BAD_TAG:
		return "damaged";
	}
	return "?";
}
