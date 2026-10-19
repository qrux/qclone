/* test_cleanup.c: Go's cleanup_test.go: a count, an --apply and a second
 * one over the fixture (10.17), the refusals (7.6, 10.7), the read-only
 * volume (10.6), the output channels (7.8), a Ctrl-C halfway (7.16), no
 * helpers (10.8), and a ROOT given through a symlink. */
#include "fixture.h"

#include "xattr/xattr.h"

#include <fcntl.h>
#include <unistd.h>

/* count_only: without --apply nothing changes: the snapshot is the same in
 * every field but access time, change time included, and the counts by kind
 * and by name are the slow count's (spec qclone-v7.3 7.2, 7.8, 10.17). */
TEST(count_only)
{
	fixture *f = build_fixture(true);
	snapshot before = take_snapshot(f->root), outside = take_snapshot(f->outside);
	strvec base_list = listing(f->base);
	counts want = ref_counts(f->root);

	char *out;
	int code = run(options(f, false, P("%s/errs.txt", f->base)), &out);
	CHECK_INT(code, EXIT_OK);
	snapshot after = take_snapshot(f->root), after_out = take_snapshot(f->outside);
	same_snapshot("count only", &before, &after, false);
	same_snapshot("count only, outside", &outside, &after_out, false);
	strvec base_after = listing(f->base);
	same_listing("count only", &base_list, &base_after);

	report r = check_report("count only", out, f, &want, want.attrs, want.with_records, want.by_name);
	CHECK(!r.applied && !r.failed_line, "a count-only report says it removed or failed:\n%s", out);
	/* The slow count is checked against what the fixture was built to hold. */
	int links = link_records ? 1 : 0, files = 5;
	if (f->locked != NULL)
		files++;
	CHECK(want.dirs == 2 && want.links == links && want.files == files && want.by_name[NREC] == 1 &&
	          want.by_name[0] == files + links + 2,
	      "the slow count is off: dirs %d links %d files %d other %d v %d", want.dirs, want.links, want.files,
	      want.by_name[NREC], want.by_name[0]);
}

/* check_error_file: the error file holds lines for the one entry that failed
 * and no other, each with the operation, the path, the attribute's name and
 * the reason (7.7), and it's mode 0600. */
static void check_error_file(const char *path, const char *failed)
{
	struct stat st;
	if (stat(path, &st) != 0) {
		CHECK(false, "no error file: %s", strerror(errno));
		return;
	}
	CHECK((st.st_mode & 0777) == 0600, "the error file is mode %o, want 0600", st.st_mode & 0777);
	char *text = t_read_file(path, NULL);
	REQUIRE(text != NULL);
	char *want = P("%s:", failed);
	int lines = 0;
	for (char *l = strtok(text, "\n"); l != NULL; l = strtok(NULL, "\n")) {
		if (l[0] == '#')
			continue;
		lines++;
		CHECK(has_text(l, " remove ") && has_text(l, want) && has_text(l, CLEANUP_PREFIX) &&
		          has_text(l, "operation not permitted"),
		      "an error line without the operation, the path, the name and the reason: \"%s\"", l);
	}
	CHECK(lines > 0, "the error file has no error line");
	free(want);
	free(text);
}

/* apply: --apply takes off every record under the ROOT and nothing else:
 * the uchg file keeps its records and its flag and is the run's one failed
 * entry (exit 1), the link's outside target keeps its records, and every
 * other field is as it was but change and access times. A second --apply
 * removes nothing more, changes nothing at all, and exits 1 again for the
 * uchg file alone (7.3, 7.7, 7.16, 10.17). */
