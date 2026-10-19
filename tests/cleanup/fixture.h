/* fixture.h: what the cleanup tests share (Go's fixture_test.go and the
 * platform_*_test.go constants): section 7's part of the spec's fixture
 * (10.17), its snapshot (10.3), the slow reference count, the report's
 * parser, and a run with the terminal in a buffer. The strings these return
 * are the caller's; tests let most of them go with the test's process. */
#ifndef QCLONE_TEST_CLEANUP_FIXTURE_H
#define QCLONE_TEST_CLEANUP_FIXTURE_H

#include "t.h"

#include "cleanup/cleanup.h"
#include "exit/exit.h"
#include "scan/scan.h"

#include <sys/stat.h>

/* P is xasprintf, for paths in tests. */
#define P(...) xasprintf(__VA_ARGS__)

/* The eight attributes of a v6.2 hash record, and the report's bucket for a
 * prefixed name that isn't one of them: slots 0..7 and 8 of a by-name
 * count. */
#define NREC 8
#define NSLOT 9
extern const char *const record_names[NREC];
#define OTHER_NAMES "other names"
/* name_slot is the slot of a short name ("v", "other names"), or -1. */
int name_slot(const char *short_name);

/* What the platform allows (platform_darwin_test.go, platform_linux_test.go):
 * on macOS a symlink can carry attributes of its own (XATTR_NOFOLLOW), a
 * file can carry a Finder tag, and an owner can set uchg; on Linux a user.
 * attribute can't be put on a symlink, there's no Finder, and setting the
 * immutable flag takes root. */
extern const bool link_records, finder_tags, immutable_ok;
extern const uint32_t uf_immutable;
extern const char *const platform_name;

/* write_record gives path the named record attributes (NULL-terminated; all
 * eight if none are named), as v6.2 wrote them; the values only look like a
 * record, since nothing reads them. It doesn't follow a symlink. */
void write_record(const char *path, ...) __attribute__((sentinel));
/* set_attr sets one attribute (not following a link); it skips the test
 * where the file system has none. */
void set_attr(const char *path, const char *name, const char *value);
/* write_file writes data to path, its parents made. */
void write_file(const char *path, const void *data, size_t n);

/* fixture is section 7's part of the spec's fixture (10.17), built in a
 * fresh folder under the test's temporary folder:
 *
 *	base/fx/                           the ROOT, with a record (the ROOT itself is included)
 *	  alpha.txt, bravo.bin             full records
 *	  empty-file                       nothing
 *	  folder-rec/                      a folder with a record
 *	    charlie.txt                    full record
 *	    deeper-folder/delta.txt        nothing
 *	    hardlink-two                   a hard link to hardlink-one
 *	  hardlink-one                     full record (shared with hardlink-two)
 *	  link-rec -> alpha.txt            (macOS) a record on the link itself
 *	  locked.txt                       (macOS, when asked) full record and uchg
 *	  outside-link -> ../outside/target-outside.txt (the target has a record)
 *	  partial.txt                      v and sha256, one other prefixed name,
 *	                                   and three names that only look like ours
 *	  tagged.txt                       (macOS) a red Finder tag; an unrelated user. attribute
 *	base/outside/target-outside.txt    full record, outside the ROOT */
typedef struct {
	char *base, *root, *outside, *target;
	char *locked; /* NULL when there's none */
} fixture;

/* names the report must never show (7.8: no path or name but the roots'). */
extern const char *const fixture_names[];
extern const size_t n_fixture_names;

fixture *build_fixture(bool with_locked);
/* lock sets uchg on path (macOS); the test runner clears it after. */
void lock(const char *path);

/* entry is what the snapshot (10.3) keeps of one entry, by lstat without
 * following links. Access time is recorded but never compared. */
typedef struct {
	char *name, *hex; /* an attribute's name and its value in hex */
} xpair;
typedef struct {
	char *rel; /* relative to the snapshot's top ("." for the top) */
	const char *typ;
	uint32_t mode, uid, gid;
	int64_t size;
	uint64_t ino, nlink;
	int64_t mtime, ctime, atime, birth;
	uint32_t flags;
	char *target;  /* a symlink's ("" otherwise) */
	strvec names;  /* a folder's, sorted */
	VEC(xpair) xattrs; /* every attribute, sorted by name */
	char sum[65];  /* a regular file's content hash (BLAKE3; Go's was SHA-256) */
} entry;
typedef VEC(entry) snapshot; /* sorted by rel */

