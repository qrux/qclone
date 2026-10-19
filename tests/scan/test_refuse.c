/* test_refuse.c: Go's refuse_test.go: access times (10.6), mounts crossed,
 * the refusals (10.7), the hold and the open-files cap (5.7.3, 10.9). */
#include "helpers.h"

#include "ui/ui.h"

#include <dirent.h>
#include <unistd.h>

/* refusal prepares a scan that must be refused with code, and checks that
 * nothing was created anywhere: the tree, its parent folder and the
 * outputs' folder are as they were. */
static exit_refusal *refusal(fixture *fx, scan_options o, int code)
{
	char *before = snapshot(fx->root), *parent = listing(fx->base);
	exit_refusal *r = NULL;
	scan *s = scan_prepare(&o, &r);
	if (s != NULL) {
		scan_free(s);
		REQUIRE(false, "not refused (want exit %d)", code);
	}
	REQUIRE(r != NULL, "no refusal");
	CHECK(r->code == code, "exit %d, want %d: %s", r->code, code, r->lines.v[0]);
	char want[32];
	snprintf(want, sizeof want, "(exit %d)", code);
	CHECK(str_has_suffix(r->lines.v[r->lines.n - 1], want), "the reason's line doesn't end with its code: %s",
	      r->lines.v[r->lines.n - 1]);
	char *after = snapshot(fx->root), *now = listing(fx->base);
	CHECK(strcmp(after, before) == 0 && strcmp(now, parent) == 0, "a refusal changed or created something");
	for (size_t i = 0; i < r->lines.n; i++)
		CHECK(!has_text(r->lines.v[i], fx->root), "a stderr line names a path: %s", r->lines.v[i]);
	free(before);
	free(parent);
	free(after);
	free(now);
	return r;
}

/* noatime_refused: a volume not mounted noatime or read-only is refused
 * (10), with the remount command for its mount point, quoted, the macOS or
 * the Linux form, and the mention of --ignore-noatime; reporting noatime or
 * read-only it runs. No file is opened with O_NOATIME (the recorder
 * checks). */
TEST(noatime_refused)
{
	fixture *fx = make_fixture(false, NULL);
	char *out = P("%s/out", fx->base);
	mkdir(out, 0755);
	const char *mps[] = {"/Volumes/Photos", "/Volumes/Bob's Disk", "/Volumes/odd\x1bname"};
	for (size_t i = 0; i < QC_LEN(mps); i++) {
		recorder *rec = rec_new(fx->root, NULL);
		rec_set_vol(rec, vol("apfs", false, false, mps[i]));
		scan_options o = opts(rec, out, fx->root, NULL);
		exit_refusal *r = refusal(fx, o, EXIT_NOATIME);
		char *all = strvec_join(&r->lines, "\n");
#if defined(__linux__)
		const char *form = "sudo mount -o remount,noatime ";
#else
		const char *form = "sudo mount -u -o noatime ";
#endif
		char *q = ui_shell_quote(mps[i]);
		char *want = P("%s%s", form, q);
		CHECK(has_text(all, want), "no remount command for %s:\n%s", q, all);
		CHECK(has_text(all, "--ignore-noatime") && has_text(all, "root 1's volume"),
		      "the block lacks --ignore-noatime or the root's number:\n%s", all);
		CHECK(strchr(all, 0x1b) == NULL, "an escape character reached the lines");
		char *qr = ui_shell_quote(fx->root);
		CHECK(r->paths.n == 1 && has_text(r->paths.v[0], qr), "the terminal-only lines: %zu", r->paths.n);
		free(qr);
		free(q);
		free(want);
		free(all);
		exit_refusal_free(r);
	}
	char *q = ui_shell_quote("/Volumes/Bob's Disk");
	CHECK_STR(q, "'/Volumes/Bob'\\''s Disk'");
	free(q);
	q = ui_shell_quote("/Volumes/odd\x1bname");
	CHECK_STR(q, "$'/Volumes/odd\\x1bname'");
	free(q);
	scan_volume vs[] = {vol("apfs", true, false, ""), vol("hfs", false, true, "")};
	for (size_t i = 0; i < QC_LEN(vs); i++) {
		recorder *rec = rec_new(fx->root, fx->fifo, NULL);
		rec_set_vol(rec, vs[i]);
		scan_options o = opts(rec, temp_dir(), fx->root, NULL);
		run_out r = run_scan(o, rec);
		CHECK(r.s != NULL && r.code <= 1, "%s: exit %d\n%s", vs[i].type, r.code, r.term);
		run_free(&r);
	}
	/* --ignore-noatime: it runs, and says access times may change. */
	recorder *rec = rec_new(fx->root, fx->fifo, NULL);
	rec_set_vol(rec, vol("apfs", false, false, "/x"));
	scan_options o = opts(rec, temp_dir(), fx->root, NULL);
	o.ignore_noatime = true;
	run_out r = run_scan(o, rec);
	CHECK(r.s != NULL && has_text(r.term, "may be updated by the reads"), "--ignore-noatime:\n%s", r.term);
	run_free(&r);
}

/* cross_mount_not_noatime: with --cross-mounts, a second file system under
 * the root that isn't noatime isn't entered, and is counted (5.3.3). */