TEST(apply)
{
	fixture *f = build_fixture(true);
	snapshot before = take_snapshot(f->root), outside = take_snapshot(f->outside);
	counts want = ref_counts(f->root);
	const char *locked_rel = NULL;
	int locked_attrs = 0, want_code = EXIT_OK;
	if (f->locked != NULL) {
		locked_rel = "locked.txt";
		locked_attrs = NREC;
		want_code = EXIT_ERRORS;
	}

	char *errs1 = P("%s/errs-1.txt", f->base);
	char *out;
	int code = run(options(f, true, errs1), &out);
	CHECK(code == want_code, "exit %d, want %d", code, want_code);
	snapshot after = take_snapshot(f->root);
	for (size_t i = 0; i < after.n; i++)
		for (size_t k = 0; k < after.v[i].xattrs.n; k++)
			CHECK(!str_has_prefix(after.v[i].xattrs.v[k].name, CLEANUP_PREFIX) ||
			          (locked_rel != NULL && strcmp(after.v[i].rel, locked_rel) == 0),
			      "%s still has %s after --apply", after.v[i].rel, after.v[i].xattrs.v[k].name);
	snapshot expect = without_records(&before, locked_rel);
	same_snapshot("--apply", &expect, &after, true);
	snapshot outside_after = take_snapshot(f->outside);
	same_snapshot("--apply, outside", &outside, &outside_after, false);

	int by_name[NSLOT];
	for (int i = 0; i < NSLOT; i++)
		by_name[i] = want.by_name[i] - (i < NREC && f->locked != NULL ? 1 : 0);
	int touched = want.with_records - (f->locked != NULL ? 1 : 0);
	report r = check_report("--apply", out, f, &want, want.attrs - locked_attrs, touched, by_name);
	CHECK(r.applied, "the report doesn't say it removed:\n%s", out);

	if (f->locked == NULL) {
		CHECK(!exists(errs1), "a clean --apply made an error file");
		return;
	}
	const entry *le = snapshot_find(&after, locked_rel);
	REQUIRE(le != NULL, "locked.txt is gone");
	CHECK((le->flags & uf_immutable) != 0, "locked.txt lost uchg: flags %#x", le->flags);
	int left = prefixed(f->locked);
	CHECK(left == NREC, "locked.txt has %d records left, want all %d", left, NREC);
	CHECK(r.failed_line && r.failed_entries == 1 && r.failed_attrs == NREC,
	      "want a failed line for 1 entry and %d attributes kept:\n%s", NREC, out);
	check_error_file(errs1, f->locked);

	/* The second run: nothing to remove, nothing changed, ctime included. */
	char *errs2 = P("%s/errs-2.txt", f->base);
	code = run(options(f, true, errs2), &out);
	CHECK(code == EXIT_ERRORS, "second --apply: exit %d, want 1", code);
	snapshot again_snap = take_snapshot(f->root);
	same_snapshot("second --apply", &after, &again_snap, false);
	/* Only the uchg file still carries records; nothing is removed. */
	counts again = {.entries = want.entries, .files = 1};
	int zero[NSLOT] = {0};
	r = check_report("second --apply", out, f, &again, 0, 0, zero);
	CHECK(r.failed_line && r.failed_entries == 1 && r.failed_attrs == NREC,
	      "second --apply: want a failed line for 1 entry and %d attributes kept:\n%s", NREC, out);
	check_error_file(errs2, f->locked);
}

/* read_only_volume: a ROOT on a volume mounted read-only is refused with
 * exit 18, with and without --apply, before anything is walked or created;
 * the refusal's lines name the volume by its mount point, quoted, and no
 * other path (7.6, 10.17). Go's four subtests are the loop's four cases. */
TEST(read_only_volume)
{
	const char *mount = "/fake mount/Old's disk";
	for (int apply = 0; apply < 2; apply++)
		for (int default_errs = 0; default_errs < 2; default_errs++) {
			t_logf("apply=%d,default-errors=%d", apply, default_errs);
			fixture *f = build_fixture(false);
			char *cwd = P("%s/cwd", f->base);
			mkdir(cwd, 0755);
			int back = in_dir(cwd);
			snapshot before = take_snapshot(f->root);
			strvec base_list = listing(f->base);
			cleanup_options opt = options(f, apply, P("%s/errs.txt", f->base));
			if (default_errs)
				opt.errors = "";
			fake_fs fsys;
			fake_fs_init(&fsys, vol("apfs", true, true, mount));
			opt.fs = &fsys.fs;
			exit_refusal *ref = NULL;
			cleanup *r = cleanup_prepare(&opt, &ref);
			REQUIRE(r == NULL && ref != NULL, "apply %d: prepare gave a run, want a refusal", apply);
			CHECK(ref->code == EXIT_READONLY, "apply %d: code %d, want 18", apply, ref->code);
			char *lines = exit_refusal_error(ref);
			const char *want_line = "qclone: root 1's volume '/fake mount/Old'\\''s disk' is mounted read-only; "
			                        "nothing can be removed (exit 18)";
			CHECK(strcmp(lines, want_line) == 0, "apply %d: the refusal is\n  %s\nwant\n  %s", apply, lines, want_line);
			char *rest = xstrdup(lines);
			char *at = strstr(rest, "'/fake mount/Old'\\''s disk'");
			if (at != NULL)
				memmove(at, at + strlen("'/fake mount/Old'\\''s disk'"),
				        strlen(at + strlen("'/fake mount/Old'\\''s disk'")) + 1);
			CHECK(strchr(rest, '/') == NULL, "apply %d: the refusal names a path other than the mount point: %s",
			      apply, lines);
			char *want_path = P("qclone: root 1 is %s", quote(f->root));
			CHECK(ref->paths.n == 1 && strcmp(ref->paths.v[0], want_path) == 0,
			      "apply %d: the terminal-only lines are %zu, want the root's path", apply, ref->paths.n);
			CHECK(fsys.dirs == 0 && fsys.file_opens == 0, "apply %d: the refusal walked (%d folders, %d files opened)",
			      apply, fsys.dirs, fsys.file_opens);
			snapshot after = take_snapshot(f->root);
			same_snapshot("read-only refusal", &before, &after, false);
			strvec base_after = listing(f->base);
			same_listing("read-only refusal", &base_list, &base_after);
			exit_refusal_free(ref);
			back_dir(back);
		}
}

