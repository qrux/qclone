/* qclone copies directories like rclone copy, but sorts the source's data into
 * fresh and slow as it reads, keeps fresh reads flowing while slow data grinds
 * in a lane of its own, measures the drive instead of assuming it, shows a rate
 * that never reads zero while data is moving, and keeps errors out of the
 * terminal. It also scans trees for duplication (--scan), read-only, and
 * removes v6.2's old hash records (--remove-revfs-xattrs).
 *
 * qclone never writes to standard output, except --help and --version: what
 * it shows goes to the terminal's /dev/tty, and with no terminal it shows
 * nothing (spec qclone-v7.3 8.5, as amended by Q). */
#include "cmd/qclone/qclone.h"

#include "copier/copier.h"
#include "errlog/errlog.h"
#include "plan/plan.h"
#include "sim/sim.h"
#include "ssdread/ssdread.h"
#include "tty/tty.h"
#include "ui/ui.h"

#include <ctype.h>
#include <sys/stat.h>
#include <unistd.h>

/* The version is set at build time: -DQCLONE_VERSION='"0.1.0"' (the
 * Makefile does, from the latest tag, or the commit when there is none). */
#ifndef QCLONE_VERSION
#define QCLONE_VERSION "dev"
#endif

/* versionString is "qclone 0.1.0". */
const char *version_string(void) { return "qclone " QCLONE_VERSION; }

/* parse_size64 reads 64K, 4M, 16G, 2T (units of 1,024; a trailing B or iB is
 * allowed). 0, or -1: "bad size". */
static int parse_size64(const char *s, int64_t *out)
{
	/* strings.ToUpper(strings.TrimSpace(s)) */
	while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\v' || *s == '\f')
		s++;
	char *t = xstrdup(s);
	size_t n = strlen(t);
	while (n > 0 && (t[n - 1] == ' ' || t[n - 1] == '\t' || t[n - 1] == '\n' || t[n - 1] == '\r' ||
	                 t[n - 1] == '\v' || t[n - 1] == '\f'))
		t[--n] = 0;
	for (size_t i = 0; i < n; i++)
		t[i] = (char)toupper((unsigned char)t[i]);
	if (str_has_suffix(t, "IB"))
		t[n -= 2] = 0;
	if (str_has_suffix(t, "B"))
		t[--n] = 0;
	int64_t mult = 1;
	static const struct {
		char suffix;
		int64_t mult;
	} units[] = {{'K', 1LL << 10}, {'M', 1LL << 20}, {'G', 1LL << 30}, {'T', 1LL << 40}};
	for (size_t i = 0; i < QC_LEN(units); i++) {
		if (n > 0 && t[n - 1] == units[i].suffix) {
			mult = units[i].mult;
			t[--n] = 0;
			break;
		}
	}
	/* strconv.ParseInt(t, 10, 64): an optional sign, then decimal digits */
	const char *p = t;
	bool neg = false, ok = *p != 0;
	if (*p == '+' || *p == '-') {
		neg = *p == '-';
		p++;
		ok = *p != 0;
	}
	int64_t v = 0;
	for (; ok && *p; p++) {
		if (*p < '0' || *p > '9' || v > (INT64_MAX - (*p - '0')) / 10) {
			ok = false;
			break;
		}
		v = v * 10 + (*p - '0');
	}
	free(t);
	if (neg)
		v = -v;
	if (!ok || v <= 0 || v > (1LL << 62) / mult)
		return -1;
	*out = v * mult;
	return 0;
}

static int parse_size(const char *s, int *out)
{
	int64_t n;
	if (parse_size64(s, &n) != 0 || n > 1LL << 31)
		return -1;
	*out = (int)n;
	return 0;
}

/* The flag table: every flag, its kind and where it goes, by the F_ index
 * (qclone.h). */
