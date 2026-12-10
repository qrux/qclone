/* Exit codes (spec qclone-v7.3 5.20, 10.7, 10.15, 10.19): every code 5.20
 * lists that can be produced from the command line on temporary folders,
 * each refusal with its own code, its reason's line ending "(exit N)", the
 * --help line after it and no usage text, nothing created, and with no
 * terminal no path on stderr. 3 (the memory budget) and 18 (a read-only
 * volume) need a simulated disk or a statfs seam, which only the scan's and
 * cleanup's own tests reach. Also here: an internal error's exit 4 and a
 * crash's backtrace in the error file (Go's crash_test.go). */
#include "helpers.h"

#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

/* fixture is the temporary folders the exit-code tests run on. */
typedef struct {
	char *tmp;       /* everything is under it */
	char *root;      /* a small tree to scan */
	char *inner;     /* a folder inside root */
	char *file;      /* a plain file, outside root */
	char *out;       /* a folder for outputs, outside root */
	char *existing;  /* a file that exists, in out */
	char *link;      /* a symlink in out, to a missing file */
	char *link_root; /* a symlink outside root, to root */
	char *src;       /* a copy source folder */
	char *src_a;     /* src's twin-named files: a/same and b/same */
	char *src_b;
} fixture;

static fixture *new_fixture(void)
{
	fixture *f = xcalloc(1, sizeof *f);
	f->tmp = xstrdup(t_tmpdir());
	f->root = path_join(f->tmp, "root");
	f->file = path_join(f->tmp, "plain.txt");
	f->out = path_join(f->tmp, "out");
	f->link_root = path_join(f->tmp, "to-root");
	f->src = path_join(f->tmp, "src");
	small_tree(f->root);
	f->inner = path_join(f->root, "b");
	small_tree(f->src);
	f->src_a = P("%s/pair/a/same", f->tmp);
	f->src_b = P("%s/pair/b/same", f->tmp);
	t_write_file(f->src_a, f->src_a, strlen(f->src_a));
	t_write_file(f->src_b, f->src_b, strlen(f->src_b));
	t_write_file(f->file, "not a folder\n", 13);
	REQUIRE(mkdir(f->out, 0755) == 0, "mkdir: %s", strerror(errno));
	f->existing = path_join(f->out, "existing.jsonl");
	t_write_file(f->existing, "", 0);
	f->link = path_join(f->out, "link.jsonl");
	char *nowhere = path_join(f->out, "nowhere");
	REQUIRE(symlink(nowhere, f->link) == 0, "symlink: %s", strerror(errno));
	REQUIRE(symlink(f->root, f->link_root) == 0, "symlink: %s", strerror(errno));
	return f;
}

/* A case: its name, its code, the current folder (NULL: f->tmp) and its
 * arguments. */
typedef struct {
	const char *name;
	int code;
	const char *dir;
	char *args[16];
} refusal_case;

/* refusal_codes runs each refusal with no terminal and checks its code, its
 * lines and that it created nothing (5.1.8, 5.20, 10.7, 10.15, 10.21). v8:
 * --workers, and --create-mask-stats with its old name. */
