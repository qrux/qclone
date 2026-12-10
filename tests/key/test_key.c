/* The key (spec qclone-9.1 W1): the key file's format, making and showing
 * it, the refusals, and the test hook. Nothing here asks for Touch ID:
 * making a key and checking that the enclave reloads it need none, and
 * opening is reached only through the hook (Q, question 7). Every key file
 * is in the test's own temporary folder (TREEFLOW_FILE_KEY or a path given);
 * none touches ~/.config/treeflow.ai. */
#include "t.h"

#include "key/key.h"
#include "key/se.h"

#include <sys/stat.h>
#include <unistd.h>

#define P(...) xasprintf(__VA_ARGS__)

static char codes[RECOVERY_CODES][RECOVERY_SHOWN];

/* scrypt at N 2^10 for this binary's tests (the release cost is checked
 * once, in test_recovery.c) */
__attribute__((constructor)) static void cheap_codes(void) { recovery_test_cost(10); }

static bool on_mac(void)
{
#ifdef __APPLE__
	return true;
#else
	return false;
#endif
}

TEST(base64_round_trips)
{
	uint8_t buf[70];
	for (size_t i = 0; i < sizeof buf; i++)
		buf[i] = (uint8_t)(i * 37 + 11);
	for (size_t n = 0; n <= sizeof buf; n++) {
		char *s = key_b64(buf, n);
		CHECK_INT(strlen(s), (n + 2) / 3 * 4);
		size_t m;
		uint8_t *back = key_unb64(s, &m);
		REQUIRE(back != NULL, "length %zu didn't decode", n);
		CHECK_INT(m, n);
		CHECK(memcmp(back, buf, n) == 0, "length %zu came back different", n);
		free(back);
		free(s);
	}
	CHECK_STR(key_b64((const uint8_t *)"foobar", 6), "Zm9vYmFy");
	CHECK_STR(key_b64((const uint8_t *)"fo", 2), "Zm8=");
	size_t m;
	const char *bad[] = {"Zm8", "Zm8==", "Z===", "Zm9v!mFy", "=m8=", "Zm=v", "Zg==Zg=="};
	for (size_t i = 0; i < QC_LEN(bad); i++)
		CHECK(key_unb64(bad[i], &m) == NULL, "\"%s\" decoded", bad[i]);
}

/* A file's parts, made up: the format doesn't care what the bytes are. */
static key_file sample(void)
{
	key_file k = {.v = 2, .ntoid = 5, .npub = 65, .nbox = 113};
	k.toid = xmalloc(k.ntoid);
	k.pub = xmalloc(k.npub);
	k.box = xmalloc(k.nbox);
	for (size_t i = 0; i < k.ntoid; i++)
		k.toid[i] = (uint8_t)i;
	for (size_t i = 0; i < k.npub; i++)
		k.pub[i] = (uint8_t)(200 - i);
	for (size_t i = 0; i < k.nbox; i++)
		k.box[i] = (uint8_t)(i * 3);
	snprintf(k.alg, sizeof k.alg, "%s", SE_ALG);
	snprintf(k.made, sizeof k.made, "2026-12-09T23:00:00Z");
	return k;
}

TEST(key_file_round_trips)
{
	key_file k = sample();
	char *text = key_file_text(&k);
	CHECK(strstr(text, "\"v\": 2") != NULL, "%s", text);
	CHECK(strstr(text, "\"yk\": null") != NULL, "%s", text);
	CHECK(strstr(text, "\"recovery\": null") != NULL, "%s", text);
	key_file back;
	char why[128];
	REQUIRE(key_file_parse(text, strlen(text), &back, why) == 0, "%s", why);
	CHECK_INT(back.v, 2);
	CHECK_STR(back.made, k.made);
	CHECK_STR(back.alg, SE_ALG);
	CHECK(back.ntoid == k.ntoid && memcmp(back.toid, k.toid, k.ntoid) == 0);
	CHECK(back.npub == k.npub && memcmp(back.pub, k.pub, k.npub) == 0);
	CHECK(back.nbox == k.nbox && memcmp(back.box, k.box, k.nbox) == 0);
	CHECK(!back.has_yk);
	CHECK_INT(back.ncodes, 0);
	key_file_free(&back);
	key_file_free(&k);
}

/* swap replaces one occurrence of a in s with b. */
static char *swap(const char *s, const char *a, const char *b)
{
	const char *at = strstr(s, a);
	REQUIRE(at != NULL, "no \"%s\" in the sample", a);
	return P("%.*s%s%s", (int)(at - s), s, b, at + strlen(a));
}

