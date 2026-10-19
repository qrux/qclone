/* test_terminal.c: Go's terminal_test.go (10.13, 10.8): what reaches the
 * terminal, the records lines, and no helper started. */
#include "helpers.h"

#include "ui/ui.h"

#include <sys/stat.h>
#include <unistd.h>

/* strip_csi drops the display's own escape sequences (ESC [ digits ;
 * letter). */
static char *strip_csi(const char *s)
{
	sbuf b = {0};
	sb_add(&b, "");
	for (const char *p = s; *p;) {
		if (p[0] == 0x1b && p[1] == '[') {
			const char *q = p + 2;
			while ((*q >= '0' && *q <= '9') || *q == ';')
				q++;
			if ((*q >= 'A' && *q <= 'Z') || (*q >= 'a' && *q <= 'z')) {
				p = q + 1;
				continue;
			}
		}
		sb_addc(&b, *p++);
	}
	return sb_take(&b);
}

/* terminal_quoting_and_records: a root whose path holds an escape character
 * and a ' is shown quoted by 5.17.8, and nothing but the display's own
 * sequences reaches the terminal; the records lines name the real folders,
 * one command for one root and for three, and leave out a root on a
 * read-only volume, with its line. */
TEST(terminal_quoting_and_records)
{
	char *base = temp_dir();
	char *odd = P("%s/it's \x1b[31mred", base);
	char *plain1 = P("%s/plain one", base), *plain2 = P("%s/plain two", base);
	char *roots[] = {odd, plain1, plain2};
	for (int i = 0; i < 3; i++) {
		char *f = P("%s/f.bin", roots[i]);
		write_gen(f, 500 + (uint64_t)i, 1000);
		write_record(f);
		free(f);
	}
	/* One root. */
	recorder *rec = rec_new(base, NULL);
	run_out r = run_scan(opts(rec, temp_dir(), odd, NULL), rec);
	REQUIRE(r.s != NULL, "refused");
	char *stripped = strip_csi(r.term);
	CHECK(strchr(stripped, 0x1b) == NULL, "an escape character reached the terminal outside the display's sequences");
	free(stripped);
	char *q = ui_shell_quote(odd);
	char *want = P("root 1 %s", q);
	CHECK(str_has_prefix(q, "$'") && has_text(r.term, want), "the root isn't shown as %s:\n%s", q, r.term);
	free(want);
	want = P("to remove them:  qclone --remove-revfs-xattrs --apply %s\n", q);
	CHECK(has_text(r.term, "records: 1 file carry user.qrux.revfs.* attributes") && has_text(r.term, want),
	      "the records lines for one root:\n%s", r.term);
	free(want);
	run_free(&r);
	/* Three roots: one command, the roots with records in argument
	 * order. */
	rec = rec_new(base, NULL);
	r = run_scan(opts(rec, temp_dir(), plain1, odd, plain2, NULL), rec);
	REQUIRE(r.s != NULL, "refused");
	char *q1 = ui_shell_quote(plain1), *q2 = ui_shell_quote(plain2);
	want = P("to remove them:  qclone --remove-revfs-xattrs --apply %s %s %s\n", q1, q, q2);
	CHECK(has_text(r.term, want) && has_text(r.term, "records: root 1: 1 file; root 2: 1 file; root 3: 1 file"),
	      "the records lines for three roots:\n%s", r.term);
	free(want);
	run_free(&r);
	/* Root 2 on a read-only volume: left out of the command, with its
	 * line. */
	rec = rec_new(base, NULL);
	rec_add_volume(rec, odd, vol("apfs", false, true, "/Volumes/RO"));
	r = run_scan(opts(rec, temp_dir(), plain1, odd, plain2, NULL), rec);
	REQUIRE(r.s != NULL, "refused");
	want = P("to remove them:  qclone --remove-revfs-xattrs --apply %s %s\n", q1, q2);
	CHECK(has_text(r.term, want) &&
	          has_text(r.term, "root 2's volume is mounted read-only; remount it read-write to remove them"),
	      "a read-only root's records:\n%s", r.term);
	free(want);
	run_free(&r);
	/* None: "records: none". */
	char *clean = P("%s/clean", base);
	char *g = P("%s/g.bin", clean);
	write_gen(g, 510, 100);
	rec = rec_new(base, NULL);
	r = run_scan(opts(rec, temp_dir(), clean, NULL), rec);
	CHECK(has_text(r.term, "records: none") && !has_text(r.term, "to remove them"), "no records:\n%s", r.term);
	run_free(&r);
	free(q);
	free(q1);
	free(q2);
}

/* no_helpers (10.8): with a fake qclone-sign and a fake smartctl first on
 * PATH, a scan and a study complete and neither is started. */
TEST(no_helpers)
{
	char *base = temp_dir();
	char *bin = P("%s/bin", base);
	char *marker = P("%s/started", base);
	const char *names[] = {"qclone-sign", "smartctl"};
	for (size_t i = 0; i < QC_LEN(names); i++) {
		char *p = P("%s/%s", bin, names[i]);
		char *script = P("#!/bin/sh\ntouch '%s'\n", marker);
		write_bytes(p, script, strlen(script));
		chmod(p, 0755);
		free(p);
		free(script);
	}
	char *path = P("%s:%s", bin, getenv("PATH") ? getenv("PATH") : "");
	setenv("PATH", path, 1);
	char *root = P("%s/tree", base);
	spin_tree(root, 6);
	scan_mode modes[] = {SCAN_FULL, SCAN_STUDY, SCAN_FILES_ONLY};
	const char *media[] = {"ssd", "hdd"};
	for (size_t m = 0; m < QC_LEN(modes); m++)
		for (size_t k = 0; k < QC_LEN(media); k++) {
			recorder *rec = rec_new(root, NULL);
			scan_options o = opts(rec, temp_dir(), root, NULL);
			o.mode = modes[m];
			o.medium_src = media[k];
			run_out r = run_scan(o, rec);
			REQUIRE(r.s != NULL && r.code == 0, "mode %d %s: exit %d\n%s", modes[m], media[k], r.code, r.term);
			run_free(&r);
		}
	CHECK(access(marker, F_OK) != 0, "a helper was started");
}
