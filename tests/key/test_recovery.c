/* The key's recovery codes (spec qclone-9.1 W1; Q's questions 5 and 8):
 * scrypt against RFC 7914's vectors, the codes' form and how typing them is
 * read, each code's wrap, and recovering a key file with one. No Touch ID:
 * recovery doesn't use it, and re-sealing to the enclave needs none. */
#include "t.h"

#include "crypto_scrypt.h"
#include "key/key.h"
#include "key/recovery.h"
#include "key/se.h"

#include <sys/stat.h>

#define P(...) xasprintf(__VA_ARGS__)

static char *hex(const uint8_t *p, size_t n)
{
	sbuf b = {0};
	for (size_t i = 0; i < n; i++)
		sb_printf(&b, "%02x", p[i]);
	return sb_take(&b);
}

static void need_mac(void)
{
	if (!recovery_available())
		SKIP("recovery needs a Mac (CommonCrypto)");
}

/* RFC 7914, section 12 (the first three; the fourth, N 2^20, takes 1 GiB). */
TEST(scrypt_matches_rfc_7914)
{
	need_mac();
	const struct {
		const char *pw, *salt;
		uint64_t n;
		uint32_t r, p;
		const char *want;
	} v[] = {
	    {"", "", 16, 1, 1,
	     "77d6576238657b203b19ca42c18a0497f16b4844e3074ae8dfdffa3fede21442fcd0069ded0948f8326a753a0fc81f17e8d3e0fb2e0d3628cf35e20c38d18906"},
	    {"password", "NaCl", 1024, 8, 16,
	     "fdbabe1c9d3472007856e7190d01e9fe7c6ad7cbc8237830e77376634b3731622eaf30d92e22a3886ff109279d9830dac727afb94a83ee6d8360cbdfa2cc0640"},
	    {"pleaseletmein", "SodiumChloride", 16384, 8, 1,
	     "7023bdcb3afd7348461c06cd81fd38ebfda8fbba904f8e3ea9b543f6545da1f2d5432955613f0fcf62d49705242a9af9e61e85dc0d651e40dfcf017b45575887"},
	};
	for (size_t i = 0; i < QC_LEN(v); i++) {
		uint8_t out[64];
		REQUIRE(crypto_scrypt((const uint8_t *)v[i].pw, strlen(v[i].pw), (const uint8_t *)v[i].salt,
		                      strlen(v[i].salt), v[i].n, v[i].r, v[i].p, out, sizeof out) == 0);
		CHECK_STR(hex(out, sizeof out), v[i].want);
	}
}

/* The release cost: N 2^15, r 8, p 1, as key.json's "kdf" says. */
TEST(the_codes_cost_what_the_file_says)
{
	need_mac();
	CHECK_STR(RECOVERY_KDF, "scrypt-n32768-r8-p1");
	recovery_test_cost(15);
	uint8_t salt[RECOVERY_SALT] = {1, 2, 3}, got[64], want[64];
	REQUIRE(recovery_kdf("ABCDEFGHJKMNPQRSTVWXYZ012", salt, got) == 0);
	REQUIRE(crypto_scrypt((const uint8_t *)"ABCDEFGHJKMNPQRSTVWXYZ012", 25, salt, sizeof salt, 32768, 8, 1, want, 64) ==
	        0);
	CHECK(memcmp(got, want, 64) == 0);
}

TEST(codes_are_read_forgivingly)
{
	char out[RECOVERY_CHARS + 1];
	REQUIRE(recovery_normalize("ABCDE-FGHJK-MNPQR-STVWX-YZ012", out) == 0);
	CHECK_STR(out, "ABCDEFGHJKMNPQRSTVWXYZ012");
	REQUIRE(recovery_normalize(" abcde fghjk\tmnpqr-stvwx-yz012\n", out) == 0);
	CHECK_STR(out, "ABCDEFGHJKMNPQRSTVWXYZ012");
	REQUIRE(recovery_normalize("OOOOO-IIIII-LLLLL-ooooo-iiill", out) == 0);
	CHECK_STR(out, "0000011111111110000011111");
	const char *bad[] = {"", "ABCDE-FGHJK-MNPQR-STVWX-YZ01", "ABCDE-FGHJK-MNPQR-STVWX-YZ0123",
	                     "ABCDE-FGHJK-MNPQR-STVWX-YZ01U", "ABCDE_FGHJK_MNPQR_STVWX_YZ012"};
	for (size_t i = 0; i < QC_LEN(bad); i++)
		CHECK(recovery_normalize(bad[i], out) != 0, "\"%s\" was read as a code", bad[i]);
}