static void define(flags *f, goflag defs[F_COUNT])
{
#define DEF(i, n, k, field) defs[i] = (goflag){n, k, &f->field}
	DEF(F_READERS, "readers", GOFLAG_INT, readers);
	DEF(F_J, "j", GOFLAG_INT, readers);
	DEF(F_MAX_READERS, "max-readers", GOFLAG_INT, max_readers);
	DEF(F_SLOW_LANE, "slow-lane", GOFLAG_INT, slow_lane);
	DEF(F_QUEUE, "queue", GOFLAG_INT, queue);
	DEF(F_NO_LANES, "no-lanes", GOFLAG_BOOL, no_lanes);
	DEF(F_ORDER, "order", GOFLAG_STRING, order);
	DEF(F_CHUNK, "chunk", GOFLAG_STRING, chunk);
	DEF(F_FIXED, "fixed", GOFLAG_BOOL, fixed);
	DEF(F_ERRORS, "errors", GOFLAG_STRING, errors);
	DEF(F_CACHED, "cached", GOFLAG_BOOL, cached);
	DEF(F_RESCUE, "rescue", GOFLAG_BOOL, rescue);
	DEF(F_PLAIN, "plain", GOFLAG_BOOL, plain);
	DEF(F_NO_COLOR, "no-color", GOFLAG_BOOL, no_color);
	DEF(F_SIMULATE, "simulate", GOFLAG_STRING, simulate);
	DEF(F_VERIFY, "verify", GOFLAG_BOOL, verify);
	DEF(F_SURVEY, "survey", GOFLAG_BOOL, survey);
	DEF(F_LAYOUT, "layout", GOFLAG_STRING, layout);
	DEF(F_BUFFER, "buffer", GOFLAG_STRING, buffer);
	DEF(F_SCRATCH, "scratch", GOFLAG_STRING, scratch);
	DEF(F_MEDIUM_SRC, "medium-src", GOFLAG_STRING, medium_src);
	DEF(F_MEDIUM_DST, "medium-dst", GOFLAG_STRING, medium_dst);
	DEF(F_NO_ERC, "no-erc", GOFLAG_BOOL, no_erc);
	DEF(F_SCAN, "scan", GOFLAG_BOOL, scan);
	DEF(F_DUPLOG, "duplog", GOFLAG_STRING, duplog);
	DEF(F_FILES_ONLY, "files-only", GOFLAG_BOOL, files_only);
	DEF(F_CROSS_MOUNTS, "cross-mounts", GOFLAG_BOOL, cross_mounts);
	DEF(F_IGNORE_NOATIME, "ignore-noatime", GOFLAG_BOOL, ignore_noatime);
	DEF(F_WORKERS, "workers", GOFLAG_INT, workers);
	DEF(F_MASK_STUDY, "mask-study", GOFLAG_BOOL, mask_study);
	DEF(F_MASK_STATS, "create-mask-stats", GOFLAG_STRING, mask_stats);
	/* v8: the old name, kept as an alias; --help doesn't list it */
	DEF(F_MASK_STATS_OLD, "create-fastcdc-mask-stats", GOFLAG_STRING, mask_stats);
	DEF(F_REMOVE, "remove-revfs-xattrs", GOFLAG_BOOL, remove);
	DEF(F_APPLY, "apply", GOFLAG_BOOL, apply);
	DEF(F_RECORD, "record-hashes", GOFLAG_BOOL, record);
	DEF(F_MAKE_KEY, "make-key", GOFLAG_BOOL, make_key);
	DEF(F_SHOW_KEY, "show-key", GOFLAG_BOOL, show_key);
	DEF(F_RECOVER_KEY, "recover-key", GOFLAG_BOOL, recover_key);
	DEF(F_VERSION, "version", GOFLAG_BOOL, version);
	DEF(F_HELP, "help", GOFLAG_BOOL, help);
	DEF(F_H, "h", GOFLAG_BOOL, help);
#undef DEF
}

/* The modes, and the flags each takes beyond --help and --version. A flag
 * given in a mode that doesn't take it is refused (exit 16), so nothing on
 * the command line suggests a scan writes (spec qclone-v7.3 5.1.5, 5.21.3,
 * 7.6). v8: --workers goes with the scan and the study, and the study's
 * output is --create-mask-stats (its old name still taken). */
