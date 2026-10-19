/* test_readonly.c: Go's readonly_test.go (10.1, 10.5): the fixture is
 * snapshotted, scanned, and snapshotted again, and must be identical in
 * every field but access time; the fixture's parent folder's listing is
 * unchanged; and the run made no file but the outputs it may. */
#include "helpers.h"

#include <dirent.h>

typedef void (*mod_fn)(scan_options *o, fixture *fx, void *ctx);

typedef struct {
	fixture *fx;
	recorder *rec;
	char *term;
	scan *s;
} ro_result;

static ro_result read_only_run(const char *name, void (*extra)(const char *), mod_fn mod, void *ctx, int want_code,
                               const char *const *allowed)
{
	fixture *fx = make_fixture(true, extra);
	char *out = P("%s/out", fx->base);
	mkdir(out, 0755);
	char *before = snapshot(fx->root);
	char *parent = listing(fx->base);
	char *target = P("%s/target.bin", fx->watched), *wdir = P("%s/dir", fx->watched);
	recorder *rec = rec_new(fx->root, fx->fifo, target, wdir, fx->outside, NULL);
	scan_options o = opts(rec, out, fx->root, NULL);
	o.duplog = P("%s/dup.jsonl", out);
	if (mod != NULL)
		mod(&o, fx, ctx);
	run_out r = run_scan(o, rec);
	REQUIRE(r.s != NULL, "%s: refused: %s", name, r.ref ? r.ref->lines.v[0] : "");
	CHECK(r.code == want_code, "%s: exit %d, want %d\n%s", name, r.code, want_code, r.term);
	char *after = snapshot(fx->root);
	if (strcmp(after, before) != 0) {
		char *d = diff_lines(before, after);
		CHECK(false, "%s: the tree changed:\n%s", name, d);
		free(d);
	}
	char *now = listing(fx->base);
	CHECK(strcmp(now, parent) == 0, "%s: the fixture's parent folder changed:\n%s\nnow\n%s", name, parent, now);
	DIR *d = opendir(out);
	REQUIRE(d != NULL);
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		bool ok = false;
		for (const char *const *a = allowed; *a; a++)
			ok = ok || strcmp(*a, de->d_name) == 0;
		CHECK(ok, "%s: the scan made %s", name, de->d_name);
	}
	closedir(d);
	free(before);
	free(after);
	free(parent);
	free(now);
	return (ro_result){fx, rec, r.term, r.s};
}

/* read_only_full: a full scan with --duplog and --errors outside, through a
 * recorder that fails on any write flag in the fixture, any open of the
 * FIFO, a symlink's target or the watched sibling folder. */
TEST(read_only_full)
{
	const char *allowed[] = {"dup.jsonl", "errors.txt", NULL};
	ro_result r = read_only_run("full", NULL, NULL, NULL, EXIT_ERRORS, allowed);
	CHECK(rec_opens(r.rec, r.fx->fifo) == 0, "the FIFO was opened");
	strvec calls = rec_calls(r.rec);
	for (size_t i = 0; i < calls.n; i++)
		CHECK(!(str_has_prefix(calls.v[i], "open ") && has_text(calls.v[i], r.fx->watched)),
		      "a symlink was followed: %s", calls.v[i]);
	strvec_free(&calls);
	char *errs_path = P("%s/out/errors.txt", r.fx->base);
	char *log = t_read_file(errs_path, NULL);
	REQUIRE(log != NULL, "no error file");
	int errs = 0;
	for (char *line = strtok(log, "\n"); line; line = strtok(NULL, "\n"))
		if (has_text(line, "secret.bin") && !has_text(line, "note:"))
			errs++;
	CHECK(errs == 1, "the unreadable file should be one error (%d)", errs);
	free(log);
	scan_free(r.s);
}

/* read_only_files_only: the unreadable file has a size no other file has,
 * so files-only never opens it: no error (5.12.2). */
static void files_only(scan_options *o, fixture *fx, void *ctx) { o->mode = SCAN_FILES_ONLY; }

TEST(read_only_files_only)
{
	const char *allowed[] = {"dup.jsonl", "errors.txt", NULL};
	ro_result r = read_only_run("files-only", NULL, files_only, NULL, EXIT_OK, allowed);
	scan_free(r.s);
}

static void study(scan_options *o, fixture *fx, void *ctx)
{
	o->mode = SCAN_STUDY;
	o->duplog = NULL;
	o->mask_stats = P("%s/out/mask.txt", fx->base);
}

TEST(read_only_study)
{
	const char *allowed[] = {"mask.txt", "errors.txt", NULL};
	ro_result r = read_only_run("study", NULL, study, NULL, EXIT_ERRORS, allowed);
	CHECK(has_text(r.term, "--- qclone mask study 2 ---"), "no study block on the terminal:\n%s", r.term);
	scan_free(r.s);
}

static void stop_it(scan *s, void *ctx) { scan_stop(s, "interrupt"); }

static scan_hooks interrupt_hooks;

static void interrupted(scan_options *o, fixture *fx, void *ctx)
{
	interrupt_hooks = (scan_hooks){.after_files = 8, .pause = stop_it};
	o->hooks = &interrupt_hooks;
}

/* read_only_interrupted: halfway (a hook stops the scan, as the first
 * Ctrl-C does): exit 130, a partial dup log, and the tree unchanged. */
TEST(read_only_interrupted)
{
	const char *allowed[] = {"dup.jsonl", "errors.txt", NULL};
	ro_result r = read_only_run("interrupted", NULL, interrupted, NULL, EXIT_STOPPED, allowed);
	char *dl = P("%s/out/dup.jsonl", r.fx->base);
	jlines ls = log_lines(dl);
	REQUIRE(ls.n > 0, "an empty dup log");
	jv *h = ls.v[0];
	CHECK(jis_false(h, "complete") && jstr(h, "stopped_by") && strcmp(jstr(h, "stopped_by"), "interrupt") == 0,
	      "the dup log's header isn't partial by interrupt");
	jlines_free(&ls);
	scan_free(r.s);
}

static void many(const char *root)
{
	for (int i = 0; i < 6000; i++) {
		char *p = P("%s/many/%d/f%04d", root, i / 500, i);
		char *v = P("%d", i);
		write_bytes(p, v, strlen(v));
		free(p);
		free(v);
	}
}

static sim_hdd *memory_hdd;
static sim_drive memory_drive;

static void memory(scan_options *o, fixture *fx, void *ctx)
{
	o->buffer = 1 << 20;
	memory_hdd = sim_hdd_new(fast_spinning());
	memory_drive = sim_hdd_drive(memory_hdd);
	o->sim = &memory_drive;
	o->nsim = 1;
}

/* read_only_memory: at a tiny budget (1 MiB), on the simulated spinning
 * disk, the scan stops (exit 3), with a partial dup log. The fixture gets a
 * few thousand more small files, so its file table alone is past 1 MiB. */
TEST(read_only_memory)
{
	const char *allowed[] = {"dup.jsonl", "errors.txt", NULL};
	ro_result r = read_only_run("memory", many, memory, NULL, EXIT_MEMORY, allowed);
	char *dl = P("%s/out/dup.jsonl", r.fx->base);
	jlines ls = log_lines(dl);
	REQUIRE(ls.n > 0, "an empty dup log");
	jv *h = ls.v[0];
	CHECK(jis_false(h, "complete") && jstr(h, "stopped_by") && strcmp(jstr(h, "stopped_by"), "memory") == 0,
	      "the dup log's header isn't partial by memory");
	jlines_free(&ls);
	scan_free(r.s);
	sim_hdd_free(memory_hdd);
}
