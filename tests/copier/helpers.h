/* helpers.h: what copier's tests share (Go's engine_test.go helpers:
 * makeTree, opts, run, sameTree, noPartials, and the rest). */
#ifndef QCLONE_TESTS_COPIER_HELPERS_H
#define QCLONE_TESTS_COPIER_HELPERS_H

#include "t.h"

#include "copier/internal.h"
#include "errlog/errlog.h"
#include "plan/plan.h"
#include "sim/sim.h"
#include "status/status.h"
#include "tag/tag.h"
#include "tuner/tuner.h"
#include "xattr/xattr.h"

#include <sys/stat.h>

/* The files a test makes: path under the root, size, mode (0: 0644). */
typedef struct {
	const char *path;
	int64_t size;
	mode_t mode;
} spec;

/* sub is a fresh folder under the test's temporary folder (Go's
 * t.TempDir(), called more than once in a test). The caller frees it. */
char *sub(const char *name);
/* jn joins a and b (path_join). The caller frees it. */
char *jn(const char *a, const char *b);
/* slash is p + "/" (a contents source). The caller frees it. */
char *slash(const char *p);

/* make_tree writes files of pseudo-random bytes with old mtimes
 * (2014-03-01 12:00:00.123456789 UTC). */
void make_tree(const char *root, const spec *files, size_t n);
#define MAKE_TREE(root, ...)                                                   \
	do {                                                                       \
		spec specs_[] = {__VA_ARGS__};                                         \
		make_tree(root, specs_, QC_LEN(specs_));                               \
	} while (0)
/* The mtime make_tree gives, in ns. */
#define TREE_MTIME (1393675200LL * NS_S + 123456789)

/* opts is the options most tests run with; its error file is err_path. */
copier_options opts(const char *err_path);
/* lanes: fixed numbers of flying (w) and slow-lane (r) reads, in a queue of
 * q. in_order: rclone's way, readers files at a time, one read each. */
copier_options lanes(const char *err_path, int w, int r, int q, plan_order order);
copier_options in_order(const char *err_path, int readers, plan_order order);

/* resolve is plan_resolve, failing the test on a refusal. args end with
 * NULL. */
plan *resolve_v(const char *const *args);
#define RESOLVE(...) resolve_v((const char *const[]){__VA_ARGS__, NULL})

/* run_engine runs e to its end (stop may be NULL), failing the test if
 * copier_run fails, then closes the error file. */
void run_engine(copier *e, copier_options *o, stoptok *stop);
/* run copies with o, and fills *s (zeroed by the caller) with the final
 * snapshot. The plan is let go of with the engine (engine_free). */
copier *run(const char *const *args, copier_options o, status_snapshot *s);
#define RUN(o, s, ...) run((const char *const[]){__VA_ARGS__, NULL}, o, s)
/* run_with copies with a read fault (NULL: none). */
typedef int (*fault_fn)(void *ctx, const char *show, int64_t off, int64_t n, qerr *err);
copier *run_with(const char *const *args, copier_options o, fault_fn fault, void *ctx);
#define RUN_WITH(o, fault, ctx, ...) run_with((const char *const[]){__VA_ARGS__, NULL}, o, fault, ctx)
/* run_polled copies with a fault, and calls poll with a snapshot every 5 ms. */
typedef void (*poll_fn)(void *ctx, int64_t at, const status_snapshot *s);
copier *run_polled(const char *const *args, copier_options o, fault_fn fault, void *fctx, poll_fn poll, void *pctx);
/* new_engine makes an engine for args, keeping its plan with it. */
copier *new_engine(const char *const *args, copier_options o);
#define NEW_ENGINE(o, ...) new_engine((const char *const[]){__VA_ARGS__, NULL}, o)
/* engine_free frees an engine made by the helpers, and its plan. */
void engine_free(copier *e);
/* snap is a fresh snapshot of e; snap_free lets it go. */
status_snapshot snap(copier *e);