#define READ_FLAGS                                                                                               \
	F_ERRORS, F_CACHED, F_MEDIUM_SRC, F_READERS, F_J, F_MAX_READERS, F_SLOW_LANE, F_QUEUE, F_NO_LANES, F_FIXED,  \
	    F_CHUNK, F_BUFFER, F_PLAIN, F_NO_COLOR, F_CROSS_MOUNTS, F_IGNORE_NOATIME, F_WORKERS
static const int copy_flags[] = {F_READERS, F_J, F_MAX_READERS, F_SLOW_LANE, F_QUEUE, F_NO_LANES, F_ORDER,
                                 F_CHUNK, F_FIXED, F_ERRORS, F_CACHED, F_RESCUE, F_PLAIN, F_NO_COLOR, F_SIMULATE,
                                 F_VERIFY, F_LAYOUT, F_BUFFER, F_SCRATCH, F_MEDIUM_SRC, F_MEDIUM_DST, F_NO_ERC, -1};
static const int survey_flags[] = {F_SURVEY, F_LAYOUT, F_PLAIN, F_NO_COLOR, -1};
static const int scan_flags[] = {F_SCAN, F_DUPLOG, F_FILES_ONLY, READ_FLAGS, -1};
static const int study_flags[] = {F_MASK_STUDY, F_MASK_STATS, F_MASK_STATS_OLD, READ_FLAGS, -1};
static const int remove_flags[] = {F_REMOVE, F_APPLY, F_CROSS_MOUNTS, F_ERRORS, F_PLAIN, F_NO_COLOR, -1};
/* qclone 9.1 W2: reads as the scan does; no noatime rule (Q's call 8), so no --ignore-noatime */
static const int record_flags[] = {F_RECORD,  F_ERRORS, F_CACHED,    F_MEDIUM_SRC, F_READERS,       F_J,
                                   F_MAX_READERS, F_SLOW_LANE, F_QUEUE, F_NO_LANES, F_FIXED,     F_CHUNK,
                                   F_BUFFER, F_PLAIN, F_NO_COLOR, F_CROSS_MOUNTS, F_WORKERS, -1};
/* qclone 9.1 W1: the key's commands take nothing else */
static const int make_key_flags[] = {F_MAKE_KEY, -1};
static const int show_key_flags[] = {F_SHOW_KEY, -1};
static const int recover_key_flags[] = {F_RECOVER_KEY, -1};

static const struct {
	const char *mode;
	const int *flags;
} mode_flags[] = {
    {"copy", copy_flags},
    {"survey", survey_flags},
    {"scan", scan_flags},
    {"mask-study", study_flags},
    {"remove-revfs-xattrs", remove_flags},
    {"record-hashes", record_flags},
    {"make-key", make_key_flags},
    {"show-key", show_key_flags},
    {"recover-key", recover_key_flags},
};

/* owner is the mode a flag belongs to, for the refusal's wording, when it
 * belongs to only one. */
static const char *owner(const char *n)
{
	static const struct {
		const char *flag, *mode;
	} owners[] = {
	    {"duplog", "--scan"},
	    {"files-only", "--scan"},
	    {"create-mask-stats", "--mask-study"},
	    {"apply", "--remove-revfs-xattrs"},
	    {"cross-mounts", "--scan, --mask-study, --record-hashes or --remove-revfs-xattrs"},
	    {"ignore-noatime", "--scan or --mask-study"},
	    {"workers", "--scan, --mask-study or --record-hashes"},
	};
	for (size_t i = 0; i < QC_LEN(owners); i++)
		if (strcmp(owners[i].flag, n) == 0)
			return owners[i].mode;
	return NULL;
}

/* flag_error is the flag package's complaint, without a flag's value, which
 * could be a path: "invalid value "x" for flag -readers: ..." becomes
 * "--readers: bad value". */
