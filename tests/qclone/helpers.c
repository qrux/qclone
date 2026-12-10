/* helpers.c: see helpers.h. */
#include "helpers.h"

#include <fcntl.h>
#include <ftw.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/mount.h>
#else
#include <sys/statvfs.h>
#endif

extern char **environ;

const char *qclone_bin(void)
{
	static char *bin;
	if (bin != NULL)
		return bin;
	const char *e = getenv("QCLONE_BIN");
	if (e != NULL && e[0] != 0) {
		bin = xstrdup(e);
	} else {
		bin = P("%s/build/qclone", t_repo());
		char *cmd = P("make --no-print-directory -C '%s' '%s' >&2", t_repo(), bin);
		int rc = system(cmd);
		REQUIRE(rc == 0, "building qclone: %s exited %d", cmd, rc);
	}
	REQUIRE(access(bin, X_OK) == 0, "no qclone binary at %s", bin);
	return bin;
}

/* --- running it ----------------------------------------------------------- */

typedef struct {
	int fd;
	char *text;
	atomic_bool done;
	bool strip_cr;
	/* a terminal's reader can type: once what's been read holds when,
	 * answer is written back (qclone 9.1: --recover-key's prompt) */
	const char *when, *answer;
} reader;

static void *read_thread(void *arg)
{
	reader *r = arg;
	sbuf b = {0};
	char buf[32768];
	for (;;) {
		ssize_t n = read(r->fd, buf, sizeof buf);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break; /* EOF, or EIO once a terminal's last slave is closed */
		for (ssize_t i = 0; i < n; i++)
			if (!r->strip_cr || buf[i] != '\r')
				sb_addc(&b, buf[i]);
		if (r->when != NULL && strstr(sb_str(&b), r->when) != NULL) {
			r->when = NULL;
			write_all(r->fd, r->answer, strlen(r->answer));
		}
	}
	r->text = sb_take(&b);
	atomic_store(&r->done, true);
	return NULL;
}

struct spawned {
	pid_t pid;
	reader out, err;
	pthread_t ro, re;
	bool reaped;
	int status;
};

/* child_env is the environment for a run: TERM set, so a terminal run looks
 * like a real one, NO_COLOR unset, and env's settings added. */
static char **child_env(char *const env[])
{
	VEC(char *) v = {0};
	for (char **e = environ; *e; e++)
		if (!str_has_prefix(*e, "TERM=") && !str_has_prefix(*e, "NO_COLOR="))
			vec_push(&v, *e);
	vec_push(&v, "TERM=xterm-256color");
	for (size_t i = 0; env != NULL && env[i] != NULL; i++)
		vec_push(&v, env[i]);
	vec_push(&v, NULL);
	return v.v;
}

static char **full_argv(char *const args[])
{
	VEC(char *) v = {0};
	vec_push(&v, (char *)qclone_bin());
	for (size_t i = 0; args[i] != NULL; i++)
		vec_push(&v, args[i]);
	vec_push(&v, NULL);
	return v.v;
}

/* spawn starts the child: pty >= 0 is a terminal's slave to make its
 * controlling terminal and stdin (and stdout with stdout_tty); otherwise
 * a new session with no terminal. */
static spawned *spawn(const char *dir, char *const env[], char *const args[], int pty, bool stdout_tty)
{
	char **argv = full_argv(args), **envp = child_env(env);
	int po[2], pe[2];
	REQUIRE(pipe(po) == 0 && pipe(pe) == 0, "pipe: %s", strerror(errno));
	fflush(NULL);
	pid_t pid = fork();
	REQUIRE(pid >= 0, "fork: %s", strerror(errno));
	if (pid == 0) {
		setsid();
		if (pty >= 0) {
			ioctl(pty, TIOCSCTTY, 0);
			dup2(pty, 0);
		} else {
			int null = open("/dev/null", O_RDONLY);
			dup2(null, 0);
		}
		dup2(stdout_tty && pty >= 0 ? pty : po[1], 1);
		dup2(pe[1], 2);
		for (int fd = 3; fd < 256; fd++)
			close(fd);
		if (chdir(dir) != 0)
			_exit(126);
		execve(argv[0], argv, envp);
		_exit(127);
	}
	close(po[1]);
	close(pe[1]);
	free(argv);
	free(envp);
	spawned *s = xcalloc(1, sizeof *s);
	s->pid = pid;
	s->out.fd = po[0];
	s->err.fd = pe[0];
	s->ro = thread_start(read_thread, &s->out);
	s->re = thread_start(read_thread, &s->err);
	return s;
}

