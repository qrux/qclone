/* --help and --version (spec qclone-v7.3 5.20.4-6, 10.19, as amended by Q:
 * these two are the only things qclone prints on stdout, with or without a
 * terminal, and they exit 0 with nothing on stderr). Go's help_test.go and
 * main_test.go. */
#include "helpers.h"

#include "ssdread/ssdread.h"

/* exit_section is 5.20.5's exit-status section, with the paragraph before
 * "Exit status:" as Q's amendment has it (help and --version go to
 * standard output), v8's name for the mask study's output, and qclone
 * 9.1 W2's --record-hashes in 1, 3, 18 and 130. */
static const char exit_section[] =
    "Errors never go to the terminal; they go to the error file, which is only\n"
    "created if there is an error. Everything else qclone prints goes to the\n"
    "terminal (/dev/tty) and never to standard output, except this help and\n"
    "--version, which go to standard output: with no terminal it prints nothing\n"
    "else, and the exit status says how it went.\n"
    "\n"
    "Exit status:\n"
    "  0    done\n"
    "  1    done, with errors: files that couldn't be read or copied, or changed\n"
    "       while read, attributes --remove-revfs-xattrs couldn't remove, or files\n"
    "       --record-hashes couldn't record (the error file lists them)\n"
    "  2    bad usage: an unknown flag, a bad value, or a missing or extra argument\n"
    "  3    --scan, --mask-study or --record-hashes stopped at its memory budget\n"
    "       (see --buffer); what it had is written, marked partial\n"
    "  4    stopped by an internal error (details in the error file)\n"
    "  10   refused: a volume isn't mounted noatime (or read-only); remount it\n"
    "       noatime as the message says, or pass --ignore-noatime\n"
    "  11   refused: an output (--duplog, --create-mask-stats, --errors, or the\n"
    "       default error file here) would be inside a folder given\n"
    "  12   refused: --duplog or --create-mask-stats names a file that already\n"
    "       exists, or --make-key finds a key file\n"
    "  13   refused: an output can't be created\n"
    "  14   refused: one folder given is inside another\n"
    "  15   refused: a folder given isn't a folder, or can't be opened\n"
    "  16   refused: flags that don't go together (a copying flag with --scan,\n"
    "       two modes at once, --apply without --remove-revfs-xattrs, ...)\n"
    "  17   refused: --buffer leaves no room for the SSD hold (give 1.25G or more)\n"
    "  18   refused: --remove-revfs-xattrs or --record-hashes on a volume mounted\n"
    "       read-only\n"
    "  19   refused: a source doesn't exist, or isn't a file, folder or link\n"
    "  20   refused: the destination exists and isn't a folder\n"
    "  21   refused: copying into itself (the destination inside a source, a\n"
    "       source inside the destination, or a source onto itself)\n"
    "  22   refused: two sources would be copied to the same place\n"
    "  23   refused: qclone's key is needed and there's no key file (--make-key)\n"
    "  24   refused: Touch ID was canceled, so qclone's key wasn't opened\n"
    "  25   refused: no Secure Enclave can make or load qclone's key (or not a Mac)\n"
    "  26   refused: Touch ID can't be asked for here (no login session on screen)\n"
    "  27   refused: the key file is damaged or isn't sealed to this Mac, or a\n"
    "       recovery code doesn't open it\n"
    "  28   refused: --make-key or --recover-key with no terminal (the codes are\n"
    "       shown, or asked for, only there)\n"
    "  130  stopped (Ctrl-C, SIGTERM or SIGHUP); --scan and --mask-study write\n"
    "       what they had, marked partial; --record-hashes keeps the records it\n"
    "       wrote\n"
    "A refusal changes nothing and creates nothing. Its reason goes to the\n"
    "terminal, or with no terminal to stderr as a short line that names no\n"
    "path but, at most, a volume's mount point.\n";