static char *flag_error(const char *msg)
{
	if (str_has_prefix(msg, "invalid value ") || str_has_prefix(msg, "invalid boolean value ")) {
		const char *i = strstr(msg, " for flag -");
		if (i != NULL) {
			const char *name = i + strlen(" for flag -");
			size_t len = strcspn(name, ":");
			while (len > 0 && *name == '-') {
				name++;
				len--;
			}
			return xasprintf("--%.*s: bad value", (int)len, name);
		}
		return xstrdup("a flag has a bad value");
	}
	return xstrdup(msg); /* "flag provided but not defined: -x", "flag needs an argument: -x": names only the flag */
}

/* parse reads args. Flags may come anywhere, as with rclone; "--" ends them.
 * The positional arguments go in *pos (borrowed from args). NULL, or a
 * refusal. */
typedef VEC(char *) argvec; /* borrowed strings */

static exit_refusal *parse(char *const *args, size_t n, flags *f, argvec *pos)
{
	memset(f, 0, sizeof *f);
	f->readers = 4;
	f->max_readers = 256;
	f->slow_lane = 4;
	f->order = "hash";
	f->chunk = f->errors = f->simulate = f->layout = f->buffer = f->scratch = "";
	f->medium_src = f->medium_dst = f->duplog = f->mask_stats = "";
	goflag defs[F_COUNT];
	define(f, defs);
	size_t i = 0;
	while (i < n) {
		char *msg = NULL;
		long next = goflag_parse(defs, F_COUNT, f->set, args + i, n - i, &msg);
		if (next < 0) {
			char *why = flag_error(msg);
			exit_refusal *r = exit_new(EXIT_USAGE, "%s", why);
			free(why);
			free(msg);
			return r;
		}
		i += (size_t)next;
		if (i >= n)
			break;
		if (strcmp(args[i], "--") == 0) {
			for (i++; i < n; i++)
				vec_push(pos, args[i]);
			break;
		}
		vec_push(pos, args[i]);
		i++;
	}
	return NULL;
}

/* flag_name is a flag's name, by index. */
static const char *flag_name(int i)
{
	static flags dummy;
	static goflag defs[F_COUNT];
	if (defs[0].name == NULL)
		define(&dummy, defs);
	return defs[i].name;
}

static int by_name(const void *a, const void *b)
{
	return strcmp(flag_name(*(const int *)a), flag_name(*(const int *)b));
}

/* flags_mode is which mode the flags choose, or a refusal (exit 16) when
 * they name two, or a flag the mode doesn't take. */
static exit_refusal *flags_mode(const flags *f, const char **out)
{
	static const struct {
		const char *name;
		int flag;
	} all[] = {{"survey", F_SURVEY},           {"scan", F_SCAN},         {"mask-study", F_MASK_STUDY},
	           {"remove-revfs-xattrs", F_REMOVE}, {"record-hashes", F_RECORD}, {"make-key", F_MAKE_KEY}, {"show-key", F_SHOW_KEY},
	           {"recover-key", F_RECOVER_KEY}};
	const char *modes[QC_LEN(all)];
	size_t nm = 0;
	for (size_t i = 0; i < QC_LEN(all); i++)
		if (f->set[all[i].flag])
			modes[nm++] = all[i].name;
	if (nm > 1)
		return exit_new(EXIT_FLAGS, "--%s can't be combined with --%s", modes[1], modes[0]);
	const char *mode = nm == 1 ? modes[0] : "copy";
	const int *ok = NULL;
	for (size_t i = 0; i < QC_LEN(mode_flags); i++)
		if (strcmp(mode_flags[i].mode, mode) == 0)
			ok = mode_flags[i].flags;
	int bad[F_COUNT];
	size_t nb = 0;
	for (int i = 0; i < F_COUNT; i++) {
		if (!f->set[i] || i == F_HELP || i == F_H || i == F_VERSION)
			continue;
		bool takes = false;
		for (const int *k = ok; *k >= 0; k++)
			takes = takes || *k == i;
		if (!takes)
			bad[nb++] = i;
	}
	if (nb > 0) {
		qsort(bad, nb, sizeof bad[0], by_name);
		int b = bad[0];
		if (b == F_J)
			b = F_READERS;
		if (b == F_MASK_STATS_OLD)
			b = F_MASK_STATS;
		const char *n = flag_name(b);
		if (strcmp(mode, "copy") == 0 && owner(n) != NULL)
			return exit_new(EXIT_FLAGS, "--%s goes only with %s", n, owner(n));
		return exit_new(EXIT_FLAGS, "--%s can't be combined with --%s", n, mode);
	}
	*out = mode;
	return NULL;
}