TEST(key_file_refuses_what_it_doesnt_know)
{
	key_file k = sample();
	char *good = key_file_text(&k);
	key_file_free(&k);
	const struct {
		const char *name;
		char *text;
	} cases[] = {
	    {"empty", xstrdup("")},
	    {"not an object", xstrdup("[]")},
	    {"version 1", swap(good, "\"v\": 2", "\"v\": 1")},
	    {"version 3", swap(good, "\"v\": 2", "\"v\": 3")},
	    {"no version", swap(good, "\"v\": 2,", "")},
	    {"no se", P("{\"v\": 2, \"yk\": null}")},
	    {"an unknown field", swap(good, "\"yk\": null", "\"yubi\": null")},
	    {"a field twice", swap(good, "\"yk\": null", "\"yk\": null, \"yk\": null")},
	    {"an unknown alg", swap(good, SE_ALG, "rot13")},
	    {"bad base64", swap(good, "\"toid\": \"", "\"toid\": \"!")},
	    {"se without box", swap(good, ",\n    \"box\"", ",\n    \"bix\"")},
	    {"something after", P("%sx", good)},
	    {"an unended string", xstrdup("{\"v\": 2, \"made\": \"2026")},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		key_file out;
		char why[128];
		CHECK(key_file_parse(cases[i].text, strlen(cases[i].text), &out, why) != 0, "%s parsed", cases[i].name);
	}
	/* a YubiKey slot that isn't null is kept (a later qclone's), not refused */
	char *later = swap(good, "\"yk\": null", "\"yk\": {\"pub\": \"x\", \"blob\": [1, 2]}");
	key_file out;
	char why[128];
	REQUIRE(key_file_parse(later, strlen(later), &out, why) == 0, "%s", why);
	CHECK(out.has_yk);
	key_file_free(&out);
	/* a recovery slot this qclone can't read is refused */
	char *odd = swap(good, "\"recovery\": null", "\"recovery\": {\"codes\": []}");
	CHECK(key_file_parse(odd, strlen(odd), &out, why) != 0, "a recovery slot without kdf parsed");
}

TEST(key_path_and_how_it_is_shown)
{
	setenv("TREEFLOW_FILE_KEY", "/x/y/key.json", 1);
	CHECK_STR(key_path(), "/x/y/key.json");
	setenv("TREEFLOW_FILE_KEY", "", 1);
	setenv("HOME", "/Users/someone", 1);
	CHECK_STR(key_path(), "/Users/someone/.config/treeflow.ai/file-key.json");
	unsetenv("TREEFLOW_FILE_KEY");
	CHECK_STR(key_path(), "/Users/someone/.config/treeflow.ai/file-key.json");
	CHECK_STR(key_shown("/Users/someone/.config/treeflow.ai/file-key.json"), "~/.config/treeflow.ai/file-key.json");
	CHECK_STR(key_shown("/Users/someone"), "~");
	CHECK_STR(key_shown("/Users/someoneelse/key.json"), "/Users/someoneelse/key.json");
	unsetenv("HOME");
	CHECK(key_path() == NULL);
}

TEST(make_writes_a_sealed_key_once)
{
	if (!on_mac())
		SKIP("no Secure Enclave off a Mac");
	char *path = path_join(t_tmpdir(), "key.json");
	exit_refusal *r = key_make(path, codes);
	REQUIRE(r == NULL, "%s", exit_refusal_error(r));
	struct stat st;
	REQUIRE(stat(path, &st) == 0);
	CHECK_INT(st.st_mode & 0777, 0600);
	size_t n;
	char *text = t_read_file(path, &n);
	key_file k;
	char why[128];
	REQUIRE(key_file_parse(text, n, &k, why) == 0, "%s", why);
	CHECK_INT(k.npub, 65);
	CHECK(k.ntoid > 100, "the wrapped enclave key is %zu bytes", k.ntoid);
	CHECK(k.made[0] != 0);
	/* the enclave reloads it as the same key (the toid trap) */
	se_sealed s = {k.toid, k.pub, k.box, k.ntoid, k.npub, k.nbox};
	CHECK_INT(se_check(&s, why), SE_OK);
	/* only the key file is left: nothing beside it */
	char *ls = NULL;
	t_run((char *const[]){"ls", "-A", (char *)t_tmpdir(), NULL}, NULL, &ls, NULL);
	CHECK_STR(ls, "key.json\n");

	/* never replaced: not by a second make, not through a symlink */
	r = key_make(path, codes);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_EXISTS);
	char *again = t_read_file(path, &n);
	CHECK_STR(again, text);
	char *link = path_join(t_tmpdir(), "link.json");
	REQUIRE(symlink("nowhere.json", link) == 0);
	r = key_make(link, codes);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_EXISTS);
	CHECK(access(path_join(t_tmpdir(), "nowhere.json"), F_OK) != 0, "the link was followed");

	/* a missing folder isn't made */
	char *deep = P("%s/no/such/key.json", t_tmpdir());
	r = key_make(deep, codes);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_CREATE);
	CHECK(access(path_join(t_tmpdir(), "no"), F_OK) != 0);
	key_file_free(&k);
}