TEST(each_code_opens_its_own_wrap)
{
	need_mac();
	uint8_t key[32], got[32];
	for (int i = 0; i < 32; i++)
		key[i] = (uint8_t)(i * 7 + 3);
	char shown[RECOVERY_CODES][RECOVERY_SHOWN];
	recovery_wrap w[RECOVERY_CODES];
	REQUIRE(recovery_make(key, shown, w) == 0);
	for (int i = 0; i < RECOVERY_CODES; i++) {
		CHECK_INT(strlen(shown[i]), 29);
		CHECK_INT(w[i].id, i + 1);
		for (int j = 0; j < i; j++)
			CHECK(strcmp(shown[i], shown[j]) != 0, "codes %d and %d are the same", i + 1, j + 1);
	}
	/* each code opens its own wrap and no other (three, to keep scrypt's
	 * time down) */
	for (int i = 0; i < 3; i++) {
		char code[RECOVERY_CHARS + 1];
		REQUIRE(recovery_normalize(shown[i], code) == 0);
		REQUIRE(recovery_open(&w[i], code, got) == 0, "code %d didn't open its wrap", i + 1);
		CHECK(memcmp(got, key, 32) == 0, "code %d opened to other bytes", i + 1);
		int other = (i + 1) % RECOVERY_CODES;
		CHECK(recovery_open(&w[other], code, got) != 0, "code %d opened wrap %d", i + 1, other + 1);
		for (int b = 0; b < 32; b++)
			CHECK(got[b] == 0, "a failed open left bytes");
	}
	/* a wrap's every part is under the MAC: a flipped bit, a moved id */
	char code[RECOVERY_CHARS + 1];
	REQUIRE(recovery_normalize(shown[0], code) == 0);
	recovery_wrap t = w[0];
	t.box[20] ^= 1;
	CHECK(recovery_open(&t, code, got) != 0, "a flipped ciphertext bit opened");
	t = w[0];
	t.box[3] ^= 0x80;
	CHECK(recovery_open(&t, code, got) != 0, "a flipped IV bit opened");
	t = w[0];
	t.id = 2;
	CHECK(recovery_open(&t, code, got) != 0, "a wrap with another id opened");
	t = w[0];
	t.salt[0] ^= 1;
	CHECK(recovery_open(&t, code, got) != 0, "a changed salt opened");
}

/* make_with makes a key file in the test's folder and returns its codes. */
static char *make_with(char shown[RECOVERY_CODES][RECOVERY_SHOWN])
{
	char *path = path_join(t_tmpdir(), "key.json");
	exit_refusal *r = key_make(path, shown);
	REQUIRE(r == NULL, "%s", exit_refusal_error(r));
	return path;
}

static key_file read_key(const char *path)
{
	size_t n;
	char *text = t_read_file(path, &n);
	REQUIRE(text != NULL);
	key_file k;
	char why[128];
	REQUIRE(key_file_parse(text, n, &k, why) == 0, "%s", why);
	free(text);
	return k;
}

TEST(make_writes_ten_codes_that_open_the_sealed_key)
{
	need_mac();
	char shown[RECOVERY_CODES][RECOVERY_SHOWN];
	char *path = make_with(shown);
	key_file k = read_key(path);
	CHECK_INT(k.ncodes, RECOVERY_CODES);
	CHECK_STR(k.rec_made, k.made);
	/* two codes open to the same 32 bytes: one key under all of them */
	uint8_t a[32], b[32];
	char c[RECOVERY_CHARS + 1];
	REQUIRE(recovery_normalize(shown[0], c) == 0 && recovery_open(&k.codes[0], c, a) == 0);
	REQUIRE(recovery_normalize(shown[9], c) == 0 && recovery_open(&k.codes[9], c, b) == 0);
	CHECK(memcmp(a, b, 32) == 0, "two codes opened different keys");
	/* the codes aren't in the file */
	size_t n;
	char *text = t_read_file(path, &n);
	for (int i = 0; i < RECOVERY_CODES; i++) {
		REQUIRE(recovery_normalize(shown[i], c) == 0);
		CHECK(strstr(text, shown[i]) == NULL && strstr(text, c) == NULL, "code %d is in the key file", i + 1);
	}
	key_file_free(&k);
}