TEST(refusal_codes)
{
	fixture *f = new_fixture();
	char *errs = path_join(f->out, "errs.txt");
	char *dst = path_join(f->tmp, "dst");
	char *missing = path_join(f->tmp, "missing");
	char *in_missing_m = P("%s/missing/m.txt", f->tmp), *in_missing_e = P("%s/missing/e.txt", f->tmp),
	     *in_missing_d = P("%s/missing/d.jsonl", f->tmp);
	char *inner_d = path_join(f->inner, "d.jsonl"), *inner_e = path_join(f->inner, "e.txt");
	char *link_d = path_join(f->link_root, "d.jsonl");
	char *out_d = path_join(f->out, "d.jsonl");
	char *src_dst = P("%s/b/dst", f->src);
	char *file_slash = P("%s/", f->file);
#define SCAN "--scan", "--ignore-noatime", "--buffer", "4G"
#define STUDY "--mask-study", "--ignore-noatime", "--buffer", "4G"
	refusal_case cases[] = {
	    /* 2: bad usage. */
	    {"unknown flag", EXIT_USAGE, NULL, {"--bogus", f->src, dst}},
	    {"--max-readers 0", EXIT_USAGE, NULL, {"--max-readers", "0", f->src, dst}},
	    {"--order xyz", EXIT_USAGE, NULL, {"--order", "xyz", f->src, dst}},
	    {"--buffer 10", EXIT_USAGE, NULL, {"--buffer", "10", f->src, dst}},
	    {"--scratch not a folder", EXIT_USAGE, NULL, {"--scratch", f->file, f->src, dst}},
	    {"--readers not a number", EXIT_USAGE, NULL, {"--readers", f->file, f->src, dst}},
	    {"copy with one argument", EXIT_USAGE, NULL, {f->src}},
	    {"--scan with no folder", EXIT_USAGE, NULL, {SCAN}},
	    {"--survey with two folders", EXIT_USAGE, NULL, {"--survey", f->root, f->src}},
	    {"--survey with a bad --layout", EXIT_USAGE, NULL, {"--survey", "--layout", f->file, f->root}},
	    {"--no-sign", EXIT_USAGE, NULL, {"--no-sign", f->src, dst}},
	    {"--sign-bench", EXIT_USAGE, NULL, {"--sign-bench"}},
	    {"--mtime-probe", EXIT_USAGE, NULL, {"--mtime-probe", f->root}},
	    {"--cleanup", EXIT_USAGE, NULL, {"--cleanup", f->src, dst}},
	    {"--report", EXIT_USAGE, NULL, {"--report", f->src, dst}},
	    {"a flag with no value", EXIT_USAGE, NULL, {SCAN, f->root, "--duplog"}},
	    {"--errors with an empty name", EXIT_USAGE, NULL, {SCAN, "--errors", "", f->root}},
	    {"--medium-src neither ssd nor hdd", EXIT_USAGE, NULL, {SCAN, "--medium-src", f->file, f->root}},
	    {"--workers 0", EXIT_USAGE, NULL, {SCAN, "--workers", "0", f->root}},
	    {"--workers not a number", EXIT_USAGE, NULL, {SCAN, "--workers", f->file, f->root}},
	    {"--create-mask-stats with an empty name", EXIT_USAGE, NULL, {STUDY, "--create-mask-stats", "", f->root}},
	    {"a bad boolean value", EXIT_USAGE, NULL, {"--scan=maybe", f->root}},

	    /* 11: an output inside a scanned tree. */
	    {"--duplog inside the root", EXIT_INSIDE, NULL, {SCAN, "--duplog", inner_d, "--errors", errs, f->root}},
	    {"--duplog inside through a symlinked parent", EXIT_INSIDE, NULL,
	     {SCAN, "--duplog", link_d, "--errors", errs, f->root}},
	    {"--errors inside the root", EXIT_INSIDE, NULL, {SCAN, "--errors", inner_e, f->root}},
	    {"default error file with the current folder inside the root", EXIT_INSIDE, f->inner, {SCAN, f->root}},
	    {"removal's default error file inside the root", EXIT_INSIDE, f->inner, {"--remove-revfs-xattrs", f->root}},

	    /* 12: --duplog names something that exists. */
	    {"--duplog an existing file", EXIT_EXISTS, NULL, {SCAN, "--duplog", f->existing, "--errors", errs, f->root}},
	    {"--duplog an existing symlink", EXIT_EXISTS, NULL, {SCAN, "--duplog", f->link, "--errors", errs, f->root}},
	    {"--create-mask-stats an existing file", EXIT_EXISTS, NULL,
	     {STUDY, "--create-mask-stats", f->existing, "--errors", errs, f->root}},
	    {"--create-fastcdc-mask-stats an existing file", EXIT_EXISTS, NULL,
	     {STUDY, "--create-fastcdc-mask-stats", f->existing, "--errors", errs, f->root}},

	    /* 13: an output that can't be created. */
	    {"--create-mask-stats in a missing folder", EXIT_CREATE, NULL,
	     {STUDY, "--create-mask-stats", in_missing_m, "--errors", errs, f->root}},
	    {"--create-fastcdc-mask-stats in a missing folder", EXIT_CREATE, NULL,
	     {STUDY, "--create-fastcdc-mask-stats", in_missing_m, "--errors", errs, f->root}},
	    {"--errors in a missing folder", EXIT_CREATE, NULL, {SCAN, "--errors", in_missing_e, f->root}},
	    {"--duplog in a missing folder", EXIT_CREATE, NULL,
	     {SCAN, "--duplog", in_missing_d, "--errors", errs, f->root}},

	    /* 14: one root inside another. */
	    {"--scan with nested roots", EXIT_NESTED, NULL, {SCAN, "--errors", errs, f->root, f->inner}},
	    {"--remove-revfs-xattrs with nested roots", EXIT_NESTED, NULL,
	     {"--remove-revfs-xattrs", "--errors", errs, f->inner, f->root}},

	    /* 15: a root that isn't a folder. */
	    {"--scan of a file", EXIT_NOTDIR, NULL, {SCAN, "--errors", errs, f->file}},
	    {"--scan of a missing folder", EXIT_NOTDIR, NULL, {SCAN, "--errors", errs, missing}},
	    {"--survey of a file", EXIT_NOTDIR, NULL, {"--survey", f->file}},
	    {"--remove-revfs-xattrs of a file", EXIT_NOTDIR, NULL, {"--remove-revfs-xattrs", "--errors", errs, f->file}},

	    /* 16: flags that don't go together. */
	    {"--scan --rescue", EXIT_FLAGS, NULL, {SCAN, "--rescue", f->root}},
	    {"--scan --verify", EXIT_FLAGS, NULL, {SCAN, "--verify", f->root}},
	    {"--scan --layout", EXIT_FLAGS, NULL, {SCAN, "--layout", "finder", f->root}},
	    {"--scan --order", EXIT_FLAGS, NULL, {SCAN, "--order", "dfs", f->root}},
	    {"--scan --medium-dst", EXIT_FLAGS, NULL, {SCAN, "--medium-dst", "ssd", f->root}},
	    {"--scan --no-erc", EXIT_FLAGS, NULL, {SCAN, "--no-erc", f->root}},
	    {"--scan --scratch", EXIT_FLAGS, NULL, {SCAN, "--scratch", f->out, f->root}},
	    {"--scan --simulate", EXIT_FLAGS, NULL, {SCAN, "--simulate", "degraded", f->root}},
	    {"--scan --survey", EXIT_FLAGS, NULL, {SCAN, "--survey", f->root}},
	    {"--scan --remove-revfs-xattrs", EXIT_FLAGS, NULL, {SCAN, "--remove-revfs-xattrs", f->root}},
	    {"--scan --mask-study", EXIT_FLAGS, NULL, {SCAN, "--mask-study", f->root}},
	    {"--scan --create-mask-stats", EXIT_FLAGS, NULL, {SCAN, "--create-mask-stats", out_d, f->root}},
	    {"--apply alone", EXIT_FLAGS, NULL, {"--apply", f->src, dst}},
	    {"--files-only with --mask-study", EXIT_FLAGS, NULL, {"--mask-study", "--files-only", "--ignore-noatime", f->root}},
	    {"--ignore-noatime with --remove-revfs-xattrs", EXIT_FLAGS, NULL,
	     {"--remove-revfs-xattrs", "--ignore-noatime", f->root}},
	    {"--duplog with --remove-revfs-xattrs", EXIT_FLAGS, NULL, {"--remove-revfs-xattrs", "--duplog", out_d, f->root}},
	    {"--duplog when copying", EXIT_FLAGS, NULL, {"--duplog", out_d, f->src, dst}},
	    {"--workers when copying", EXIT_FLAGS, NULL, {"--workers", "4", f->src, dst}},
	    {"--workers with --remove-revfs-xattrs", EXIT_FLAGS, NULL, {"--remove-revfs-xattrs", "--workers", "4", f->root}},
	    {"--workers with --survey", EXIT_FLAGS, NULL, {"--survey", "--workers", "4", f->root}},
	    {"--create-fastcdc-mask-stats when copying", EXIT_FLAGS, NULL,
	     {"--create-fastcdc-mask-stats", out_d, f->src, dst}},

	    /* 17: no room for the SSD hold. */
	    {"--buffer 1G on an SSD root", EXIT_HOLD, NULL,
	     {"--scan", "--ignore-noatime", "--buffer", "1G", "--errors", errs, f->root}},

	    /* 19 to 22: copy mode's refusals. */
	    {"a missing source", EXIT_SOURCE, NULL, {f->src, missing, dst}},
	    {"a file source ending in /", EXIT_SOURCE, NULL, {file_slash, dst}},
	    {"the destination is a file", EXIT_DSTFILE, NULL, {f->src, f->file}},
	    {"the destination inside a source", EXIT_INTO, NULL, {f->src, src_dst}},
	    {"two sources with one name", EXIT_COLLIDE, NULL, {f->src_a, f->src_b, dst}},
	};
#undef SCAN
#undef STUDY
	char **forbid = paths_of(f->tmp);
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		const refusal_case *c = &cases[i];
		char *before = listing(f->tmp);
		result r = run_notty(c->dir ? c->dir : f->tmp, c->args);
		check_refusal(c->name, &r, c->code, forbid);
		char *after = listing(f->tmp);
		CHECK(strcmp(before, after) == 0, "%s: the refusal changed the temporary folder:\nbefore %s\nafter  %s",
		      c->name, before, after);
	}
}

