/* helpers.h: what the scan's tests share (Go's helpers_test.go): generated
 * bytes, the fixture of 10.2, its snapshot, the recording FS seam, a scan's
 * options and run, dup log lines, a fast simulated spinning disk. The
 * strings these return are the caller's; tests free what they keep in loops
 * and let the rest go with the test's process. */
#ifndef QCLONE_TEST_SCAN_HELPERS_H
#define QCLONE_TEST_SCAN_HELPERS_H

#include "t.h"

#include "json.h"
#include "scan/internal.h"

/* P is xasprintf, for paths in tests. */
#define P(...) xasprintf(__VA_ARGS__)

/* temp_dir is a fresh folder under the test's temporary folder (Go's
 * t.TempDir()). */
char *temp_dir(void);

/* gen is splitmix64 bytes from seed, as the chunker's vectors used. */
uint8_t *gen(uint64_t seed, size_t n);
/* write_gen writes gen(seed, n) to path (parents made). */
void write_gen(const char *path, uint64_t seed, size_t n);
void write_bytes(const char *path, const void *b, size_t n);
/* read_all is a whole file (NULL: unreadable); *n its length. */
uint8_t *read_all(const char *path, size_t *n);

/* clone_file makes dst a clone of src (APFS: cp -c; Linux: a reflink);
 * false where the file system can't. */
bool clone_file(const char *src, const char *dst);

/* write_record sets a v6.2 record's eight attributes on path. */
void write_record(const char *path);

/* The test's chunker key: every scan a test compares with its own cuts runs
 * under it (scan_hooks.key). */
extern const uint8_t test_key[QAC_KEY_BYTES];
qac_key *test_qac_key(void); /* the caller frees it (qac_key_free) */
/* hooks_key is hooks with test_key and nothing else. */
scan_hooks hooks_key(void);

/* fixture is 10.2's tree, in base/tree, with what the tests check
 * against. */
typedef struct {
	char *base, *root, *outside, *watched;
	char *fifo;
	bool cloned; /* the full and the edited clone were made */
	char *unreadable;
	strvec names; /* file names that must never reach stderr */
} fixture;

/* make_fixture builds the fixture in the test's temporary folder (a fresh
 * subfolder each call). With lock, every file and folder is then made
 * immutable (macOS: uchg; Linux: a-w), so any write the scanner tried would
 * also fail loudly; the test runner clears it. extra adds files before it's
 * locked. */
fixture *make_fixture(bool lock, void (*extra)(const char *root));
void lock_tree(const char *root);

/* snapshot records, for every entry under root, without following links,
 * everything 10.3 lists but access times: type, mode, owner, group, size,
 * inode, links, modification, change and birth times, flags, a link's
 * target, each folder's names, every attribute's name and value, each
 * file's extents and content hash; and on macOS the ACLs, as ls -lRea
 * lists them. */
char *snapshot(const char *root);
/* listing is a folder's names, sorted, one per line. */
char *listing(const char *dir);
/* diff_lines is the lines added (+) and removed (-) between a and b. */
char *diff_lines(const char *a, const char *b);

/* recorder is the FS seam with every call recorded (10.5), and the mount
 * flags and file system types of chosen folders faked (10.6). What it finds
 * wrong (an open it forbids, a write flag) it keeps, for rec_check. */
typedef struct recorder recorder;
/* rec_new records calls; no call may open inside, with a write flag, and
 * nothing may open the forbidden paths (NULL-terminated). */
recorder *rec_new(const char *inside, ...) __attribute__((sentinel));
const scan_fs *rec_fs(recorder *r);
/* rec_set_vol: every path not given its own volume has v (default: the
 * real one, but noatime). */
void rec_set_vol(recorder *r, scan_volume v);
void rec_add_volume(recorder *r, const char *path, scan_volume v);
/* rec_add_dev makes lstat of path report device dev. */
void rec_add_dev(recorder *r, const char *path, uint64_t dev);
int rec_opens(recorder *r, const char *path);
/* rec_calls is a copy of every call so far ("open <path>", ...). */
strvec rec_calls(recorder *r);
/* rec_check fails the test for each thing the recorder found wrong. */
void rec_check(recorder *r);

/* opts is a scan of the roots (NULL-terminated) through rec (NULL: the real
 * file systems), with its error file in out. */
scan_options opts(recorder *rec, const char *out, ...) __attribute__((sentinel));
scan_volume vol(const char *type, bool no_atime, bool read_only, const char *mount);

/* run_scan prepares and runs a scan, the terminal a buffer, under test_key
 * (unless the test's hooks name another). A refusal is in
 * ref (s NULL). The recorder's findings are checked. */
typedef struct {
	scan *s;
	int code;
	char *term;
	exit_refusal *ref;
	void *term_buf;
	scan_hooks *hooks; /* the run's hooks: the test's, with test_key */
} run_out;
run_out run_scan(scan_options o, recorder *rec);
/* run_scan_key is run_scan with the file key handed over before the run
 * (--record-hashes; NULL: none). */
run_out run_scan_key(scan_options o, recorder *rec, const uint8_t *file_key);
void run_free(run_out *r);

/* log_lines reads a dup log's records (every line must be JSON). */
typedef struct {
	jv **v;
	size_t n;
} jlines;
jlines log_lines(const char *path);
void jlines_free(jlines *l);
/* footer_of is the last line (the footer); header_of the first. */

/* fast_spinning is a simulated spinning disk, small and fast, for tests. */
sim_hdd_profile fast_spinning(void);

/* spin_tree is n files scattered over four folders (Go's spinTree). */
void spin_tree(const char *root, int n);

/* open_fds is how many descriptors the process has open (-1: can't tell). */
int open_fds(void);

/* has_text: s contains sub. */
static inline bool has_text(const char *s, const char *sub) { return s != NULL && strstr(s, sub) != NULL; }

#endif
