/* --make-key, --show-key and --recover-key from the command line (spec
 * qclone-9.1 W1; Q's questions 3 and 9), with TREEFLOW_FILE_KEY in the test's
 * own folder, and the release binary's lack of a test hook (Q's question
 * 7). No Touch ID: none of these opens the key through the enclave. */
#include "helpers.h"

#include "key/recovery.h"

#include <sys/stat.h>
#include <unistd.h>

static char **env_for(const char *keyfile)
{
	char **e = xcalloc(3, sizeof *e);
	e[0] = P("TREEFLOW_FILE_KEY=%s", keyfile);
	return e;
}

/* codes_in is the recovery codes --make-key showed on the terminal. */
static strvec codes_in(const char *tty)
{
	strvec codes = {0};
	strvec l = lines_of(tty);
	for (size_t i = 0; i < l.n; i++) {
		int n;
		char code[64];
		if (sscanf(l.v[i], " %d %63s", &n, code) == 2 && strlen(code) == 29 && code[5] == '-')
			strvec_push(&codes, code);
	}
	return codes;
}

TEST(make_show_and_recover)
{
#ifndef __APPLE__
	SKIP("no Secure Enclave off a Mac");
#endif
	char *dir = path_join(t_tmpdir(), "cfg");
	REQUIRE(mkdir(dir, 0755) == 0);
	char *keyfile = path_join(dir, "key.json");
	char **env = env_for(keyfile);
	char **forbid = paths_of(t_tmpdir());

	result r = run_notty_env(t_tmpdir(), env, ARGS("--show-key"));
	check_refusal("show before make", &r, EXIT_NOKEY, forbid);

	/* no terminal: the codes would go nowhere, so nothing is made */
	r = run_notty_env(t_tmpdir(), env, ARGS("--make-key"));
	check_refusal("make with no terminal", &r, EXIT_NOTERM, forbid);
	CHECK_STR(listing(dir), ".");

	r = run_pty(t_tmpdir(), false, env, ARGS("--make-key"));
	CHECK_INT(r.code, EXIT_OK);
	CHECK_STR(r.out, "");
	CHECK_STR(r.err, "");
	CHECK(contains(r.tty, "/cfg/key.json"), "%s", r.tty);
	strvec codes = codes_in(r.tty);
	REQUIRE(codes.n == RECOVERY_CODES, "%zu codes shown:\n%s", codes.n, r.tty);
	struct stat st;
	REQUIRE(stat(keyfile, &st) == 0, "no key file");
	CHECK_INT(st.st_mode & 0777, 0600);
	CHECK_STR(listing(dir), ".\nkey.json");
	size_t n;
	char *made = t_read_file(keyfile, &n);
	for (size_t i = 0; i < codes.n; i++)
		CHECK(!contains(made, codes.v[i]), "code %zu is in the key file", i + 1);

	r = run_pty(t_tmpdir(), false, env, ARGS("--make-key"));
	CHECK_INT(r.code, EXIT_EXISTS);
	CHECK(contains(r.tty, "(exit 12)"), "%s", r.tty);
	CHECK_STR(t_read_file(keyfile, &n), made);

	r = run_notty_env(t_tmpdir(), env, ARGS("--show-key"));
	CHECK_INT(r.code, EXIT_OK);
	CHECK_STR(r.out, "");
	CHECK_STR(r.err, "");
	r = run_pty(t_tmpdir(), false, env, ARGS("--show-key"));
	CHECK_INT(r.code, EXIT_OK);
	CHECK(contains(r.tty, "/cfg/key.json"), "%s", r.tty);
	CHECK(contains(r.tty, "Secure Enclave: sealed to this Mac"), "%s", r.tty);
	CHECK(contains(r.tty, "recovery codes: 10 of 10 left"), "%s", r.tty);

	/* recover with code 4, typed in lowercase; it isn't echoed */
	r = run_notty_env(t_tmpdir(), env, ARGS("--recover-key"));
	check_refusal("recover with no terminal", &r, EXIT_NOTERM, forbid);
	char *typed = P("%s\n", codes.v[3]);
	for (char *p = typed; *p; p++)
		if (*p >= 'A' && *p <= 'Z')
			*p = (char)(*p - 'A' + 'a');
	r = run_pty_answer(t_tmpdir(), env, ARGS("--recover-key"), "recovery code", typed);
	CHECK_INT(r.code, EXIT_OK);
	CHECK(contains(r.tty, "9 left"), "%s", r.tty);
	CHECK(!contains(r.tty, codes.v[3]) && !contains(r.tty, typed), "the code was echoed:\n%s", r.tty);
	CHECK(strcmp(t_read_file(keyfile, &n), made) != 0, "the key file didn't change");
	CHECK_STR(listing(dir), ".\nkey.json");
	r = run_pty(t_tmpdir(), false, env, ARGS("--show-key"));
	CHECK(contains(r.tty, "recovery codes: 9 of 10 left"), "%s", r.tty);
	CHECK(contains(r.tty, "Secure Enclave: sealed to this Mac"), "%s", r.tty);

	/* the same code again: used up */
	char *after = t_read_file(keyfile, &n);
	r = run_pty_answer(t_tmpdir(), env, ARGS("--recover-key"), "recovery code", typed);
	CHECK_INT(r.code, EXIT_BADKEY);
	CHECK_STR(t_read_file(keyfile, &n), after);

	t_write_file(keyfile, "{}", 2);
	r = run_notty_env(t_tmpdir(), env, ARGS("--show-key"));
	check_refusal("a damaged key file", &r, EXIT_BADKEY, forbid);
}