TEST(two_keys_differ)
{
	if (!on_mac())
		SKIP("no Secure Enclave off a Mac");
	char *a = path_join(t_tmpdir(), "a.json"), *b = path_join(t_tmpdir(), "b.json");
	REQUIRE(key_make(a, codes) == NULL);
	REQUIRE(key_make(b, codes) == NULL);
	size_t na, nb;
	key_file ka, kb;
	char *ta = t_read_file(a, &na), *tb = t_read_file(b, &nb);
	char why[128];
	REQUIRE(key_file_parse(ta, na, &ka, why) == 0 && key_file_parse(tb, nb, &kb, why) == 0);
	CHECK(memcmp(ka.pub, kb.pub, 65) != 0, "two makes gave one enclave key");
	CHECK(ka.nbox != kb.nbox || memcmp(ka.box, kb.box, ka.nbox) != 0, "two makes gave one box");

	/* another key's public key in the file: the reload no longer matches,
	 * which is the check that catches the toid trap */
	se_sealed mixed = {ka.toid, kb.pub, ka.box, ka.ntoid, kb.npub, ka.nbox};
	CHECK_INT(se_check(&mixed, why), SE_DAMAGED);
	key_file_free(&ka);
	key_file_free(&kb);
}

TEST(show_says_what_wraps_it_without_opening)
{
	if (!on_mac())
		SKIP("no Secure Enclave off a Mac");
	char *path = path_join(t_tmpdir(), "key.json");
	strvec lines = {0};
	exit_refusal *r = key_show(path, &lines);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_NOKEY);
	REQUIRE(key_make(path, codes) == NULL);
	REQUIRE(key_show(path, &lines) == NULL);
	char *all = strvec_join(&lines, "\n");
	CHECK(strstr(all, "Secure Enclave: sealed to this Mac") != NULL, "%s", all);
	CHECK(strstr(all, "YubiKey:        none") != NULL, "%s", all);
	CHECK(strstr(all, "recovery codes: 10 of 10 left") != NULL, "%s", all);
	strvec_free(&lines);

	/* a damaged file */
	char *bad = path_join(t_tmpdir(), "bad.json");
	t_write_file(bad, "{\"v\": 2}", 8);
	r = key_show(bad, &lines);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_BADKEY);
	/* the refusal names no path: it may go to stderr */
	char *why = exit_refusal_error(r);
	CHECK(strstr(why, t_tmpdir()) == NULL, "%s", why);
}

TEST(open_refuses_before_any_prompt)
{
	char *missing = path_join(t_tmpdir(), "key.json");
	uint8_t k[KEY_LEN];
	memset(k, 0xAA, sizeof k);
	exit_refusal *r = key_open(missing, k);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_NOKEY);
	for (size_t i = 0; i < KEY_LEN; i++)
		CHECK(k[i] == 0, "byte %zu wasn't zeroed", i);
	char *bad = path_join(t_tmpdir(), "bad.json");
	t_write_file(bad, "not json", 8);
	r = key_open(bad, k);
	REQUIRE(r != NULL);
	CHECK_INT(r->code, EXIT_BADKEY);
}

TEST(the_test_hook_hands_out_its_key)
{
	uint8_t want[KEY_LEN], got[KEY_LEN];
	for (size_t i = 0; i < KEY_LEN; i++)
		want[i] = (uint8_t)(i + 1);
	key_test_use(want);
	char *missing = path_join(t_tmpdir(), "key.json");
	REQUIRE(key_open(missing, got) == NULL);
	CHECK(memcmp(got, want, KEY_LEN) == 0);
	key_test_clear();
	exit_refusal *r = key_open(missing, got);
	REQUIRE(r != NULL, "the hook outlived key_test_clear");
	CHECK_INT(r->code, EXIT_NOKEY);
}

TEST(wipe_zeroes)
{
	uint8_t b[KEY_LEN];
	memset(b, 0x5A, sizeof b);
	key_wipe(b, sizeof b);
	for (size_t i = 0; i < sizeof b; i++)
		CHECK(b[i] == 0);
}