/* refusal_wording: the v8 refusals' lines name the flag by its v8 name, the
 * old name of the study's output included. */
TEST(refusal_wording)
{
	fixture *f = new_fixture();
	char *out_d = path_join(f->out, "d.jsonl"), *dst = path_join(f->tmp, "dst");
	struct {
		char *args[8];
		const char *line;
	} cases[] = {
	    {{"--workers", "4", f->src, dst}, "qclone: --workers goes only with --scan, --mask-study or --record-hashes (exit 16)"},
	    {{"--scan", "--workers", "0", f->root}, "qclone: --workers must be 1 to 256 (exit 2)"},
	    {{"--scan", "--create-fastcdc-mask-stats", out_d, f->root},
	     "qclone: --create-mask-stats can't be combined with --scan (exit 16)"},
	    {{"--create-fastcdc-mask-stats", out_d, f->src, dst},
	     "qclone: --create-mask-stats goes only with --mask-study (exit 16)"},
	    {{"--mask-study", "--create-fastcdc-mask-stats=", f->root},
	     "qclone: --create-mask-stats needs a file name (exit 2)"},
	    {{"--readers", "x", f->src, dst}, "qclone: --readers: bad value (exit 2)"},
	    {{"-j=0x", f->src, dst}, "qclone: --j: bad value (exit 2)"},
	    {{"--bogus", f->src, dst}, "qclone: flag provided but not defined: -bogus (exit 2)"},
	    {{"--scan", "--mask-study", f->root}, "qclone: --mask-study can't be combined with --scan (exit 16)"},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		result r = run_notty(f->tmp, cases[i].args);
		strvec ls = lines_of(r.err);
		CHECK(ls.n == 2 && strcmp(ls.v[0], cases[i].line) == 0, "case %zu: stderr is\n%s\nwant the line \"%s\"", i,
		      r.err, cases[i].line);
		strvec_free(&ls);
	}
}