/* take_snapshot records every entry under top (top included), without
 * following any link. */
snapshot take_snapshot(const char *top);
/* without_records is s with every user.qrux.revfs.* attribute taken off,
 * except on the entry keep names (NULL: none): what --apply should leave. */
snapshot without_records(const snapshot *s, const char *keep);
/* snapshot_find is the entry for rel, or NULL. */
const entry *snapshot_find(const snapshot *s, const char *rel);
/* entry_line is the entry's fields for comparing; ctime is left out when
 * ignore_ctime (removing an attribute changes it, 7.3). */
char *entry_line(const entry *e, bool ignore_ctime);
/* same_snapshot fails for every entry that's missing, new, or different in
 * any field but access time (and change time, when ignore_ctime). */
void same_snapshot(const char *what, const snapshot *want, const snapshot *got, bool ignore_ctime);

/* listing is every path under dir, recursively, without following links:
 * for "nothing was created". */
strvec listing(const char *dir);
void same_listing(const char *what, const strvec *before, const strvec *after);

/* counts are what a run should report, worked out here the slow, obvious
 * way: every entry under root in byte order, a hard-linked file once per
 * inode, its names listed without following a link. */
typedef struct {
	int entries, files, dirs, links; /* entries walked; entries with records, by kind */
	int attrs, with_records;
	int by_name[NSLOT];
	strvec order;     /* the entries in walk order, relative to root */
	VEC(int) records; /* each entry's prefixed names, as order */
} counts;
counts ref_counts(const char *root);
/* records_of is how many prefixed names the slow count found on rel. */
int records_of(const counts *c, const char *rel);

/* report is what a run printed on the terminal at the end (7.8). */
typedef struct {
	bool applied;
	char *root_line;
	int entries, files, dirs, links;
	int attrs, touched;
	int by_name[NSLOT];
	int failed_entries, failed_attrs;
	bool failed_line;
} report;

/* num is a count with its commas taken out. */
int num(const char *s);
/* removed_count is the removed line's attribute count, or -1 without one. */
int removed_count(const char *out);
report parse_report(const char *out);
/* check_report compares a report with the slow count. attrs is the
 * attributes the run took off (or found, counting), on touched entries. */
report check_report(const char *what, const char *out, const fixture *f, const counts *want, int attrs, int touched,
                    const int by_name[NSLOT]);

/* quote is ui_shell_quote for the plain paths these tests use. */
char *quote(const char *p);

/* options is a run over the fixture's ROOT with its error file at errs (""
 * or NULL: the default). */
cleanup_options options(const fixture *f, bool apply, const char *errs);
/* term_to_sbuf is a terminal that appends to the sbuf in ctx. */
void term_to_sbuf(void *ctx, const char *s, size_t n);
/* run prepares and does one run with the terminal output in *term (NULL:
 * not kept); it fails the test on a refusal. */
int run(cleanup_options opt, char **term);

/* prefixed is how many user.qrux.revfs.* names are on path, not following
 * a link. */
int prefixed(const char *path);
bool exists(const char *p);

/* fake_fs is the real file systems with statfs faked (10.6): mount flags
 * the test machine doesn't have. It also counts what the run calls, so a
 * test can see the seam was used and that no file was ever opened (7.5: no
 * file data is read). */
typedef struct {
	scan_fs fs; /* the seam, ctx this */
	scan_fs os;
	scan_volume vol;
	pthread_mutex_t mu;
	int statfs, dirs, file_opens;
} fake_fs;
void fake_fs_init(fake_fs *f, scan_volume vol);
scan_volume vol(const char *type, bool no_atime, bool read_only, const char *mount);

/* in_dir changes to dir and returns a descriptor for the old current folder
 * (Go's t.Chdir); back_dir returns there. */
int in_dir(const char *dir);
void back_dir(int fd);

static inline bool has_text(const char *s, const char *sub) { return s != NULL && strstr(s, sub) != NULL; }

#endif