/* flags_values checks the flags' values (exit 2 when one is bad). The line
 * names the flag, never its value. */
static exit_refusal *flags_values(const flags *f, reading *r)
{
#define BAD(...) return exit_new(EXIT_USAGE, __VA_ARGS__)
	if (f->max_readers < 1 || f->max_readers > 256)
		BAD("--max-readers must be 1 to 256");
	int64_t readers = f->readers;
	if (!f->set[F_READERS] && !f->set[F_J] && readers > f->max_readers)
		readers = f->max_readers; /* only the default was over the cap */
	if (f->slow_lane < 0 || f->slow_lane > 256)
		BAD("--slow-lane must be 0 to 256");
	if (f->set[F_QUEUE] && (f->queue < 1 || f->queue > 256))
		BAD("--queue must be 1 to 256");
	plan_order order;
	if (plan_parse_order(f->order, &order, NULL) != 0)
		BAD("--order must be hash, dfs or dirent");
	if (readers < 1 || readers > f->max_readers)
		BAD("--readers must be 1 to --max-readers (%lld)", (long long)f->max_readers);
	/* v8: the chunking threads on an SSD (Behavior 4.1) */
	if (f->set[F_WORKERS] && (f->workers < 1 || f->workers > 256))
		BAD("--workers must be 1 to 256");
	memset(r, 0, sizeof *r);
	r->readers = (int)readers;
	r->slow_lane = (int)f->slow_lane;
	r->queue = (int)f->queue;
	r->slow_fixed = f->set[F_SLOW_LANE];
	r->tuner = tuner_default_config();
	r->tuner.max_readers = (int)f->max_readers;
	r->workers = (int)f->workers;
	if (f->chunk[0] != 0) {
		int n;
		if (parse_size(f->chunk, &n) != 0 || n < 4 << 10 || n > 64 << 20)
			BAD("--chunk must be 4K to 64M");
		r->chunk = n;
	}
	const struct {
		const char *flag, *v;
	} media[] = {{"--medium-src", f->medium_src}, {"--medium-dst", f->medium_dst}};
	for (size_t i = 0; i < QC_LEN(media); i++)
		if (media[i].v[0] != 0 && strcmp(media[i].v, "ssd") != 0 && strcmp(media[i].v, "hdd") != 0)
			BAD("%s must be ssd or hdd", media[i].flag);
	if (f->buffer[0] != 0) {
		int64_t n;
		if (parse_size64(f->buffer, &n) != 0 || n < 1 << 20)
			BAD("--buffer must be at least 1M, as 512M or 16G");
		r->buffer = n;
	}
	if (f->scratch[0] != 0) {
		struct stat st;
		if (stat(f->scratch, &st) != 0 || !S_ISDIR(st.st_mode))
			BAD("--scratch must be a folder");
	}
	if (f->layout[0] != 0) {
		plan_layout l;
		if (plan_parse_layout(f->layout, &l, NULL) != 0)
			BAD("--layout must be finder or unix");
	}
	static const char *const sims[] = {"", "degraded", "failing", "bridged", "spinning", "weak"};
	bool known = false;
	for (size_t i = 0; i < QC_LEN(sims); i++)
		known = known || strcmp(f->simulate, sims[i]) == 0;
	if (!known)
		BAD("--simulate knows degraded, failing, bridged, spinning and weak");
	const struct {
		const char *flag;
		bool set;
		const char *v;
	} names[] = {{"--duplog", f->set[F_DUPLOG], f->duplog},
	             {"--create-mask-stats", f->set[F_MASK_STATS] || f->set[F_MASK_STATS_OLD], f->mask_stats},
	             {"--errors", f->set[F_ERRORS], f->errors}};
	for (size_t i = 0; i < QC_LEN(names); i++)
		if (names[i].set && names[i].v[0] == 0)
			BAD("%s needs a file name", names[i].flag);
	return NULL;
#undef BAD
}