/* usage_lines are 5.20.6's new usage lines. */
static const char *const usage_lines[] = {
    "       qclone --scan [flags] FOLDER [FOLDER...]",
    "       qclone --mask-study [flags] FOLDER [FOLDER...]",
    "       qclone --record-hashes [flags] FOLDER [FOLDER...]",
    "       qclone --remove-revfs-xattrs [--apply] [flags] FOLDER [FOLDER...]",
    "       qclone --make-key | --show-key | --recover-key",
};

/* golden is tests/golden/qclone/help.txt with the machine's number of
 * performance cores in place of {PCORES}. */
static char *golden(void)
{
	char *path = P("%s/tests/golden/qclone/help.txt", t_repo());
	char *g = t_read_file(path, NULL);
	REQUIRE(g != NULL, "no golden help at %s", path);
	char *at = strstr(g, "{PCORES}");
	REQUIRE(at != NULL, "the golden help has no {PCORES}");
	*at = 0;
	return P("%s%d%s", g, ssdread_pcores(), at + strlen("{PCORES}"));
}

/* help_text: --help prints the whole help on stdout, the golden copy byte
 * for byte, ending with 5.20.5's exit-status section exactly, with the usage
 * lines and the two sections of 5.20.6 before it; exit 0, nothing on stderr,
 * with no terminal. v8: --workers is in the Scanning section with the
 * machine's number of performance cores, the study's output is
 * --create-mask-stats (its old name, still taken, isn't listed), and
 * FastCDC is Chk-PHTE. */
TEST(help_text)
{
	const char *tmp = t_tmpdir();
	char *usage = golden(); /* the checks below read it; qclone must print it */
	const char *flags[] = {"--help", "-h"};
	for (size_t i = 0; i < QC_LEN(flags); i++) {
		result r = run_notty(tmp, ARGS((char *)flags[i]));
		CHECK(r.code == 0, "%s: exit status %d, want 0", flags[i], r.code);
		CHECK(r.err[0] == 0, "%s: stderr \"%s\", want empty", flags[i], r.err);
		CHECK(strcmp(r.out, usage) == 0, "%s: stdout isn't the help text (golden):\n%s", flags[i], r.out);
	}
	char *tail = P("\n\n%s", exit_section);
	if (!str_has_suffix(usage, tail)) {
		const char *at = strstr(usage, "Errors never go to the terminal");
		t_fail(__FILE__, __LINE__, "the help's exit-status section isn't 5.20.5's, as amended; it reads:\n%s",
		       at ? at : "(missing)");
	}
	const char *codes[] = {"\n  17   refused: --buffer", "\n  18   refused: --remove-revfs-xattrs"};
	for (size_t i = 0; i < QC_LEN(codes); i++)
		CHECK(contains(usage, codes[i]), "the help doesn't list \"%s\"", codes[i] + 1);
	char *head = xstrndup(usage, (size_t)(strstr(usage, "\n\n") - usage));
	char *head_nl = P("%s\n", head);
	for (size_t i = 0; i < QC_LEN(usage_lines); i++) {
		char *l = P("%s\n", usage_lines[i]);
		CHECK(contains(head_nl, l), "the usage lines at the top lack \"%s\"", usage_lines[i]);
	}
	/* 5.20.6's sections: the wording may change, the facts can't; each flag
	 * is there, in its section, and both come before "Exit status:". */
	const char *scanning = strstr(usage, "\nScanning (writes nothing in the folders it reads):\n");
	/* qclone 9.1 W2: --record-hashes's section comes between them, and the
	 * removal is no longer "the one mode that changes the folders". */
	const char *recording =
	    strstr(usage, "\nHash records (writes one attribute to each file it reads, and nothing else):\n");
	const char *removing = strstr(usage, "\nRemoving old hash records:\n");
	const char *exit_at = strstr(usage, "\nExit status:\n");
	REQUIRE(scanning && recording && removing && exit_at && scanning < recording && recording < removing &&
	            removing < exit_at,
	        "the Scanning, Hash records and Removing old hash records sections aren't there, in order, before Exit "
	        "status");
	char *scan_sec = xstrndup(scanning, (size_t)(recording - scanning));
	char *record_sec = xstrndup(recording, (size_t)(removing - recording));
	const char *want_record[] = {"--record-hashes", "user.ai.treeflow.file.hmac-sha256", "HMAC-SHA256",
	                             "fresh",           "Symlinks are never followed",       "read-only is refused",
	                             "Touch ID",        "access times may change"};
	for (size_t i = 0; i < QC_LEN(want_record); i++)
		CHECK(contains(record_sec, want_record[i]), "the Hash records section lacks \"%s\"", want_record[i]);
	char *remove_sec = xstrndup(removing, (size_t)(exit_at - removing));
	char *workers = P("performance cores, %d of them", ssdread_pcores());
	const char *want_scan[] = {"--scan ", "--duplog FILE", "--files-only", "--cross-mounts", "--ignore-noatime",
	                           "--buffer SIZE", "--mask-study", "--create-mask-stats FILE", "queries/duplog/",
	                           "marked partial", "mounted noatime", "--workers N", workers, "Chk-PHTE",
	                           "front to back", "copy mode"};
	for (size_t i = 0; i < QC_LEN(want_scan); i++)
		CHECK(contains(scan_sec, want_scan[i]), "the Scanning section lacks \"%s\"", want_scan[i]);
	const char *want_remove[] = {"--remove-revfs-xattrs", "user.qrux.revfs.*", "--apply",
	                             "symlinks are never followed", "read-only is refused"};
	for (size_t i = 0; i < QC_LEN(want_remove); i++)
		CHECK(contains(remove_sec, want_remove[i]), "the Removing old hash records section lacks \"%s\"",
		      want_remove[i]);
	const char *gone[] = {"--no-sign", "--sign-bench", "--mtime-probe", "--create-fastcdc-mask-stats", "FastCDC"};
	for (size_t i = 0; i < QC_LEN(gone); i++)
		CHECK(!contains(usage, gone[i]), "the help still lists %s, which is gone (6.4, 6.11; v8)", gone[i]);
}