TEST(make_key_refuses_a_missing_folder)
{
	char *keyfile = P("%s/none/key.json", t_tmpdir());
	result r = run_pty(t_tmpdir(), false, env_for(keyfile), ARGS("--make-key"));
#ifdef __APPLE__
	CHECK_INT(r.code, EXIT_CREATE);
#else
	CHECK(r.code != EXIT_OK);
#endif
	CHECK_STR(listing(t_tmpdir()), ".");
}

TEST(key_commands_take_nothing_else)
{
	char **env = env_for(path_join(t_tmpdir(), "key.json"));
	result r = run_notty_env(t_tmpdir(), env, ARGS("--make-key", "x"));
	check_refusal("an argument", &r, EXIT_USAGE, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--show-key", "--plain"));
	check_refusal("a flag", &r, EXIT_FLAGS, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--make-key", "--show-key"));
	check_refusal("two", &r, EXIT_FLAGS, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--recover-key", "--scan"));
	check_refusal("recover and scan", &r, EXIT_FLAGS, NULL);
	CHECK_STR(listing(t_tmpdir()), ".");
}

/* The release binary has no way to take a plaintext key: the hook's
 * symbols aren't in it. */
TEST(release_binary_has_no_test_hook)
{
	char *out = NULL, *err = NULL;
	int rc = t_run((char *const[]){"nm", (char *)qclone_bin(), NULL}, NULL, &out, &err);
	if (rc != 0)
		SKIP("nm isn't available: %s", err ? err : "");
	CHECK(contains(out, "key_open"), "the binary doesn't link the key at all?");
	CHECK(!contains(out, "key_test_use") && !contains(out, "recovery_test_cost"),
	      "the release binary carries a test hook");
}

/* --record-hashes (qclone 9.1 W2) from the command line: with no key file
 * it's refused (23) after its other checks and before anything is written,
 * the error file included; its flags are --scan's reading flags,
 * --cross-mounts and --errors, without --ignore-noatime or --duplog. */
TEST(record_hashes_refusals)
{
	char *keyfile = path_join(t_tmpdir(), "none.json");
	char **env = env_for(keyfile);
	char *root = path_join(t_tmpdir(), "root");
	REQUIRE(mkdir(root, 0755) == 0);
	t_write_file(path_join(root, "a.txt"), "a", 1);
	char *errs = path_join(t_tmpdir(), "errs.txt");
	result r = run_notty_env(t_tmpdir(), env, ARGS("--record-hashes", "--errors", errs, root));
	check_refusal("no key file", &r, EXIT_NOKEY, NULL);
	CHECK(access(errs, F_OK) != 0, "the error file was created");
	r = run_notty_env(t_tmpdir(), env, ARGS("--record-hashes"));
	check_refusal("no folder", &r, EXIT_USAGE, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--record-hashes", path_join(root, "a.txt")));
	check_refusal("a file", &r, EXIT_NOTDIR, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--record-hashes", "--ignore-noatime", root));
	check_refusal("--ignore-noatime", &r, EXIT_FLAGS, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--record-hashes", "--duplog", errs, root));
	check_refusal("--duplog", &r, EXIT_FLAGS, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--record-hashes", "--scan", root));
	check_refusal("with --scan", &r, EXIT_FLAGS, NULL);
	r = run_notty_env(t_tmpdir(), env, ARGS("--record-hashes", "--errors", path_join(root, "e.txt"), root));
	check_refusal("an error file inside", &r, EXIT_INSIDE, NULL);
	CHECK_STR(listing(root), ".\na.txt");
}