static int run_copy(int term, const flags *f, const reading *rd, char *const *pos, size_t npos, char *const *args,
                    size_t nargs, int64_t started_wall);

static int run(char *const *args, size_t nargs)
{
	int64_t started_wall = wall_ns(), started_mono = mono_ns();
	int t = tty_open();
	crash_set_term(t);
	flags f;
	argvec pos = {0};
	exit_refusal *r = parse(args, nargs, &f, &pos);
	int code;
	const char *mode = NULL;
	reading rd;
	if (r != NULL) {
		code = refuse(t, r);
	} else if (f.version) {
		char *v = xasprintf("%s\n", version_string());
		to_stdout(v);
		free(v);
		code = EXIT_OK;
	} else if (f.help) {
		char *u = usage_text();
		to_stdout(u);
		free(u);
		code = EXIT_OK;
	} else if ((r = flags_mode(&f, &mode)) != NULL) {
		code = refuse(t, r);
	} else if ((r = flags_values(&f, &rd)) != NULL) {
		code = refuse(t, r);
	} else if (strcmp(mode, "survey") == 0) {
		code = run_survey(t, &f, pos.v, pos.n, f.layout);
	} else if (strcmp(mode, "scan") == 0 || strcmp(mode, "mask-study") == 0 || strcmp(mode, "record-hashes") == 0) {
		code = run_scan(t, mode, &f, &rd, pos.v, pos.n, args, nargs, started_wall, started_mono);
	} else if (strcmp(mode, "remove-revfs-xattrs") == 0) {
		code = run_remove(t, &f, pos.v, pos.n, args, nargs, started_wall, started_mono);
	} else if (strcmp(mode, "make-key") == 0) {
		code = run_make_key(t, pos.n);
	} else if (strcmp(mode, "show-key") == 0) {
		code = run_show_key(t, pos.n);
	} else if (strcmp(mode, "recover-key") == 0) {
		code = run_recover_key(t, pos.n);
	} else {
		code = run_copy(t, &f, &rd, pos.v, pos.n, args, nargs, started_wall);
	}
	vec_free(&pos);
	crash_set_term(-1);
	if (t >= 0)
		close(t);
	return code;
}

int main(int argc, char **argv)
{
	signals_init();
	crash_install();
	fd_limit_raise(); /* macOS starts a shell's programs at 256 open files */
	return run(argv + 1, (size_t)(argc - 1));
}

bool test_hook_panic(void)
{
	const char *h = getenv("QCLONE_TEST_HOOK");
	return h != NULL && strcmp(h, "panic") == 0;
}

/* copy_refusal turns plan_resolve's refusal into its exit status (5.20). */
static exit_refusal *copy_refusal(const plan_error *e)
{
	int code = EXIT_USAGE;
	switch (e->kind) {
	case PLAN_ERR_SOURCE: code = EXIT_SOURCE; break;
	case PLAN_ERR_NOT_DIR: code = EXIT_DSTFILE; break;
	case PLAN_ERR_NESTED: code = EXIT_INTO; break;
	case PLAN_ERR_COLLIDE: code = EXIT_COLLIDE; break;
	default: break;
	}
	exit_refusal *r = exit_new(code, "%s", e->msg);
	for (size_t i = 0; i < e->n_named; i++) {
		char *q = quote(e->named[i].path);
		exit_refusal_name(r, e->named[i].what, q);
		free(q);
	}
	return r;
}

/* What a copy's signal handler and crash logger reach. */
typedef struct {
	stoptok stop;
	errlog *errs;
	ui_tui *tui;
} copy_run;