spawned *spawn_notty(const char *dir, char *const env[], char *const args[])
{
	return spawn(dir, env, args, -1, false);
}

pid_t spawned_pid(const spawned *s) { return s->pid; }

bool spawned_done(spawned *s)
{
	if (s->reaped)
		return true;
	if (waitpid(s->pid, &s->status, WNOHANG) == s->pid)
		s->reaped = true;
	return s->reaped;
}

static int reap(spawned *s, int secs, bool *timed_out)
{
	int64_t deadline = mono_ns() + secs * NS_S;
	*timed_out = false;
	while (!spawned_done(s)) {
		if (mono_ns() > deadline) {
			kill(s->pid, SIGKILL);
			while (waitpid(s->pid, &s->status, 0) < 0 && errno == EINTR) {
			}
			s->reaped = true;
			*timed_out = true;
			break;
		}
		sleep_ns(5 * NS_MS);
	}
	return WIFEXITED(s->status) ? WEXITSTATUS(s->status) : 128 + WTERMSIG(s->status);
}

result spawned_wait(spawned *s, int secs)
{
	bool timed_out;
	result r = {0};
	r.code = reap(s, secs, &timed_out);
	pthread_join(s->ro, NULL);
	pthread_join(s->re, NULL);
	close(s->out.fd);
	close(s->err.fd);
	r.out = s->out.text;
	r.err = s->err.text;
	r.tty = xstrdup("");
	free(s);
	CHECK(!timed_out, "qclone timed out");
	return r;
}

result run_notty_env(const char *dir, char *const env[], char *const args[])
{
	return spawned_wait(spawn(dir, env, args, -1, false), 60);
}

result run_notty(const char *dir, char *const args[]) { return run_notty_env(dir, NULL, args); }

static result pty_run(const char *dir, bool stdout_tty, char *const env[], char *const args[], const char *when,
                      const char *answer);

result run_pty(const char *dir, bool stdout_tty, char *const env[], char *const args[])
{
	return pty_run(dir, stdout_tty, env, args, NULL, NULL);
}

result run_pty_answer(const char *dir, char *const env[], char *const args[], const char *when, const char *answer)
{
	return pty_run(dir, false, env, args, when, answer);
}

static result pty_run(const char *dir, bool stdout_tty, char *const env[], char *const args[], const char *when,
                      const char *answer)
{
	/* O_NOCTTY on both ends: the test's own process never takes the
	 * terminal */
	int master = posix_openpt(O_RDWR | O_NOCTTY);
	if (master < 0)
		SKIP("no pseudo-terminal: %s", strerror(errno));
	if (grantpt(master) != 0 || unlockpt(master) != 0)
		SKIP("no pseudo-terminal: %s", strerror(errno));
	char *name = ptsname(master);
	if (name == NULL)
		SKIP("no pseudo-terminal: ptsname: %s", strerror(errno));
	int slave = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (slave < 0)
		SKIP("no pseudo-terminal: %s: %s", name, strerror(errno));
	fcntl(master, F_SETFD, FD_CLOEXEC);
	struct winsize ws = {.ws_row = 40, .ws_col = 120}; /* a size, as a real one has */
	ioctl(master, TIOCSWINSZ, &ws);
	reader term = {.fd = master, .strip_cr = true, .when = when, .answer = answer};
	spawned *s = spawn(dir, env, args, slave, stdout_tty);
	close(slave); /* the child's copies are the only ones now */
	pthread_t rt = thread_start(read_thread, &term);
	result r = spawned_wait(s, 60);
	int64_t deadline = mono_ns() + 5 * NS_S;
	while (!atomic_load(&term.done) && mono_ns() < deadline)
		sleep_ns(5 * NS_MS);
	if (atomic_load(&term.done)) {
		pthread_join(rt, NULL);
		free(r.tty);
		r.tty = term.text;
		close(master);
	} else {
		pthread_detach(rt);
		t_fail(__FILE__, __LINE__, "the terminal didn't close after qclone exited");
	}
	return r;
}