/* refusal_letter_case: on a case-insensitive volume (macOS's default),
 * --duplog inside the root spelled with other letter case is still inside
 * it: exit 11 (10.7). */
TEST(refusal_letter_case)
{
	fixture *f = new_fixture();
	char *upper = path_join(f->tmp, "ROOT");
	struct stat st;
	if (stat(upper, &st) != 0)
		SKIP("the temporary folder's volume is case-sensitive");
	char *before = listing(f->tmp);
	char *dup = P("%s/B/d.jsonl", upper), *e = path_join(f->out, "e.txt");
	result r = run_notty(f->tmp, ARGS("--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors", e,
	                                  f->root));
	check_refusal("letter case", &r, EXIT_INSIDE, paths_of(f->tmp));
	CHECK(strcmp(before, listing(f->tmp)) == 0, "the refusal changed the temporary folder");
}

/* refusal_noatime: a scan of the temporary folder without --ignore-noatime
 * is refused with exit 10, since it isn't on a noatime volume; the lines may
 * name the volume's mount point, nothing inside it (5.3.4, 10.6). */
TEST(refusal_noatime)
{
	fixture *f = new_fixture();
	if (noatime_or_read_only(f->root))
		SKIP("the temporary folder's volume is mounted noatime or read-only");
	char *before = listing(f->tmp);
	char *e = path_join(f->out, "e.txt");
	const char *modes[] = {"--scan", "--mask-study"};
	for (size_t i = 0; i < QC_LEN(modes); i++) {
		result r = run_notty(f->tmp, ARGS((char *)modes[i], "--errors", e, f->root));
		check_refusal(modes[i], &r, EXIT_NOATIME, paths_of(f->tmp));
		CHECK(contains(r.err, "--ignore-noatime") && contains(r.err, "noatime"),
		      "%s: the refusal doesn't give the remount command and --ignore-noatime:\n%s", modes[i], r.err);
	}
	CHECK(strcmp(before, listing(f->tmp)) == 0, "the refusal changed the temporary folder");
}