/* Ctrl-C (or SIGTERM, SIGHUP): the first stops the copy cleanly; the second
 * stops at once. */
static void copy_signal(void *ctx, int n)
{
	copy_run *c = ctx;
	if (n == 1) {
		stop_cancel(&c->stop);
		return;
	}
	if (n == 2) {
		if (c->tui != NULL)
			ui_tui_restore(c->tui);
		errlog_close(c->errs);
		_exit(EXIT_STOPPED);
	}
}

/* A bug must not leave the terminal unusable or dump a trace on the screen:
 * the crash handler restores the terminal and puts the trace in the error
 * file, through this. */
static void copy_log_panic(void *ctx, const char *msg)
{
	copy_run *c = ctx;
	errlog_log(c->errs, "panic", "qclone", msg);
	errlog_close(c->errs);
}

static int errlog_open_now_fn(void *ctx, qerr *err) { return errlog_open_now(ctx, err); }

/* The engine's thread: done gets the result. */
typedef struct {
	copier *eng;
	stoptok *stop;
	qerr err;
	int rc;
	chan *done;
} engine_job;

static void *engine_thread(void *arg)
{
	engine_job *j = arg;
	j->rc = copier_run(j->eng, j->stop, &j->err);
	chan_send(j->done, j);
	return NULL;
}

static void record(ui_history *h, const status_snapshot *s)
{
	ui_history_record(h, s->now, s->rate, s->rate_ok && s->rate_settled, s->reading);
}