/* not_noatime_runs: with no noatime rule here (7.5), a volume reported
 * neither noatime nor read-only runs as any other: no exit 10. The run goes
 * through the seam and never opens a file. */
TEST(not_noatime_runs)
{
	for (int apply = 0; apply < 2; apply++) {
		fixture *f = build_fixture(false);
		counts want = ref_counts(f->root);
		cleanup_options opt = options(f, apply, P("%s/errs.txt", f->base));
		fake_fs fsys;
		fake_fs_init(&fsys, vol("apfs", false, false, "/fake"));
		opt.fs = &fsys.fs;
		char *out;
		int code = run(opt, &out);
		CHECK(code == EXIT_OK, "apply %d: exit %d, want 0 (10 would be the scan's noatime rule)", apply, code);
		check_report("not noatime", out, f, &want, want.attrs, want.with_records, want.by_name);
		CHECK(fsys.statfs > 0 && fsys.dirs > 0, "apply %d: the run didn't go through the seam (statfs %d, folders %d)",
		      apply, fsys.statfs, fsys.dirs);
		CHECK(fsys.file_opens == 0, "apply %d: %d files were opened; no file data is read (7.5)", apply,
		      fsys.file_opens);
		if (apply)
			for (size_t i = 0; i < want.order.n; i++) {
				char *p = P("%s/%s", f->root, want.order.v[i]);
				int n = prefixed(p);
				CHECK(n == 0, "%s still has %d records", want.order.v[i], n);
				free(p);
			}
	}
}

/* The other refusals (7.6, 10.7): each comes from prepare as an
 * exit_refusal with its own code, and nothing is created or changed. */
typedef struct {
	const char *name;
	int code;
	cleanup_options (*opt)(fixture *f);
} refusal_case;

static cleanup_options errors_in_root(fixture *f) { return options(f, true, P("%s/errs.txt", f->root)); }

static cleanup_options errors_deeper(fixture *f)
{
	return options(f, true, P("%s/folder-rec/deeper-folder/errs.txt", f->root));
}

static cleanup_options errors_through_link(fixture *f)
{
	char *link_path = P("%s/into-root", f->outside);
	REQUIRE(symlink(P("%s/folder-rec", f->root), link_path) == 0, "symlink: %s", strerror(errno));
	return options(f, true, P("%s/errs.txt", link_path));
}

static cleanup_options errors_relative(fixture *f)
{
	REQUIRE(chdir(P("%s/folder-rec", f->root)) == 0);
	return options(f, true, "errs.txt");
}

static cleanup_options default_errors_in_root(fixture *f)
{
	REQUIRE(chdir(P("%s/folder-rec", f->root)) == 0);
	return options(f, true, "");
}

static cleanup_options default_errors_count_only(fixture *f)
{
	REQUIRE(chdir(f->root) == 0);
	return options(f, false, "");
}

static cleanup_options second_inside_first(fixture *f)
{
	cleanup_options o = options(f, true, P("%s/errs.txt", f->base));
	char **roots = xcalloc(2, sizeof *roots);
	roots[0] = f->root;
	roots[1] = P("%s/folder-rec", f->root);
	o.roots = roots;
	o.nroots = 2;
	return o;
}