TEST(recover_reseals_and_uses_up_the_code)
{
	need_mac();
	char shown[RECOVERY_CODES][RECOVERY_SHOWN];
	char *path = make_with(shown);
	key_file before = read_key(path);
	uint8_t want[32], got[32];
	char c[RECOVERY_CHARS + 1];
	REQUIRE(recovery_normalize(shown[4], c) == 0 && recovery_open(&before.codes[4], c, want) == 0);

	/* typed sloppily: lowercase, spaces, O for 0 */
	char typed[64];
	snprintf(typed, sizeof typed, "  %s ", shown[2]);
	for (char *p = typed; *p; p++)
		if (*p >= 'A' && *p <= 'Z')
			*p = (char)(*p - 'A' + 'a');
		else if (*p == '0')
			*p = 'o';
		else if (*p == '-')
			*p = ' ';
	int left = -1;
	exit_refusal *r = key_recover(path, typed, &left);
	REQUIRE(r == NULL, "%s", exit_refusal_error(r));
	CHECK_INT(left, 9);

	key_file after = read_key(path);
	CHECK_INT(after.ncodes, 9);
	for (size_t i = 0; i < after.ncodes; i++)
		CHECK(after.codes[i].id != 3, "code 3 is still in the file");
	CHECK(memcmp(after.pub, before.pub, 65) != 0, "not sealed to a new enclave key");
	se_sealed s = {after.toid, after.pub, after.box, after.ntoid, after.npub, after.nbox};
	char why[128];
	CHECK_INT(se_check(&s, why), SE_OK);
	/* the same key: code 5 still opens to it in the new file */
	size_t at = after.ncodes;
	for (size_t i = 0; i < after.ncodes; i++)
		if (after.codes[i].id == 5)
			at = i;
	REQUIRE(at < after.ncodes);
	REQUIRE(recovery_open(&after.codes[at], c, got) == 0);
	CHECK(memcmp(got, want, 32) == 0, "recovery changed the key");
	struct stat st;
	REQUIRE(stat(path, &st) == 0);
	CHECK_INT(st.st_mode & 0777, 0600);

	/* code 3 is used up; a made-up code and garbage are refused; the file
	 * stays as it is */
	size_t n;
	char *text = t_read_file(path, &n);
	r = key_recover(path, shown[2], &left);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_BADKEY);
	r = key_recover(path, "00000-00000-00000-00000-00000", &left);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_BADKEY);
	r = key_recover(path, "hello", &left);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_BADKEY);
	CHECK_STR(t_read_file(path, &n), text);
	/* nothing left beside it */
	char *ls = NULL;
	t_run((char *const[]){"ls", "-A", (char *)t_tmpdir(), NULL}, NULL, &ls, NULL);
	CHECK_STR(ls, "key.json\n");
	r = key_recover(path_join(t_tmpdir(), "none.json"), shown[0], &left);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_NOKEY);
	key_file_free(&before);
	key_file_free(&after);
}

TEST(the_last_code_leaves_recovery_null)
{
	need_mac();
	char shown[RECOVERY_CODES][RECOVERY_SHOWN];
	char *path = make_with(shown);
	/* keep only code 1, then use it */
	key_file k = read_key(path);
	k.ncodes = 1;
	char *text = key_file_text(&k);
	t_write_file(path, text, strlen(text));
	int left = -1;
	exit_refusal *r = key_recover(path, shown[0], &left);
	REQUIRE(r == NULL, "%s", exit_refusal_error(r));
	CHECK_INT(left, 0);
	size_t n;
	char *after = t_read_file(path, &n);
	CHECK(strstr(after, "\"recovery\": null") != NULL, "%s", after);
	r = key_recover(path, shown[0], &left);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_BADKEY);
	key_file_free(&k);
}
