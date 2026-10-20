/* Channels with no terminal (spec qclone-v7.3 8.9, 10.13, 10.16, 10.17,
 * 10.21): the binary runs in a new session with no controlling terminal, so
 * /dev/tty can't be opened. A run that isn't refused prints nothing at all,
 * on stdout or stderr, and still writes the files it was asked for. */
#include "helpers.h"

#include <unistd.h>

static int count_lines(const char *path)
{
	char *b = t_read_file(path, NULL);
	REQUIRE(b != NULL, "can't read %s", path);
	strvec ls = lines_of(b);
	for (size_t i = 0; i < ls.n; i++) {
		char *err = NULL;
		jv *v = json_parse(ls.v[i], strlen(ls.v[i]), &err);
		if (v == NULL)
			t_fail(__FILE__, __LINE__, "line %zu of the dup log isn't JSON: %s", i + 1, err);
		json_free(v);
	}
	int n = (int)ls.n;
	strvec_free(&ls);
	free(b);
	return n;
}

/* no_error_lines: a named error file (made at the start now, so a crash's
 * traceback can go there) holds nothing but its header and footer after a
 * run with no errors. */
static void no_error_lines(const char *path, const char *what)
{
	char *b = t_read_file(path, NULL);
	if (b == NULL)
		return; /* not made at all is fine too */
	strvec ls = lines_of(b);
	for (size_t i = 0; i < ls.n; i++)
		if (ls.v[i][0] != 0 && ls.v[i][0] != '#')
			t_fail(__FILE__, __LINE__, "%s: the error file holds \"%s\" after a run with no errors", what, ls.v[i]);
	strvec_free(&ls);
	free(b);
}

/* no_terminal_scan: a successful scan prints nothing, exits 0 and writes its
 * dup log; the error file holds no error. */
TEST(no_terminal_scan)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	small_tree(root);
	char *dup = path_join(tmp, "dup.jsonl"), *errs = path_join(tmp, "errs.txt");
	for (int files_only = 0; files_only < 2; files_only++) {
		unlink(dup);
		const char *what = files_only ? "--files-only" : "full";
		result r = files_only
		               ? run_notty(tmp, ARGS("--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors",
		                                     errs, "--files-only", root))
		               : run_notty(tmp, ARGS("--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors",
		                                     errs, root));
		CHECK(r.code == EXIT_OK, "%s: exit status %d, want 0", what, r.code);
		CHECK(r.out[0] == 0 && r.err[0] == 0, "%s: stdout \"%s\" and stderr \"%s\", want both empty", what, r.out,
		      r.err);
		jv *h = dup_header(dup);
		CHECK(jis_true(h, "complete"), "%s: the dup log's header doesn't say complete", what);
		json_free(h);
		int n = count_lines(dup);
		CHECK(n >= 3, "%s: the dup log has %d lines; want the header, the duplicate's entry and the footer", what, n);
		no_error_lines(errs, what);
	}
}

/* no_terminal_mask_study: the study prints nothing, exits 0 and writes its
 * numbers to --create-mask-stats, or to the old --create-fastcdc-mask-stats
 * (v8). */
TEST(no_terminal_mask_study)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	small_tree(root);
	const char *names[] = {"--create-mask-stats", "--create-fastcdc-mask-stats"};
	for (size_t i = 0; i < QC_LEN(names); i++) {
		char *stats = P("%s/stats%zu.txt", tmp, i), *errs = P("%s/errs%zu.txt", tmp, i);
		result r = run_notty(tmp, ARGS("--mask-study", "--ignore-noatime", "--buffer", "4G", (char *)names[i], stats,
		                               "--errors", errs, root));
		CHECK(r.code == EXIT_OK, "%s: exit status %d, want 0 (stderr \"%s\")", names[i], r.code, r.err);
		CHECK(r.out[0] == 0 && r.err[0] == 0, "%s: stdout \"%s\" and stderr \"%s\", want both empty", names[i],
		      r.out, r.err);
		size_t n = 0;
		char *b = t_read_file(stats, &n);
		CHECK(b != NULL && n > 0, "%s: the numbers weren't written", names[i]);
		no_error_lines(errs, names[i]);
	}
}

/* no_terminal_copy: a successful copy prints nothing and exits 0, plain,
 * with --plain and with a simulated degraded source (6.9, 10.16). */