static cleanup_options first_inside_second(fixture *f)
{
	cleanup_options o = options(f, false, P("%s/errs.txt", f->base));
	char **roots = xcalloc(2, sizeof *roots);
	roots[0] = P("%s/folder-rec/deeper-folder", f->root);
	roots[1] = f->root;
	o.roots = roots;
	o.nroots = 2;
	return o;
}

static cleanup_options root_a_file(fixture *f)
{
	cleanup_options o = options(f, true, P("%s/errs.txt", f->base));
	char **roots = xcalloc(1, sizeof *roots);
	roots[0] = P("%s/alpha.txt", f->root);
	o.roots = roots;
	return o;
}

static cleanup_options root_a_link_to_file(fixture *f)
{
	cleanup_options o = options(f, true, P("%s/errs.txt", f->base));
	char **roots = xcalloc(1, sizeof *roots);
	roots[0] = P("%s/outside-link", f->root);
	o.roots = roots;
	return o;
}

static cleanup_options errors_other_case(fixture *f)
{
	char *d = path_dir(f->root);
	char *up = P("%s/FX", d);
	struct stat st;
	if (stat(up, &st) != 0)
		SKIP("the temporary folder's volume is case-sensitive");
	return options(f, true, P("%s/errs.txt", up));
}

TEST(refusals)
{
	refusal_case cases[] = {
	    {"errors in the root", EXIT_INSIDE, errors_in_root},
	    {"errors deeper in the root", EXIT_INSIDE, errors_deeper},
	    {"errors through a symlinked parent outside", EXIT_INSIDE, errors_through_link},
	    {"errors relative, with the current folder in the root", EXIT_INSIDE, errors_relative},
	    {"default errors, with the current folder in the root", EXIT_INSIDE, default_errors_in_root},
	    {"default errors, count only, with the current folder the root", EXIT_INSIDE, default_errors_count_only},
	    {"two roots, the second inside the first", EXIT_NESTED, second_inside_first},
	    {"two roots, the first inside the second", EXIT_NESTED, first_inside_second},
	    {"a root that's a file", EXIT_NOTDIR, root_a_file},
	    {"a root that's a link to a file", EXIT_NOTDIR, root_a_link_to_file},
	    {"errors in the root spelled in other letter case", EXIT_INSIDE, errors_other_case},
	};
	size_t n = QC_LEN(cases);
	if (strcmp(platform_name, "macOS") != 0)
		n--; /* the letter-case case is macOS's */
	for (size_t i = 0; i < n; i++) {
		const refusal_case *c = &cases[i];
		t_logf("%s", c->name);
		fixture *f = build_fixture(false);
		int back = in_dir(".");
		snapshot before = take_snapshot(f->root);
		cleanup_options opt = c->opt(f); /* may add a link outside, so that snapshot and the listing come after */
		snapshot outside = take_snapshot(f->outside);
		strvec base_list = listing(f->base);
		sbuf term = {0};
		opt.term = term_to_sbuf;
		opt.term_ctx = &term;
		exit_refusal *ref = NULL;
		cleanup *r = cleanup_prepare(&opt, &ref);
		REQUIRE(r == NULL && ref != NULL, "%s: prepare gave a run, want a refusal with exit %d", c->name, c->code);
		char *e = exit_refusal_error(ref);
		CHECK(ref->code == c->code, "%s: code %d, want %d: %s", c->name, ref->code, c->code, e);
		char *end = P("(exit %d)", c->code);
		CHECK(str_has_suffix(ref->lines.v[ref->lines.n - 1], end), "%s: the reason's line doesn't end with its code: %s",
		      c->name, ref->lines.v[ref->lines.n - 1]);
		CHECK(strchr(e, '/') == NULL, "%s: the refusal's lines name a path: %s", c->name, e);
		CHECK(term.n == 0, "%s: prepare wrote on the terminal: %s", c->name, sb_str(&term));
		snapshot after = take_snapshot(f->root), outside_after = take_snapshot(f->outside);
		same_snapshot(c->name, &before, &after, false);
		same_snapshot(c->name, &outside, &outside_after, false);
		strvec base_after = listing(f->base);
		same_listing(c->name, &base_list, &base_after);
		exit_refusal_free(ref);
		free(e);
		free(end);
		sb_free(&term);
		back_dir(back);
	}
}

/* capture_std runs fn with stdout and stderr pointed at files, and returns
 * what reached each. */