/* exit_errors: a copy with an unreadable source file finishes with exit 1,
 * the error file listing it, and nothing on stdout or stderr (5.20). */
TEST(exit_errors)
{
	if (geteuid() == 0)
		SKIP("root reads a mode-0000 file");
	const char *tmp = t_tmpdir();
	char *src = path_join(tmp, "src");
	small_tree(src);
	char *bad = P("%s/a/one.jpg", src);
	REQUIRE(chmod(bad, 0) == 0, "chmod: %s", strerror(errno));
	char *errs = path_join(tmp, "errs.txt"), *dst = path_join(tmp, "dst");
	result r = run_notty(tmp, ARGS("--errors", errs, src, dst));
	chmod(bad, 0644);
	CHECK_INT(r.code, EXIT_ERRORS);
	CHECK(r.out[0] == 0 && r.err[0] == 0, "stdout \"%s\" and stderr \"%s\", want both empty", r.out, r.err);
	char *b = t_read_file(errs, NULL);
	REQUIRE(b != NULL, "no error file");
	CHECK(contains(b, "one.jpg"), "the error file doesn't list the unreadable file:\n%s", b);
}

/* check_internal: an internal error's run: exit 4, nothing on stdout, and
 * the error file holding the crash, its reason and its backtrace. Unlike
 * Go's recovered panic, the C build's qc_fatal line and the backtrace also
 * go to stderr (the crash handler writes both). */
static void check_internal(const char *what, const result *r, const char *errs)
{
	CHECK(r->code == EXIT_INTERNAL, "%s: exit status %d, want %d (stderr \"%s\")", what, r->code, EXIT_INTERNAL,
	      r->err);
	CHECK(r->out[0] == 0, "%s: stdout \"%s\", want empty", what, r->out);
	CHECK(contains(r->err, "qclone: fatal: a test hook's panic") && contains(r->err, "backtrace:"),
	      "%s: stderr doesn't hold the fatal line and the backtrace:\n%s", what, r->err);
	char *b = t_read_file(errs, NULL);
	if (b == NULL) {
		t_fail(__FILE__, __LINE__, "%s: no error file", what);
		return;
	}
	CHECK(contains(b, "panic") && contains(b, "a test hook's panic") && contains(b, "backtrace:"),
	      "%s: the error file doesn't hold the crash's reason and backtrace:\n%s", what, b);
}

static char *const panic_env[] = {"QCLONE_TEST_HOOK=panic", NULL};

/* exit_internal: a run whose test hook stops it part way with an internal
 * error exits 4, the trace in the error file, and, for a scan, the dup log
 * left empty (5.18.8, 10.13, 10.16). Go's TestExitInternal; the copy case
 * is also Go's TestCopyPanicInProcess (the hook at a display tick). */
TEST(exit_internal)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	const char *names[] = {"a/one", "a/two", "b/three", "b/c/four"};
	const int sizes[] = {3 << 20, 2 << 20, 1 << 20, 4 << 20};
	write_tree(root, names, sizes, QC_LEN(names));
	{ /* scan */
		char *errs = path_join(tmp, "scan-errs.txt"), *dup = path_join(tmp, "scan.jsonl");
		result r = run_notty_env(tmp, panic_env,
		                         ARGS("--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors", errs, root));
		check_internal("scan", &r, errs);
		struct stat st;
		if (stat(dup, &st) != 0)
			t_fail(__FILE__, __LINE__, "the dup log is gone: %s", strerror(errno));
		else
			CHECK(st.st_size == 0, "the dup log holds %lld bytes after a crash, want it left empty",
			      (long long)st.st_size);
	}
	{ /* copy */
		char *errs = path_join(tmp, "copy-errs.txt"), *dst = path_join(tmp, "dst");
		result r = run_notty_env(tmp, panic_env, ARGS("--simulate", "degraded", "--errors", errs, root, dst));
		check_internal("copy", &r, errs);
	}
	{ /* remove-revfs-xattrs */
		char *errs = path_join(tmp, "remove-errs.txt");
		result r = run_notty_env(tmp, panic_env, ARGS("--remove-revfs-xattrs", "--errors", errs, root));
		check_internal("remove-revfs-xattrs", &r, errs);
	}
}