static int run_copy(int term, const flags *f, const reading *rd, char *const *pos, size_t npos, char *const *args,
                    size_t nargs, int64_t started_wall)
{
	/* the test hook: a panic at a display tick (Go's copyPanicHook) */
	bool panic_hook = test_hook_panic();
	sim_drive dev = {0}; /* the nil drive, when not simulating */
	if (strcmp(f->simulate, "degraded") == 0)
		dev = sim_device_drive(sim_device_new(sim_degraded()));
	else if (strcmp(f->simulate, "failing") == 0)
		dev = sim_device_drive(sim_device_new(sim_failing()));
	else if (strcmp(f->simulate, "bridged") == 0)
		dev = sim_device_drive(sim_device_new(sim_bridged()));
	else if (strcmp(f->simulate, "spinning") == 0)
		dev = sim_hdd_drive(sim_hdd_new(sim_spinning()));
	else if (strcmp(f->simulate, "weak") == 0)
		dev = sim_hdd_drive(sim_hdd_new(sim_weak_spinning()));
	plan_error *perr = NULL;
	plan *p = plan_resolve((const char *const *)pos, npos, &perr);
	if (p == NULL) {
		int code = refuse(term, copy_refusal(perr));
		plan_error_free(perr);
		sim_drive_release(&dev);
		return code;
	}
	plan_order order = PLAN_ORDER_HASH;
	plan_parse_order(f->order, &order, NULL);
	char fstype[PLAN_FSTYPE_MAX];
	char *existing = plan_existing(p->dst);
	plan_fstype(existing, fstype);
	free(existing);
	plan_layout layout = plan_default_layout(fstype);
	if (f->layout[0] != 0)
		plan_parse_layout(f->layout, &layout, NULL);
	char *err_path = f->errors[0] != 0 ? xstrdup(f->errors) : errlog_default_path(started_wall);
	copy_run c = {.errs = errlog_new(err_path, args, nargs, started_wall)};
	free(err_path);
	stop_init(&c.stop);
	crash_to(f->errors, errlog_open_now_fn, c.errs);

	const char *nc = getenv("NO_COLOR"), *tm = getenv("TERM");
	bool color = term >= 0 && !f->no_color && (nc == NULL || nc[0] == 0) && (tm == NULL || strcmp(tm, "dumb") != 0);
	copier_options o = {
	    .readers = rd->readers,
	    .tuner = rd->tuner,
	    .slow_lane = rd->slow_lane,
	    .slow_fixed = rd->slow_fixed,
	    .queue = rd->queue,
	    .no_lanes = f->no_lanes,
	    .chunk = rd->chunk,
	    .fixed = f->fixed,
	    .cached = f->cached,
	    .modify_window = NS_S,
	    .retries = 3,
	    .errors = c.errs,
	    .sim = dev,
	    .rescue = f->rescue,
	    .order = order,
	    .verify = f->verify,
	    .layout = layout,
	    .buffer = rd->buffer,
	    .scratch = f->scratch,
	    .src_medium = f->medium_src,
	    .dst_medium = f->medium_dst,
	    .no_erc = f->no_erc,
	};
	copier *eng = copier_new(p, o);
	status_snapshot s0 = {0};
	copier_snapshot(eng, &s0);
	ui_history *hist = ui_history_new(s0.start);
	status_snapshot_free(&s0);
	ui_plain *plain_out = NULL;
	crash_set_logger(copy_log_panic, &c);
	if (term >= 0) {
		if (f->plain) {
			plain_out = ui_plain_new(term, 10 * NS_S);
		} else {
			VEC(const char *) srcs = {0};
			for (size_t i = 0; i < p->roots.n; i++)
				vec_push(&srcs, p->roots.v[i].arg);
			ui_frame fr = {.color = color, .sources = srcs.v, .nsources = srcs.n, .dst = p->dst};
			c.tui = ui_tui_new(term, &fr, hist);
			vec_free(&srcs);
			ui_tui_start(c.tui);
			crash_tui_active(true);
		}
	}

	signals_notify(copy_signal, &c);
	engine_job job = {.eng = eng, .stop = &c.stop, .done = chan_new(1)};
	pthread_t th = thread_start(engine_thread, &job);
	const int64_t tick = 250 * NS_MS;
	int64_t next = mono_ns() + tick;
	for (;;) {
		void *got;
		if (chan_recv_ns(job.done, &got, next - mono_ns()) == 1)
			break;
		int64_t now = mono_ns();
		if (now < next)
			continue;
		while (next <= now) /* a ticker drops the ticks it can't deliver */
			next += tick;
		if (panic_hook)
			qc_fatal("a test hook's panic");
		status_snapshot s = {0};
		copier_snapshot(eng, &s);
		record(hist, &s);
		if (c.tui != NULL)
			ui_tui_draw(c.tui, &s);
		if (plain_out != NULL)
			ui_plain_maybe(plain_out, &s);
		status_snapshot_free(&s);
	}
	pthread_join(th, NULL);
	chan_free(job.done);
	if (panic_hook) /* a copy done before the first tick: the hook still fires */
		qc_fatal("a test hook's panic");
	status_snapshot final = {0};
	copier_snapshot(eng, &final);
	record(hist, &final);
	if (job.rc != 0) {
		errlog_log_err(c.errs, "start", p->dst, &job.err);
		status_snapshot_free(&final);
		copier_snapshot(eng, &final);
	}
	if (c.tui != NULL) {
		ui_tui_stop(c.tui, &final);
		crash_tui_active(false);
	}
	errlog_close(c.errs);
	if (term >= 0) {
		strvec lines = ui_summary(&final);
		for (size_t i = 0; i < lines.n; i++)
			say(term, "%s\n", lines.v[i]);
		strvec_free(&lines);
	}
	qerr w;
	if (errlog_write_err(c.errs, &w) && final.errors > 0)
		say(term, "qclone: could not write the error file: %s\n", w.msg);
	int code = EXIT_OK;
	if (final.canceled)
		code = EXIT_STOPPED;
	else if (job.rc != 0 || final.errors > 0)
		code = EXIT_ERRORS;
	signals_stop();
	crash_set_logger(NULL, NULL);
	crash_set_file(-1);
	status_snapshot_free(&final);
	ui_tui_free(c.tui);
	ui_plain_free(plain_out);
	copier_free(eng);
	ui_history_free(hist);
	errlog_free(c.errs);
	stop_destroy(&c.stop);
	plan_free(p);
	sim_drive_release(&dev);
	return code;
}