TEST(no_terminal_copy)
{
	const char *tmp = t_tmpdir();
	char *src = path_join(tmp, "src"), *errs = path_join(tmp, "errs.txt");
	small_tree(src);
	for (int i = 0; i < 3; i++) {
		char *dst = P("%s/dst%s", tmp, itoa3(i));
		const char *what = i == 0 ? "plain" : i == 1 ? "--plain" : "--simulate degraded";
		result r = i == 0   ? run_notty(tmp, ARGS("--errors", errs, src, dst))
		           : i == 1 ? run_notty(tmp, ARGS("--errors", errs, "--plain", src, dst))
		                    : run_notty(tmp, ARGS("--errors", errs, "--simulate", "degraded", src, dst));
		CHECK(r.code == EXIT_OK, "%s: exit status %d, want 0", what, r.code);
		CHECK(r.out[0] == 0 && r.err[0] == 0, "%s: stdout \"%s\" and stderr \"%s\", want both empty", what, r.out,
		      r.err);
		char *three = P("%s/src/b/c/three", dst);
		CHECK(access(three, F_OK) == 0, "%s: the copy didn't happen: %s", what, strerror(errno));
	}
	no_error_lines(errs, "copies");
}

/* no_terminal_survey: --survey prints nothing and exits 0 (6.10, 10.21). */
TEST(no_terminal_survey)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	small_tree(root);
	result r = run_notty(tmp, ARGS("--survey", root));
	CHECK(r.code == EXIT_OK, "exit status %d, want 0", r.code);
	CHECK(r.out[0] == 0 && r.err[0] == 0, "stdout \"%s\" and stderr \"%s\", want both empty", r.out, r.err);
}

/* no_terminal_remove: --remove-revfs-xattrs, counting and with --apply, on a
 * folder with no records prints nothing and exits 0 (10.17). */
TEST(no_terminal_remove)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	small_tree(root);
	char *before = listing(tmp);
	for (int i = 0; i < 2; i++) {
		char *name = P("%s/errs%d.txt", tmp, i);
		result r = i == 0 ? run_notty(tmp, ARGS("--remove-revfs-xattrs", "--errors", name, root))
		                  : run_notty(tmp, ARGS("--remove-revfs-xattrs", "--errors", name, "--apply", root));
		CHECK(r.code == EXIT_OK, "%d: exit status %d, want 0", i, r.code);
		CHECK(r.out[0] == 0 && r.err[0] == 0, "%d: stdout \"%s\" and stderr \"%s\", want both empty", i, r.out,
		      r.err);
		no_error_lines(name, "--remove-revfs-xattrs"); /* the named error files, made at the start */
		unlink(name);
	}
	char *after = listing(tmp);
	CHECK(strcmp(before, after) == 0, "--remove-revfs-xattrs made or removed files:\nbefore %s\nafter  %s", before,
	      after);
}

/* no_terminal_refusal_names_no_path: refusals that name roots and sources
 * put only the short lines on stderr, with no path in them; a root's name
 * that holds a control byte doesn't reach stderr either (5.1.8, 10.7). */
TEST(no_terminal_refusal_names_no_path)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "odd \x1b[31m name's");
	small_tree(root);
	char *file = P("%s/a/two.txt", root), *rb = path_join(root, "b"), *rd = path_join(root, "d.jsonl");
	char *rm = path_join(root, "missing"), *dst = path_join(tmp, "dst"), *rdst = path_join(root, "dst");
	char **forbid = paths_of(tmp);
	size_t n = 0;
	while (forbid[n] != NULL)
		n++;
	forbid[n++] = "odd";
	forbid[n++] = "two.txt";
	forbid[n++] = "\x1b";
	struct {
		int code;
		char *args[8];
	} cases[] = {
	    {EXIT_NOTDIR, {"--scan", "--ignore-noatime", file}},
	    {EXIT_NESTED, {"--scan", "--ignore-noatime", root, rb}},
	    {EXIT_INSIDE, {"--scan", "--ignore-noatime", "--duplog", rd, root}},
	    {EXIT_SOURCE, {rm, dst}},
	    {EXIT_INTO, {root, rdst}},
	    {EXIT_NOTDIR, {"--survey", file}},
	    {EXIT_USAGE, {"--scratch", file, root, dst}},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		result r = run_notty(tmp, cases[i].args);
		char what[32];
		snprintf(what, sizeof what, "case %zu", i);
		check_refusal(what, &r, cases[i].code, forbid);
	}
}
