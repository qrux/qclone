/* Channels with a terminal (spec qclone-v7.3 10.13, 10.16, 10.21): the child
 * gets a pseudo-terminal as its controlling terminal, so qclone's /dev/tty
 * opens, while stdout and stderr are pipes the test reads. What qclone shows
 * must reach the terminal and nothing else; stdout and stderr stay empty.
 * The pseudo-terminal is opened by hand (posix_openpt) and the test's own
 * terminal is never touched. */
#include "helpers.h"

#include "ui/ui.h"

#include <unistd.h>

/* esc_root makes a root folder whose name holds an escape character and a ',
 * with a small tree in it (10.13). */
static char *esc_root(const char *tmp)
{
	char *root = path_join(tmp, "odd \x1b]0;pwned\x07 it's here");
	small_tree(root);
	return root;
}

/* check_terminal_safe requires that the terminal output holds no escape
 * character but the display's own sequences. */
static void check_terminal_safe(const char *tty)
{
	char *rest = strip_csi(tty);
	char *esc = strchr(rest, 0x1b);
	if (esc != NULL) {
		size_t i = (size_t)(esc - rest), lo = i > 40 ? i - 40 : 0;
		t_fail(__FILE__, __LINE__, "the terminal got an escape character that isn't a display sequence, near \"%.80s\"",
		       rest + lo);
	}
	CHECK(strchr(tty, 0x07) == NULL, "the terminal got a BEL (0x07): a control byte from a path reached it raw");
}

static void both_empty(const result *r)
{
	CHECK(r->out[0] == 0 && r->err[0] == 0, "stdout \"%s\" and stderr \"%s\", want both empty", r->out, r->err);
}

/* terminal_scan_quotes_root: a scan of a root whose path holds an escape
 * character and a ' shows the root on the terminal in the $'...' form and
 * lets no raw control byte through; stdout and stderr stay empty (10.13,
 * 5.17.8). */
TEST(terminal_scan_quotes_root)
{
	const char *tmp = t_tmpdir();
	char *root = esc_root(tmp);
	char *dup = path_join(tmp, "dup.jsonl"), *errs = path_join(tmp, "errs.txt");
	result r = run_pty(tmp, false, NULL,
	                   ARGS("--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors", errs, root));
	CHECK(r.code == EXIT_OK, "exit status %d, want 0; terminal:\n%s", r.code, strip_csi(r.tty));
	both_empty(&r);
	char *q = ui_shell_quote(root);
	REQUIRE(str_has_prefix(q, "$'"), "ui_shell_quote gave %s, want the $'...' form", q);
	CHECK(contains(strip_csi(r.tty), q), "the terminal doesn't show the root as %s:\n%s", q, strip_csi(r.tty));
	check_terminal_safe(r.tty);
}

/* check_terminal_refusal: a refusal on the terminal: its code, its reason's
 * line, then the path it names, then the --help line, and nothing on stdout
 * or stderr. */
static void check_terminal_refusal(const char *what, const result *r, int code, const char *named)
{
	CHECK(r->code == code, "%s: exit status %d, want %d; terminal:\n%s", what, r->code, code, r->tty);
	both_empty(r);
	strvec ls = lines_of(strip_csi(r->tty));
	REQUIRE(ls.n >= 3, "%s: the terminal has %zu lines, want the reason, the path and the --help line:\n%s", what,
	        ls.n, r->tty);
	CHECK_STR(ls.v[ls.n - 1], EXIT_HELP_LINE);
	char want[32];
	snprintf(want, sizeof want, "(exit %d)", code);
	CHECK(str_has_suffix(ls.v[ls.n - 3], want), "%s: the reason's line \"%s\" doesn't end with \"%s\"", what,
	      ls.v[ls.n - 3], want);
	CHECK_STR(ls.v[ls.n - 2], named);
	CHECK(!contains(r->tty, "usage:"), "%s: usage text follows a refusal:\n%s", what, r->tty);
	check_terminal_safe(r->tty);
}