/* exit_internal_default_error_file: without --errors, an internal error's
 * crash still lands in the default error file, made then (Go's LogPanic
 * did the same). */
TEST(exit_internal_default_error_file)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root"), *run_dir = path_join(tmp, "here");
	small_tree(root);
	REQUIRE(mkdir(run_dir, 0755) == 0, "mkdir: %s", strerror(errno));
	result r = run_notty_env(run_dir, panic_env, ARGS("--scan", "--ignore-noatime", "--buffer", "4G", root));
	CHECK_INT(r.code, EXIT_INTERNAL);
	char *ls = listing(run_dir);
	strvec names = lines_of(ls);
	REQUIRE(names.n == 2 && str_has_suffix(names.v[1], "-qclone-errors.txt"),
	        "the run's folder holds:\n%s\nwant only the default error file", ls);
	char *path = path_join(run_dir, names.v[1]);
	char *b = t_read_file(path, NULL);
	CHECK(contains(b, "# qclone errors") && contains(b, "a test hook's panic") && contains(b, "backtrace:"),
	      "the default error file doesn't hold the crash:\n%s", b);
}

/* big_tree is enough data that a scan takes a moment, so a SIGINT can land
 * part way. */
static void big_tree(const char *root)
{
	const char *names[96];
	int sizes[96];
	for (int i = 0; i < 96; i++) {
		names[i] = P("%c/f%s", 'a' + i % 8, itoa3(i));
		sizes[i] = 2 << 20;
	}
	write_tree(root, names, sizes, 96);
}

/* run_signaled runs the binary with no terminal, waits until file exists
 * (the scan has made its outputs and set up its signal handling just
 * after), and sends SIGINT. */
static result run_signaled(const char *dir, const char *file, char *const args[], bool *signaled)
{
	spawned *s = spawn_notty(dir, NULL, args);
	*signaled = false;
	int64_t deadline = mono_ns() + 30 * NS_S;
	while (!spawned_done(s)) {
		REQUIRE(mono_ns() < deadline, "the scan didn't end");
		sleep_ns(2 * NS_MS);
		if (!*signaled && access(file, F_OK) == 0) {
			sleep_ns(15 * NS_MS);
			kill(spawned_pid(s), SIGINT);
			*signaled = true;
		}
	}
	return spawned_wait(s, 30);
}

/* exit_stopped: SIGINT shortly after a scan starts stops it with exit 130,
 * stdout and stderr empty, and the dup log written marked partial (5.18.5,
 * 10.13). A scan that finished first exits 0 with a complete log. */
TEST(exit_stopped)
{
	const char *tmp = t_tmpdir();
	char *root = path_join(tmp, "root");
	big_tree(root);
	int stopped = 0;
	for (int try = 0; try < 3 && stopped == 0; try++) {
		char *dup = P("%s/dup%s.jsonl", tmp, itoa3(try)), *errs = P("%s/errs%s.txt", tmp, itoa3(try));
		bool signaled;
		result r = run_signaled(tmp, dup,
		                        ARGS("--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors", errs, root),
		                        &signaled);
		if (!signaled)
			t_logf("try %d: the dup log never appeared before the scan ended", try);
		CHECK(r.out[0] == 0 && r.err[0] == 0, "stdout \"%s\" and stderr \"%s\", want both empty", r.out, r.err);
		jv *h = dup_header(dup);
		if (r.code == EXIT_STOPPED) {
			stopped++;
			const char *by = jstr(h, "stopped_by");
			CHECK(jis_false(h, "complete") && by != NULL && strcmp(by, "interrupt") == 0,
			      "exit 130, but the dup log's header says complete %d, stopped_by %s; want false, \"interrupt\"",
			      jis_true(h, "complete"), by ? by : "null");
			CHECK(json_get(h, "note") != NULL, "a partial dup log's header has no note");
		} else if (r.code == EXIT_OK) {
			t_logf("try %d: the scan finished before the signal", try);
			CHECK(jis_true(h, "complete"), "exit 0, but the dup log's header doesn't say complete");
		} else {
			REQUIRE(false, "exit status %d, want 130 (or 0 if it finished first)", r.code);
		}
		json_free(h);
	}
	if (stopped == 0)
		t_logf("every try finished before SIGINT landed; 130 not seen");
}