/* --- trees ---------------------------------------------------------------- */

static int by_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static uint64_t splitmix(uint64_t *x)
{
	uint64_t z = (*x += 0x9e3779b97f4a7c15ULL);
	z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
	z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
	return z ^ (z >> 31);
}

void write_tree(const char *root, const char *const *names, const int *sizes, size_t n)
{
	uint64_t seed = n;
	size_t *order = xcalloc(n ? n : 1, sizeof *order);
	char **sorted = xcalloc(n ? n : 1, sizeof *sorted);
	for (size_t i = 0; i < n; i++)
		sorted[i] = (char *)names[i];
	qsort(sorted, n, sizeof *sorted, by_str);
	for (size_t i = 0; i < n; i++) {
		size_t k = 0;
		while (names[k] != sorted[i])
			k++;
		order[i] = k;
	}
	for (size_t i = 0; i < n; i++) {
		size_t k = order[i];
		size_t sz = (size_t)sizes[k];
		uint8_t *b = xmalloc(sz + 8);
		for (size_t j = 0; j < sz; j += 8) {
			uint64_t v = splitmix(&seed);
			memcpy(b + j, &v, 8);
		}
		char *p = path_join(root, names[k]);
		t_write_file(p, b, sz);
		if (i == 0) {
			char *c = path_join(root, "copy-of-first");
			t_write_file(c, b, sz);
			free(c);
		}
		free(p);
		free(b);
	}
	free(order);
	free(sorted);
}

void small_tree(const char *root)
{
	const char *names[] = {"a/one.jpg", "a/two.txt", "b/c/three", "b/four.mov", "b/empty.dat"};
	const int sizes[] = {40 << 10, 3000, 200 << 10, 90 << 10, 0};
	write_tree(root, names, sizes, QC_LEN(names));
}

static strvec walked;
static size_t walk_root_len;

static int walk_one(const char *p, const struct stat *st, int flag, struct FTW *f)
{
	(void)st;
	(void)flag;
	(void)f;
	const char *rel = p + walk_root_len;
	if (*rel == '/')
		rel++;
	strvec_push(&walked, *rel ? rel : ".");
	return 0;
}

char *listing(const char *dir)
{
	walked = (strvec){0};
	walk_root_len = strlen(dir);
	nftw(dir, walk_one, 32, FTW_PHYS);
	qsort(walked.v, walked.n, sizeof *walked.v, by_str);
	char *s = strvec_join(&walked, "\n");
	strvec_free(&walked);
	return s;
}

strvec lines_of(const char *s)
{
	strvec v = {0};
	if (s == NULL)
		return v;
	char *t = xstrdup(s);
	size_t n = strlen(t);
	if (n > 0 && t[n - 1] == '\n')
		t[n - 1] = 0;
	if (t[0] != 0) {
		char *p = t;
		for (;;) {
			char *nl = strchr(p, '\n');
			if (nl == NULL) {
				strvec_push(&v, p);
				break;
			}
			*nl = 0;
			strvec_push(&v, p);
			p = nl + 1;
		}
	}
	free(t);
	return v;
}

bool contains(const char *s, const char *sub) { return s != NULL && strstr(s, sub) != NULL; }