/* terminal_refusal: a refusal with a terminal puts its lines there, followed
 * by the named roots' paths, quoted, then the --help line, and writes
 * nothing to stderr or stdout (5.1.8, 10.7). */
TEST(terminal_refusal)
{
	const char *tmp = t_tmpdir();
	char *root = esc_root(tmp);
	char *q = ui_shell_quote(root);
	if (noatime_or_read_only(root))
		SKIP("the temporary folder's volume is mounted noatime or read-only: no noatime refusal to see");
	result r = run_pty(tmp, false, NULL, ARGS("--scan", root));
	check_terminal_refusal("noatime", &r, EXIT_NOATIME, P("qclone: root 1 is %s", q));
	CHECK(contains(r.tty, "--ignore-noatime"), "the noatime refusal doesn't mention --ignore-noatime:\n%s", r.tty);
	char *missing = path_join(root, "not here"), *dst = path_join(tmp, "dst");
	r = run_pty(tmp, false, NULL, ARGS(missing, dst));
	check_terminal_refusal("copy source missing", &r, EXIT_SOURCE, P("qclone: source 1 is %s", ui_shell_quote(missing)));
}

/* terminal_copy: copy mode's display and summary go to the terminal, with
 * stdout a pipe or a terminal itself, and never to stdout (6.9, 10.16). */
TEST(terminal_copy)
{
	const char *tmp = t_tmpdir();
	char *src = path_join(tmp, "src");
	const char *names[] = {"a/big", "a/b/c", "d"};
	const int sizes[] = {4 << 20, 1 << 20, 300 << 10};
	write_tree(src, names, sizes, QC_LEN(names));
	{ /* display */
		char *e = path_join(tmp, "e1.txt"), *dst = path_join(tmp, "dst1");
		result r = run_pty(tmp, false, NULL, ARGS("--simulate", "degraded", "--errors", e, src, dst));
		CHECK(r.code == EXIT_OK, "display: exit status %d, want 0; terminal:\n%s", r.code, strip_csi(r.tty));
		both_empty(&r);
		CHECK(contains(r.tty, "\x1b[?1049h"), "the full-screen display didn't draw on the terminal");
		CHECK(contains(r.tty, "qclone: done"), "the summary isn't on the terminal:\n%s", strip_csi(r.tty));
	}
	{ /* plain */
		char *e = path_join(tmp, "e2.txt"), *dst = path_join(tmp, "dst2");
		result r = run_pty(tmp, false, NULL, ARGS("--plain", "--simulate", "degraded", "--errors", e, src, dst));
		CHECK(r.code == EXIT_OK, "plain: exit status %d, want 0; terminal:\n%s", r.code, strip_csi(r.tty));
		both_empty(&r);
		CHECK(!contains(r.tty, "\x1b[?1049h"), "--plain drew the full-screen display");
		CHECK(contains(r.tty, "qclone: done"), "--plain's lines aren't on the terminal:\n%s", r.tty);
	}
	{ /* stdout a terminal too */
		char *e = path_join(tmp, "e3.txt"), *dst = path_join(tmp, "dst3");
		result r = run_pty(tmp, true, NULL, ARGS("--simulate", "degraded", "--errors", e, src, dst));
		CHECK(r.code == EXIT_OK, "stdout a terminal: exit status %d, want 0; terminal:\n%s", r.code, strip_csi(r.tty));
		CHECK(r.err[0] == 0, "stderr \"%s\", want empty", r.err);
		CHECK(contains(r.tty, "\x1b[?1049h") && contains(r.tty, "qclone: done"),
		      "the display and summary aren't on the terminal:\n%s", strip_csi(r.tty));
		char *big = P("%s/src/a/big", dst);
		CHECK(access(big, F_OK) == 0, "the copy didn't happen: %s", strerror(errno));
	}
}

/* terminal_survey: --survey's lines go to the terminal, nothing to stdout
 * (6.10, 10.21). */