/* same_tree checks dst holds exactly what src does (modes, bytes, times,
 * links), failing the test for each difference; returns the regular files
 * seen. */
int same_tree(const char *src, const char *dst);
/* no_partials fails the test for any .qclone- file under dst; partials
 * counts them. */
void no_partials(const char *dst);
int partials(const char *dst);
/* same_file: a and b hold the same bytes. */
bool same_file(const char *a, const char *b);
/* check_run checks the copy finished every file without errors, and that
 * nothing is still counted stuck, then same_tree. */
void check_run(copier *e, int64_t files, const char *src, const char *dst);
/* read_all reads a file ("" when it can't). The caller frees it. */
char *read_all(const char *path, size_t *n);
/* exists: path can be lstat'ed. */
bool exists(const char *path);
/* mtime_of is path's modification time, ns. */
int64_t mtime_of(const char *path);
/* set_mtime gives path the mtime t (ns), atime too. */
void set_mtime(const char *path, int64_t t);

/* bad_drive fails any read that touches a bad span, as a dying drive does
 * for a sector it can't correct (ctx is a cp_ranges *). */
int bad_drive(void *ctx, const char *show, int64_t off, int64_t n, qerr *err);

/* drive stands in for the source in a read fault: slow reads take slow_for
 * and the rest fast_for, and it counts reads in flight, in all and of each
 * file. */
typedef struct {
	bool (*slow)(void *ctx, const char *show, int64_t off);
	void *slow_ctx;
	int64_t slow_for, fast_for;

	pthread_mutex_t mu;
	int all, all_max;
	cp_strmap per, per_max; /* show -> (intptr_t) count */
	int slow_done;
	int fast_done;
	int fast_at_slow_key;   /* Go's fastAtSlow map, with its one key */
	int fast_at_slow;       /* fast reads done when slow_done reached the key; -1 until then */
	int64_t last_fast;      /* mono_ns */
	int64_t first_fast;     /* mono_ns; 0 until the first */
	int slow_before_fast_done; /* the most reads of slow files at once while fast reads were still to come */
	int fast_left;
} drive;
drive *new_drive(bool (*slow)(void *, const char *, int64_t), void *slow_ctx, int64_t slow_for, int64_t fast_for,
                 int fast_total);
int drive_read(void *ctx, const char *show, int64_t off, int64_t n, qerr *err);
int drive_per_max(drive *d, const char *show);

/* slots_drive is a drive that works on slots reads at once, each taking
 * hold; the rest wait their turn, first come first served, and a finished
 * read hands its slot straight to the oldest waiter (Go's buffered channel
 * used as a semaphore). Its read is slots_read. */
typedef struct slot_waiter {
	pthread_cond_t c;
	bool go;
	struct slot_waiter *next;
} slot_waiter;
typedef struct {
	pthread_mutex_t mu;
	int in, slots;
	slot_waiter *head, *tail;
	int64_t hold;
} slots_drive;
void slots_init(slots_drive *s, int slots, int64_t hold);
void slots_take(slots_drive *s);
void slots_give(slots_drive *s);
int slots_read(void *ctx, const char *show, int64_t off, int64_t n, qerr *err);

/* write_log records the ordered writer's writes (its on_write hook). */
typedef struct {
	pthread_mutex_t mu;
	strvec files;   /* in the order first written */
	cp_strmap last; /* show -> (intptr_t) end of its last write, plus 1 */
	strvec back;    /* a file written at an offset before one it was already written at */
	int walking;    /* writes while the walk was still going */
} write_log;
void write_log_init(write_log *l);
void write_log_hook(void *ctx, const char *show, int64_t off, int64_t n, bool walking);
/* joined is l's files joined by spaces. The caller frees it. */
char *joined(const strvec *v, const char *sep);

/* v6.2 records, for checking none is written or copied. */
void write_record(const char *path);
void no_record(const char *path);
/* yellow: path wears the yellow tag. */
bool yellow(const char *path);

#endif