/* crash_traceback_to_named_error_file: a crash's traceback goes to the error
 * file the user named, not only to stderr, which the full-screen display can
 * hide (Q): SIGQUIT part way through a scan and a copy leaves a backtrace in
 * the --errors file. Without --errors nothing is made at the start. Go's
 * crash_test.go; C's backtrace shows the thread the signal landed on, where
 * Go's showed every goroutine. */
TEST(crash_traceback_to_named_error_file)
{
	const char *base = t_tmpdir();
	char *root = path_join(base, "tree");
	const char *names[40];
	int sizes[40];
	for (int i = 0; i < 40; i++) {
		names[i] = P("d%d/f%02d.bin", i % 4, i);
		sizes[i] = 6 << 20;
	}
	write_tree(root, names, sizes, 40);
	char *scan_errs = path_join(base, "scan-errors.txt"), *copy_errs = path_join(base, "copy-errors.txt");
	char *root_slash = P("%s/", root), *dst = path_join(base, "dst");
	struct {
		const char *name;
		const char *errs;
		char *args[10];
	} cases[] = {
	    {"scan", scan_errs, {"--scan", "--ignore-noatime", "--errors", scan_errs, root}},
	    {"copy", copy_errs, {"--simulate", "degraded", "--errors", copy_errs, root_slash, dst}},
	};
	for (size_t i = 0; i < QC_LEN(cases); i++) {
		/* the signal lands once the error file is made (with the crash
		 * output pointed at it just after), a little into the run; a run
		 * that finished first is tried again */
		result r = {0};
		for (int try = 0; try < 3; try++) {
			unlink(cases[i].errs);
			spawned *s = spawn_notty(base, NULL, cases[i].args);
			int64_t deadline = mono_ns() + 30 * NS_S;
			while (access(cases[i].errs, F_OK) != 0 && !spawned_done(s) && mono_ns() < deadline)
				sleep_ns(NS_MS);
			sleep_ns(20 * NS_MS);
			kill(spawned_pid(s), SIGQUIT);
			r = spawned_wait(s, 60);
			if (r.code != EXIT_OK)
				break;
			t_logf("%s, try %d: the run finished before SIGQUIT", cases[i].name, try);
		}
		if (r.code == EXIT_OK)
			continue;
		char *b = t_read_file(cases[i].errs, NULL);
		REQUIRE(b != NULL, "%s: no error file", cases[i].name);
		CHECK(str_has_prefix(b, "# qclone errors") && contains(b, "SIGQUIT") && contains(b, "backtrace:"),
		      "%s: the error file holds no traceback (exit %d):\n%.600s", cases[i].name, r.code, b);
		CHECK(r.code == 128 + SIGQUIT, "%s: exit status %d, want death by SIGQUIT", cases[i].name, r.code);
		CHECK(contains(r.err, "SIGQUIT") && contains(r.err, "backtrace:"), "%s: stderr holds no traceback:\n%s",
		      cases[i].name, r.err);
	}
	/* No --errors: nothing at the start, as before (made only at the first
	 * error). */
	char *dir = path_join(base, "clean");
	REQUIRE(mkdir(dir, 0755) == 0, "mkdir: %s", strerror(errno));
	char *d0 = path_join(root, "d0");
	result r = run_notty(dir, ARGS("--scan", "--ignore-noatime", "--buffer", "4G", d0));
	REQUIRE(r.code == 0, "exit %d", r.code);
	CHECK(strcmp(listing(dir), ".") == 0, "a clean scan without --errors left files:\n%s", listing(dir));
}