TEST(terminal_survey)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	small_tree(root);
	result r = run_pty(tmp, false, NULL, ARGS("--survey", root));
	CHECK(r.code == EXIT_OK, "exit status %d, want 0; terminal:\n%s", r.code, r.tty);
	both_empty(&r);
	const char *report = strstr(r.tty, "survey: file system");
	REQUIRE(report != NULL, "the survey's first line isn't on the terminal:\n%s", r.tty);
	/* The display's header shows the folder as typed, as copy mode's shows
	 * its sources (Go's did too, cut short there only by its longer
	 * temporary path); the report itself is numbers only. */
	CHECK(!contains(report, root), "the survey's report named its folder; it shows numbers only");
}

/* terminal_scan_stdout_tty: with stdout a terminal too, the scan's display
 * still goes through /dev/tty and the run goes as it does with stdout a pipe
 * (10.13). */
TEST(terminal_scan_stdout_tty)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	small_tree(root);
	result r = run_pty(tmp, true, NULL, ARGS("--scan", "--ignore-noatime", "--buffer", "4G", root));
	CHECK(r.code == EXIT_OK, "exit status %d, want 0; terminal:\n%s", r.code, strip_csi(r.tty));
	CHECK(r.err[0] == 0, "stderr \"%s\", want empty", r.err);
	CHECK(contains(strip_csi(r.tty), ui_shell_quote(root)), "the summary, with the root's path, isn't on the terminal:\n%s",
	      strip_csi(r.tty));
}

/* terminal_help_version: with a terminal, --help and --version still go to
 * stdout (Q's amendment), exit 0, with nothing on stderr. */
TEST(terminal_help_version)
{
	const char *tmp = t_tmpdir();
	result r = run_pty(tmp, false, NULL, ARGS("--version"));
	CHECK(r.code == 0 && str_has_prefix(r.out, "qclone ") && r.err[0] == 0,
	      "--version: exit %d, stdout \"%s\", stderr \"%s\"; want 0, \"qclone ...\", empty", r.code, r.out, r.err);
	r = run_pty(tmp, false, NULL, ARGS("--help"));
	CHECK(r.code == 0 && contains(r.out, "Exit status:") && r.err[0] == 0,
	      "--help: exit %d, stderr \"%s\", stdout holds the help: %d", r.code, r.err, contains(r.out, "Exit status:"));
	if (contains(r.tty, "Exit status:"))
		t_logf("note: --help's text also reached the terminal");
}

/* terminal_internal_error: a scan stopped by an internal error (the test
 * hook) says so on the terminal, in 5.18.8's line, with the terminal put
 * back from the full-screen display, and writes nothing to stdout; the
 * backtrace goes to stderr (Go's recovered panic wrote none there) and never
 * to the terminal. */
TEST(terminal_internal_error)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root"), *errs = path_join(tmp, "errs.txt");
	small_tree(root);
	char *const env[] = {"QCLONE_TEST_HOOK=panic", NULL};
	result r = run_pty(tmp, false, env, ARGS("--scan", "--ignore-noatime", "--buffer", "4G", "--errors", errs, root));
	CHECK(r.code == EXIT_INTERNAL, "exit status %d, want %d", r.code, EXIT_INTERNAL);
	CHECK(r.out[0] == 0, "stdout \"%s\", want empty", r.out);
	CHECK(contains(r.err, "backtrace:"), "stderr holds no backtrace:\n%s", r.err);
	const char *want = "qclone: stopped by an internal error; details in the error file (exit 4)";
	CHECK(contains(strip_csi(r.tty), want), "the terminal doesn't say \"%s\":\n%s", want, strip_csi(r.tty));
	const char *leave = strstr(r.tty, "\x1b[?1049l"), *said = strstr(r.tty, want);
	CHECK(leave != NULL && said != NULL && leave < said, "the terminal wasn't put back before the line");
	CHECK(!contains(r.tty, "backtrace:"), "the crash's trace reached the terminal");
}