TEST(cross_mount_not_noatime)
{
	fixture *fx = make_fixture(false, NULL);
	recorder *rec = rec_new(fx->root, fx->fifo, NULL);
	char *sub = P("%s/a", fx->root);
	rec_add_dev(rec, sub, 0x7777);
	rec_add_volume(rec, sub, vol("exfat", false, false, sub));
	for (int cross = 0; cross < 2; cross++) {
		scan_options o = opts(rec, temp_dir(), fx->root, NULL);
		o.cross_mounts = cross;
		run_out r = run_scan(o, rec);
		REQUIRE(r.s != NULL, "refused");
		int64_t n = atomic_load(&r.s->c.mounts_not_entered) + atomic_load(&r.s->c.mounts_no_atime);
		CHECK(n == 1, "cross %d: %lld mount points not entered, want 1", cross, (long long)n);
		strvec calls = rec_calls(rec);
		char *pre = P("opendir %s", sub);
		for (size_t i = 0; i < calls.n; i++)
			CHECK(!str_has_prefix(calls.v[i], pre), "cross %d: entered the mount: %s", cross, calls.v[i]);
		free(pre);
		strvec_free(&calls);
		if (cross)
			CHECK(atomic_load(&r.s->c.mounts_no_atime) == 1, "the mount wasn't counted as not noatime");
		run_free(&r);
	}
}

/* refusals (10.7), each with its own code and nothing created anywhere. */
TEST(refusals)
{
	fixture *fx = make_fixture(false, NULL);
	char *out = P("%s/out", fx->base);
	mkdir(out, 0755);
	recorder *rec = rec_new(fx->root, NULL);
#define BASE() opts(rec, out, fx->root, NULL)
	/* --duplog inside the tree; through a symlinked parent outside; spelled
	 * with other letter case (macOS, which ignores case): 11. */
	scan_options o = BASE();
	o.duplog = P("%s/a/dup.jsonl", fx->root);
	exit_refusal_free(refusal(fx, o, EXIT_INSIDE));
	char *alias = P("%s/alias", fx->base);
	char *a = P("%s/a", fx->root);
	REQUIRE(symlink(a, alias) == 0);
	o = BASE();
	o.duplog = P("%s/dup.jsonl", alias);
	exit_refusal_free(refusal(fx, o, EXIT_INSIDE));
#if defined(__APPLE__)
	o = BASE();
	char *upper = xstrdup(fx->root);
	memcpy(strstr(upper, "/tree") + 1, "TREE", 4);
	o.duplog = P("%s/dup.jsonl", upper);
	exit_refusal_free(refusal(fx, o, EXIT_INSIDE));
#endif
	/* An existing file; an existing symlink: 12. */
	o = BASE();
	o.duplog = P("%s/exists", out);
	write_bytes(o.duplog, NULL, 0);
	exit_refusal_free(refusal(fx, o, EXIT_EXISTS));
	o = BASE();
	o.duplog = P("%s/a-link", out);
	REQUIRE(symlink("/nonexistent-target", o.duplog) == 0);
	exit_refusal_free(refusal(fx, o, EXIT_EXISTS));
	/* A missing folder: 13. */
	o = BASE();
	o.duplog = P("%s/missing/dup.jsonl", out);
	exit_refusal_free(refusal(fx, o, EXIT_CREATE));
	/* --errors inside; the default error file with the current folder
	 * inside: 11. */
	o = BASE();
	o.errors = P("%s/errors.txt", fx->root);
	exit_refusal_free(refusal(fx, o, EXIT_INSIDE));
	o = BASE();
	o.errors = NULL;
	REQUIRE(chdir(a) == 0);
	exit_refusal_free(refusal(fx, o, EXIT_INSIDE));
	REQUIRE(chdir(fx->base) == 0);
	/* Two roots, one inside the other: 14. A root that's a file: 15. */
	o = BASE();
	char *roots2[] = {fx->root, a};
	o.roots = roots2;
	o.nroots = 2;
	exit_refusal_free(refusal(fx, o, EXIT_NESTED));
	o = BASE();
	char *small[] = {P("%s/small.cfg", fx->root)};
	o.roots = small;
	o.nroots = 1;
	exit_refusal_free(refusal(fx, o, EXIT_NOTDIR));
	o = BASE();
	char *nothing[] = {P("%s/nothing", fx->root)};
	o.roots = nothing;
	exit_refusal_free(refusal(fx, o, EXIT_NOTDIR));
	/* An SSD root with a 1 GiB budget: 17. */
	o = BASE();
	o.buffer = 1LL << 30;
	exit_refusal *r = refusal(fx, o, EXIT_HOLD);
	CHECK(has_text(r->lines.v[0], "give 1.25G or more"), "17's line: %s", r->lines.v[0]);
	exit_refusal_free(r);
	char *names = listing(out); /* exists and a-link, made by this test */
	CHECK_STR(names, "a-link\nexists");
	free(names);
#undef BASE
}

/* hold_and_open_cap: the hold's size, and the open-files cap (5.7.3,
 * 10.9). */
TEST(hold_and_open_cap)
{
	struct {
		int64_t budget, want;
	} holds[] = {{2LL << 30, 1LL << 30}, {8LL << 30, 2LL << 30}, {32LL << 30, 4LL << 30}, {1300LL << 20, 1LL << 30}};
	for (size_t i = 0; i < QC_LEN(holds); i++)
		CHECK(scan_hold_for(holds[i].budget) == holds[i].want, "budget %lld: hold %lld, want %lld",
		      (long long)holds[i].budget, (long long)scan_hold_for(holds[i].budget), (long long)holds[i].want);
	struct {
		int64_t hold, chunk;
		int want;
	} caps[] = {{1LL << 30, 256 << 10, 1024}, {1LL << 30, 1 << 20, 256}, {4LL << 30, 256 << 10, 1024}};
	for (size_t i = 0; i < QC_LEN(caps); i++) {
		int64_t n = QC_MIN((int64_t)1024, caps[i].hold / (SCAN_HEAD_DEPTH * caps[i].chunk));
		CHECK(n == caps[i].want, "hold %lld, chunk %lld: cap %lld, want %d", (long long)caps[i].hold,
		      (long long)caps[i].chunk, (long long)n, caps[i].want);
	}
}