void check_refusal(const char *what, const result *r, int code, char *const forbid[])
{
	if (r->code != code)
		t_fail(__FILE__, __LINE__, "%s: exit status %d, want %d; stderr:\n%s", what, r->code, code, r->err);
	if (r->out[0] != 0)
		t_fail(__FILE__, __LINE__, "%s: stdout isn't empty:\n%s", what, r->out);
	strvec ls = lines_of(r->err);
	if (ls.n < 2) {
		t_fail(__FILE__, __LINE__, "%s: stderr has %zu lines, want the reason and the --help line:\n%s", what,
		       ls.n, r->err);
		strvec_free(&ls);
		return;
	}
	if (strcmp(ls.v[ls.n - 1], EXIT_HELP_LINE) != 0)
		t_fail(__FILE__, __LINE__, "%s: stderr's last line is \"%s\", want \"%s\"", what, ls.v[ls.n - 1],
		       EXIT_HELP_LINE);
	char want[32];
	snprintf(want, sizeof want, "(exit %d)", code);
	if (!str_has_suffix(ls.v[ls.n - 2], want))
		t_fail(__FILE__, __LINE__, "%s: the reason's line \"%s\" doesn't end with \"%s\"", what, ls.v[ls.n - 2],
		       want);
	if (contains(r->err, "usage:") || contains(r->err, "Exit status:"))
		t_fail(__FILE__, __LINE__, "%s: usage text follows a refusal:\n%s", what, r->err);
	for (size_t i = 0; forbid != NULL && forbid[i] != NULL; i++)
		if (forbid[i][0] != 0 && contains(r->err, forbid[i]))
			t_fail(__FILE__, __LINE__, "%s: stderr names a path (\"%s\"):\n%s", what, forbid[i], r->err);
	strvec_free(&ls);
}

char **paths_of(const char *p)
{
	char **out = xcalloc(8, sizeof *out);
	size_t n = 0;
	out[n++] = xstrdup(p);
	char real[4096];
	if (realpath(p, real) != NULL && strcmp(real, p) != 0)
		out[n++] = xstrdup(real);
	if (str_has_prefix(p, "/private/"))
		out[n++] = xstrdup(p + strlen("/private"));
	return out;
}

bool noatime_or_read_only(const char *path)
{
#if defined(__APPLE__)
	struct statfs st;
	if (statfs(path, &st) != 0)
		return false;
	return (st.f_flags & (MNT_NOATIME | MNT_RDONLY)) != 0;
#else
	struct statvfs st;
	if (statvfs(path, &st) != 0)
		return false;
	return (st.f_flag & (ST_NOATIME | ST_RDONLY)) != 0;
#endif
}

jv *dup_header(const char *path)
{
	size_t n = 0;
	char *b = t_read_file(path, &n);
	REQUIRE(b != NULL, "no dup log: %s", strerror(errno));
	REQUIRE(n > 0, "the dup log is empty");
	char *nl = memchr(b, '\n', n);
	size_t len = nl ? (size_t)(nl - b) : n;
	char *err = NULL;
	jv *h = json_parse(b, len, &err);
	REQUIRE(h != NULL, "the dup log's first line isn't JSON: %s", err);
	const char *t = jstr(h, "t");
	REQUIRE(t != NULL && strcmp(t, "header") == 0, "the dup log's first record is %s, not the header",
	        t ? t : "(none)");
	free(b);
	return h;
}

char *strip_csi(const char *s)
{
	sbuf b = {0};
	for (size_t i = 0; s[i];) {
		if (s[i] == 0x1b && s[i + 1] == '[') {
			size_t j = i + 2;
			while (s[j] >= 0x30 && s[j] <= 0x3f)
				j++;
			while (s[j] >= 0x20 && s[j] <= 0x2f)
				j++;
			if (s[j] >= 0x40 && s[j] <= 0x7e) {
				i = j + 1;
				continue;
			}
		}
		sb_addc(&b, s[i++]);
	}
	return sb_take(&b);
}

char *itoa3(int i) { return P("%03d", i % 1000); }