static void capture_std(void (*fn)(void *), void *arg, char **out, char **err)
{
	char *po = P("%s/captured-stdout", t_tmpdir()), *pe = P("%s/captured-stderr", t_tmpdir());
	int fo = open(po, O_WRONLY | O_CREAT | O_TRUNC, 0600), fe = open(pe, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	REQUIRE(fo >= 0 && fe >= 0);
	fflush(NULL);
	int old_out = dup(1), old_err = dup(2);
	dup2(fo, 1);
	dup2(fe, 2);
	fn(arg);
	fflush(NULL);
	dup2(old_out, 1);
	dup2(old_err, 2);
	close(old_out);
	close(old_err);
	close(fo);
	close(fe);
	*out = t_read_file(po, NULL);
	*err = t_read_file(pe, NULL);
	unlink(po);
	unlink(pe);
}

typedef struct {
	fixture *f;
	bool with_term, apply;
	sbuf term;
	int code;
} channels_case;

static void channels_run(void *arg)
{
	channels_case *c = arg;
	cleanup_options opt = options(c->f, c->apply, ""); /* the default error file, in cwd */
	if (c->with_term) {
		opt.term = term_to_sbuf;
		opt.term_ctx = &c->term;
	}
	exit_refusal *ref = NULL;
	cleanup *r = cleanup_prepare(&opt, &ref);
	if (r == NULL) {
		exit_refusal_free(ref);
		return;
	}
	c->code = cleanup_do(r);
	cleanup_free(r);
	/* And a refusal, through the same calls. */
	cleanup_options bad = options(c->f, c->apply, P("%s/errs.txt", c->f->root));
	if (c->with_term) {
		bad.term = term_to_sbuf;
		bad.term_ctx = &c->term;
	}
	r = cleanup_prepare(&bad, &ref);
	cleanup_free(r);
	exit_refusal_free(ref);
}

/* channels: nothing goes to stdout or stderr (7.8): with a terminal,
 * everything is on it; with none, nothing is shown anywhere, and a clean run
 * leaves no file behind. A refusal is returned, not printed. */
TEST(channels)
{
	for (int with_term = 1; with_term >= 0; with_term--)
		for (int apply = 0; apply < 2; apply++) {
			t_logf("terminal=%d,apply=%d", with_term, apply);
			fixture *f = build_fixture(false);
			char *cwd = P("%s/cwd", f->base);
			mkdir(cwd, 0755);
			int back = in_dir(cwd);
			channels_case c = {.f = f, .with_term = with_term, .apply = apply, .code = -1};
			char *out, *err;
			capture_std(channels_run, &c, &out, &err);
			CHECK(c.code == EXIT_OK, "exit %d, want 0", c.code);
			CHECK(out != NULL && err != NULL && out[0] == 0 && err[0] == 0,
			      "the package wrote on stdout \"%s\" and stderr \"%s\"", out, err);
			if (with_term)
				CHECK(has_text(sb_str(&c.term), "remove-revfs-xattrs: "), "nothing on the terminal: %s",
				      sb_str(&c.term));
			strvec got = listing(cwd);
			CHECK(got.n == 1, "a clean run left %zu files in the current folder", got.n - 1);
			sb_free(&c.term);
			back_dir(back);
		}
}

static void stop_it(cleanup *r, void *ctx) { cleanup_stop(r); }

/* interrupt: Ctrl-C halfway (7.16): the run stops after the entry in hand
 * with exit 130; the entries done keep their removals, the rest keep their
 * records, and a rerun finishes the job. */
TEST(interrupt)
{
	fixture *f = build_fixture(false);
	counts want = ref_counts(f->root);
	const size_t k = 5;
	REQUIRE(want.order.n > k + 2, "the fixture is too small to stop halfway: %zu entries", want.order.n);
	cleanup_options opt = options(f, true, P("%s/errs-1.txt", f->base));
	opt.after_entries = (int)k;
	opt.pause = stop_it;
	sbuf term = {0};
	opt.term = term_to_sbuf;
	opt.term_ctx = &term;
	exit_refusal *ref = NULL;
	cleanup *r = cleanup_prepare(&opt, &ref);
	REQUIRE(r != NULL, "prepare refused");
	int code = cleanup_do(r);
	cleanup_free(r);
	CHECK(code == EXIT_STOPPED, "exit %d, want 130", code);
	CHECK(has_text(sb_str(&term), "stopped (Ctrl-C)"), "the report doesn't say it stopped:\n%s", sb_str(&term));
	/* Hard-linked files are one inode: what's done to one path is done to
	 * the other, so the slow count's order (first path only) says what to
	 * expect for each inode. */
	int removed = 0, left = 0;
	for (size_t i = 0; i < want.order.n; i++) {
		const char *p = want.order.v[i];
		char *full = strcmp(p, ".") == 0 ? xstrdup(f->root) : P("%s/%s", f->root, p);
		int got = prefixed(full);
		free(full);
		if (i < k && got != 0)
			CHECK(false, "%s (entry %zu, before the stop) still has %d records", p, i + 1, got);
		else if (i >= k && got != want.records.v[i])
			CHECK(false, "%s (entry %zu, after the stop) has %d records, want its %d", p, i + 1, got, want.records.v[i]);
		else if (i < k)
			removed += want.records.v[i];
		else
			left += want.records.v[i];
	}
	REQUIRE(removed > 0 && left > 0, "not a halfway stop: %d removed, %d left", removed, left);
	int said = removed_count(sb_str(&term));
	CHECK(said == removed, "the stopped report should say %d removed:\n%s", removed, sb_str(&term));

	char *out;
	code = run(options(f, true, P("%s/errs-2.txt", f->base)), &out);
	CHECK(code == EXIT_OK, "rerun: exit %d, want 0", code);
	said = removed_count(out);
	CHECK(said == left, "the rerun should say %d removed:\n%s", left, out);
	for (size_t i = 0; i < want.order.n; i++) {
		const char *p = want.order.v[i];
		char *full = strcmp(p, ".") == 0 ? xstrdup(f->root) : P("%s/%s", f->root, p);
		int got = prefixed(full);
		CHECK(got == 0, "after the rerun %s still has %d records", p, got);
		free(full);
	}
	CHECK(!exists(P("%s/errs-1.txt", f->base)) && !exists(P("%s/errs-2.txt", f->base)),
	      "a run without errors made an error file");
	sb_free(&term);
}

/* no_helpers: with a fake qclone-sign and a fake smartctl first on PATH, a
 * count and an --apply both finish and neither was started (10.8). */
TEST(no_helpers)
{
	fixture *f = build_fixture(false);
	char *bin = P("%s/bin", f->base);
	char *marker = P("%s/helper-was-run", f->base);
	mkdir(bin, 0755);
	const char *helpers[] = {"qclone-sign", "smartctl"};
	for (size_t i = 0; i < QC_LEN(helpers); i++) {
		char *script = P("#!/bin/sh\necho \"$0 $*\" >> '%s'\n", marker);
		char *p = P("%s/%s", bin, helpers[i]);
		write_file(p, script, strlen(script));
		REQUIRE(chmod(p, 0755) == 0);
		free(script);
		free(p);
	}
	const char *old = getenv("PATH");
	char *path = P("%s:%s", bin, old ? old : "");
	setenv("PATH", path, 1);
	for (int apply = 0; apply < 2; apply++) {
		char *out;
		int code = run(options(f, apply, P("%s/errs.txt", f->base)), &out);
		CHECK(code == EXIT_OK, "apply %d: exit %d, want 0:\n%s", apply, code, out);
	}
	char *b = t_read_file(marker, NULL);
	CHECK(b == NULL, "a helper was started: %s", b);
}

/* root_through_symlink: a ROOT may be a symlink to the folder meant
 * (prepare follows it with stat, as the scan does, scan_fs.stat): the
 * folder's own records are removed like any other entry's, and the link
 * isn't "changed". */
TEST(root_through_symlink)
{
	fixture *f = build_fixture(false);
	char *link_path = P("%s/root-link", f->outside);
	REQUIRE(symlink(f->root, link_path) == 0, "symlink: %s", strerror(errno));
	char *errs = P("%s/errs.txt", f->base);
	cleanup_options opt = options(f, true, errs);
	char *roots[] = {link_path};
	opt.roots = roots;
	char *out;
	int code = run(opt, &out);
	if (code != EXIT_OK) {
		char *b = t_read_file(errs, NULL);
		CHECK(false, "a ROOT given as a link to a folder: exit %d, want 0; error file:\n%s", code, b);
	}
	int n = prefixed(f->root);
	CHECK(n == 0, "the ROOT folder's own records weren't removed through the link: %d left\n%s", n, out);
	const char *some[] = {"alpha.txt", "folder-rec"};
	for (size_t i = 0; i < QC_LEN(some); i++) {
		n = prefixed(P("%s/%s", f->root, some[i]));
		CHECK(n == 0, "%s still has %d records", some[i], n);
	}
}

/* error_file_through_symlink_stays_out: what the refusal above guards
 * against: with --errors spelled through a symlinked folder outside that
 * leads into the ROOT, the first error (the uchg file's) must not make the
 * error file inside the tree (7.6: "so even this mode creates nothing in the
 * tree"). */
TEST(error_file_through_symlink_stays_out)
{
	fixture *f = build_fixture(true);
	if (f->locked == NULL)
		SKIP("needs the uchg file to make an error (macOS)");
	char *link_path = P("%s/into-root", f->outside);
	REQUIRE(symlink(P("%s/folder-rec", f->root), link_path) == 0, "symlink: %s", strerror(errno));
	cleanup_options opt = options(f, true, P("%s/errs.txt", link_path));
	exit_refusal *ref = NULL;
	cleanup *r = cleanup_prepare(&opt, &ref);
	if (r == NULL) {
		exit_refusal_free(ref);
		return; /* refused, as it should be */
	}
	cleanup_do(r);
	cleanup_free(r);
	CHECK(!exists(P("%s/folder-rec/errs.txt", f->root)),
	      "the error file was made inside the ROOT, at folder-rec/errs.txt, through --errors' symlinked parent");
}

typedef struct {
	cleanup *r;
	atomic_bool done;
	int snaps;
} snap_state;

static void *snap_loop(void *arg)
{
	snap_state *st = arg;
	while (!atomic_load(&st->done)) {
		status_snapshot s = {0};
		cleanup_snapshot(st->r, &s);
		st->snaps++;
		status_snapshot_free(&s);
	}
	return NULL;
}

static void snap_paused(cleanup *r, void *ctx)
{
	status_snapshot s = {0};
	cleanup_snapshot(r, &s);
	CHECK(s.scanning && !s.done && s.files_done == 3, "mid-run: scanning %d done %d walked %lld", s.scanning, s.done,
	      (long long)s.files_done);
	CHECK(s.active.n == 1 && s.active.v[0].reading && s.reading == 1, "mid-run: %zu entries in hand", s.active.n);
	status_snapshot_free(&s);
}

/* snapshot_during_run (v8: new; Go had no test of Snapshot): the display's
 * snapshot, taken from another thread all through a run and from the pause
 * hook, then once at the end, shows the mode, its unit, the entry in hand
 * while walking, and the counts as the extra line. */
TEST(snapshot_during_run)
{
	fixture *f = build_fixture(false);
	counts want = ref_counts(f->root);
	cleanup_options opt = options(f, true, P("%s/errs.txt", f->base));
	opt.after_entries = 3;
	opt.pause = snap_paused;
	exit_refusal *ref = NULL;
	cleanup *r = cleanup_prepare(&opt, &ref);
	REQUIRE(r != NULL, "prepare refused");
	snap_state st = {.r = r};
	pthread_t t = thread_start(snap_loop, &st);
	int code = cleanup_do(r);
	atomic_store(&st.done, true);
	pthread_join(t, NULL);
	CHECK_INT(code, EXIT_OK);
	status_snapshot s = {0};
	cleanup_snapshot(r, &s);
	CHECK_STR(status_str(s.mode), "remove");
	CHECK_STR(status_str(s.unit), "entries");
	CHECK(s.done && !s.scanning && !s.canceled, "done %d scanning %d canceled %d", s.done, s.scanning, s.canceled);
	CHECK_INT(s.files_done, want.entries);
	CHECK_INT(s.files_total, want.entries);
	CHECK_INT(s.active.n, 0);
	CHECK(s.rate_ok && s.peak >= s.rate && s.peak >= s.avg, "rate %g avg %g peak %g", s.rate, s.avg, s.peak);
	char *line = P("records on %d files, %d folders, %d links; %d attributes removed", want.files, want.dirs,
	               want.links, want.attrs);
	REQUIRE(s.extra.n == 1, "%zu extra lines", s.extra.n);
	CHECK_STR(s.extra.v[0], line);
	CHECK_INT(s.errors, 0);
	CHECK_STR(status_str(s.error_file), P("%s/errs.txt", f->base));
	status_snapshot_free(&s);
	cleanup_free(r);
}