/* version_stdout: --version prints "qclone ..." on stdout and exits 0,
 * nothing on stderr, with no terminal (Homebrew's test and the release
 * script read it there). */
TEST(version_stdout)
{
	const char *tmp = t_tmpdir();
	result r = run_notty(tmp, ARGS("--version"));
	CHECK(r.code == 0 && r.err[0] == 0, "--version: exit %d, stderr \"%s\"; want 0, empty", r.code, r.err);
	size_t nl = 0;
	for (const char *p = r.out; *p; p++)
		nl += *p == '\n';
	CHECK(str_has_prefix(r.out, "qclone ") && nl == 1 && str_has_suffix(r.out, "\n"),
	      "--version printed \"%s\", want one line \"qclone ...\"", r.out);
	/* --version wins over a mode and its arguments, and over a bad flag
	 * value. */
	char *missing = path_join(tmp, "missing");
	r = run_notty(tmp, ARGS("--version", "--scan", missing));
	CHECK(r.code == 0 && str_has_prefix(r.out, "qclone ") && r.err[0] == 0,
	      "--version --scan: exit %d, stdout \"%s\", stderr \"%s\"", r.code, r.out, r.err);
	r = run_notty(tmp, ARGS("--version", "--readers", "0"));
	CHECK(r.code == 0 && str_has_prefix(r.out, "qclone "), "--version --readers 0: exit %d", r.code);
}

/* version_string: the version is "qclone " and the build's version (the
 * Makefile's QCLONE_VERSION, "dev" without one): Go's TestVersionFlag and
 * TestVersionString, which ran in-process. */
TEST(version_string)
{
	result r = run_notty(t_tmpdir(), ARGS("-version"));
	CHECK(r.code == 0, "-version exit status %d", r.code);
	REQUIRE(str_has_prefix(r.out, "qclone "), "-version printed \"%s\"", r.out);
	const char *v = r.out + strlen("qclone ");
	CHECK(v[0] != '\n' && strchr(v, ' ') == NULL, "the version \"%s\" is empty or has a space", v);
}
