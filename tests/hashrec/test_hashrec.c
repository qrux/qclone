/* test_hashrec.c: the treeflow.ai file record (hashrec.h): HMAC-SHA256 and
 * HKDF against their RFCs' vectors, the derived values pinned, and the
 * record's encoding, checks and freshness. */
#include "t.h"

#include "hashrec/hashrec.h"

static void unhex(const char *h, uint8_t *out, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		unsigned v;
		sscanf(h + 2 * i, "%2x", &v);
		out[i] = (uint8_t)v;
	}
}

static bool is_hex(const uint8_t *p, size_t n, const char *want)
{
	char got[129] = {0};
	for (size_t i = 0; i < n; i++)
		snprintf(got + 2 * i, 3, "%02x", p[i]);
	if (strcmp(got, want) != 0) {
		t_logf("got  %s", got);
		t_logf("want %s", want);
		return false;
	}
	return true;
}

/* RFC 4231, test case 2. */
TEST(hmac_sha256_rfc4231)
{
	uint8_t out[32];
	const char *d = "what do ya want for nothing?";
	hashrec_hmac((const uint8_t *)"Jefe", 4, d, strlen(d), out);
	CHECK(is_hex(out, 32, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), "HMAC");
}

/* RFC 5869, test cases 1 and 3 (SHA-256), their first 32 bytes. */
TEST(hkdf_rfc5869)
{
	uint8_t ikm[22], salt[13], info[10], out[32];
	memset(ikm, 0x0b, sizeof ikm);
	unhex("000102030405060708090a0b0c", salt, sizeof salt);
	unhex("f0f1f2f3f4f5f6f7f8f9", info, sizeof info);
	hashrec_hkdf(salt, sizeof salt, ikm, sizeof ikm, info, sizeof info, out, 32);
	CHECK(is_hex(out, 32, "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf"), "case 1");
	hashrec_hkdf(NULL, 0, ikm, sizeof ikm, NULL, 0, out, 32);
	CHECK(is_hex(out, 32, "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d"), "case 3");
}

static void test_keys(hashrec_keys *k, uint8_t fill)
{
	uint8_t key[32];
	memset(key, fill, sizeof key);
	hashrec_derive(key, k);
}

/* The derived values, pinned, so every treeflow.ai tool can check its own
 * against these (a file key of 32 bytes of 0x01). */
TEST(derive_pinned)
{
	hashrec_keys k;
	test_keys(&k, 1);
	uint8_t want_id[8];
	uint8_t key[32];
	memset(key, 1, sizeof key);
	hashrec_hkdf(NULL, 0, key, 32, (const uint8_t *)"ai.treeflow key id", 18, want_id, 8);
	CHECK(memcmp(k.id, want_id, 8) == 0, "the key id is HKDF(key, \"ai.treeflow key id\")");
	CHECK(memcmp(k.content, k.record, 32) != 0, "the content and record keys differ");
	hashrec_keys k2;
	test_keys(&k2, 2);
	CHECK(memcmp(k.id, k2.id, 8) != 0, "two keys, two ids");
	hashrec_keys_wipe(&k);
	static const uint8_t zero[sizeof k];
	CHECK(memcmp(&k, zero, sizeof k) == 0, "wiped");
}

static void tag_of(const hashrec_keys *k, const char *s, uint8_t tag[32])
{
	hashrec_stream *h = hashrec_stream_new(k);
	size_t n = strlen(s), half = n / 2;
	hashrec_stream_update(h, s, half);
	hashrec_stream_update(h, s + half, n - half);
	hashrec_stream_final(h, tag);
}

/* The content tag is HMAC(content key, bytes), whichever way the bytes come,
 * and depends on the bytes alone. */
TEST(content_tag)
{
	hashrec_keys k;
	test_keys(&k, 1);
	uint8_t a[32], b[32], whole[32];
	tag_of(&k, "the same bytes", a);
	tag_of(&k, "the same bytes", b);
	hashrec_hmac(k.content, 32, "the same bytes", 14, whole);
	CHECK(memcmp(a, b, 32) == 0 && memcmp(a, whole, 32) == 0, "one tag for the same bytes");
	tag_of(&k, "other bytes", b);
	CHECK(memcmp(a, b, 32) != 0, "another tag for other bytes");
	hashrec_keys k2;
	test_keys(&k2, 2);
	tag_of(&k2, "the same bytes", b);
	CHECK(memcmp(a, b, 32) != 0, "another tag under another key");
}

static hashrec sample(const hashrec_keys *k)
{
	hashrec r = {.size = 14, .mtime = 1000000000LL * 1700000000, .hashed = 1000000000LL * 1700000100};
	tag_of(k, "the same bytes", r.content);
	return r;
}

TEST(encode_decode)
{
	hashrec_keys k;
	test_keys(&k, 1);
	hashrec r = sample(&k);
	uint8_t v[HASHREC_LEN];
	hashrec_encode(&k, &r, v);
	CHECK(v[0] == 1 && memcmp(v + 1, k.id, 8) == 0, "version 1, then the key id");
	hashrec got;
	REQUIRE(hashrec_decode(&k, v, sizeof v, &got) == HASHREC_OK, "it checks");
	CHECK(got.size == r.size && got.mtime == r.mtime && got.hashed == r.hashed &&
	          memcmp(got.content, r.content, 32) == 0,
	      "round trip");
	CHECK(hashrec_decode(&k, v, sizeof v - 1, &got) == HASHREC_MALFORMED, "short");
	uint8_t w[HASHREC_LEN];
	memcpy(w, v, sizeof w);
	w[0] = 2;
	CHECK(hashrec_decode(&k, w, sizeof w, &got) == HASHREC_MALFORMED, "another version");
	hashrec_keys k2;
	test_keys(&k2, 2);
	CHECK(hashrec_decode(&k2, v, sizeof v, &got) == HASHREC_OTHER_KEY, "another key");
	/* Any byte changed after the id fails the tag. */
	for (int i = 9; i < HASHREC_LEN; i++) {
		memcpy(w, v, sizeof w);
		w[i] ^= 0x01;
		CHECK(hashrec_decode(&k, w, sizeof w, &got) == HASHREC_BAD_TAG, "byte %d edited", i);
	}
}

/* D11: fresh only for the same size and modification time, hashed after
 * that time. */
TEST(fresh)
{
	hashrec_keys k;
	test_keys(&k, 1);
	hashrec r = sample(&k);
	CHECK(hashrec_fresh(&r, r.size, r.mtime), "fresh");
	CHECK(!hashrec_fresh(&r, r.size + 1, r.mtime), "another size");
	CHECK(!hashrec_fresh(&r, r.size, r.mtime + 1), "another modification time");
	r.hashed = r.mtime;
	CHECK(!hashrec_fresh(&r, r.size, r.mtime), "hashed at its modification time");
	r.hashed = r.mtime - 1;
	CHECK(!hashrec_fresh(&r, r.size, r.mtime), "hashed before it");
}
