/* t.c: the test runner; see t.h. */
#include "t.h"

#include <fcntl.h>
#include <ftw.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef QCLONE_REPO
#define QCLONE_REPO "."
#endif

typedef struct {
	const char *name, *file;
	int line;
	t_fn fn;
} t_case;

static VEC(t_case) cases;
static int failed_here;
static jmp_buf stop_jmp;
static bool keep, verbose;
static char tmpdir[4096];

void t_register(const char *name, t_fn fn, const char *file, int line)
{
	t_case c = {name, file, line, fn};
	vec_push(&cases, c);
}

void t_fail(const char *file, int line, const char *fmt, ...)
{
	failed_here++;
	const char *f = strrchr(file, '/');
	fprintf(stderr, "    %s:%d: ", f ? f + 1 : file, line);
	va_list ap;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

void t_failc(const char *file, int line, const char *what, const char *cond, const char *fmt, ...)
{
	char msg[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof msg, fmt, ap);
	va_end(ap);
	t_fail(file, line, "%s(%s)%s%s", what, cond, msg[0] ? " " : "", msg);
}

void t_logf(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("    ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

_Noreturn void t_stop(void) { longjmp(stop_jmp, 1); }

_Noreturn void t_skip(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fputs("    skip: ", stderr);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	longjmp(stop_jmp, 2);
}

const char *t_repo(void) { return QCLONE_REPO; }

bool t_short(void) { return getenv("QCLONE_TEST_SHORT") != NULL; }

const char *t_tmpdir(void)
{
	if (tmpdir[0] == 0) {
		const char *base = getenv("TMPDIR");
		snprintf(tmpdir, sizeof tmpdir, "%s/qclone-test-XXXXXX", base && *base ? base : "/tmp");
		/* TMPDIR on macOS ends in '/'; tidy the double slash */
		char *dbl;
		while ((dbl = strstr(tmpdir, "//")) != NULL)
			memmove(dbl, dbl + 1, strlen(dbl));
		if (mkdtemp(tmpdir) == NULL) {
			t_fail(__FILE__, __LINE__, "mkdtemp: %s", strerror(errno));
			t_stop();
		}
		/* resolve /var -> /private/var so paths compare as the kernel sees them */
		char real[4096];
		if (realpath(tmpdir, real) != NULL)
			snprintf(tmpdir, sizeof tmpdir, "%s", real);
	}
	return tmpdir;
}

static void mkparents(const char *path)
{
	char *d = path_dir(path);
	if (strcmp(d, path) != 0 && access(d, F_OK) != 0) {
		mkparents(d);
		mkdir(d, 0755);
	}
	free(d);
}

void t_write_file(const char *path, const void *data, size_t n)
{
	mkparents(path);
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || write_all(fd, data, n) != 0) {
		t_fail(__FILE__, __LINE__, "write %s: %s", path, strerror(errno));
		if (fd >= 0)
			close(fd);
		t_stop();
	}
	close(fd);
}

char *t_read_file(const char *path, size_t *n)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return NULL;
	sbuf b = {0};
	char buf[65536];
	ssize_t r;
	while ((r = read(fd, buf, sizeof buf)) > 0)
		sb_addn(&b, buf, (size_t)r);
	close(fd);
	if (n)
		*n = b.n;
	return sb_take(&b);
}

static char *slurp(int fd)
{
	sbuf b = {0};
	char buf[65536];
	ssize_t r;
	while ((r = read(fd, buf, sizeof buf)) > 0 || (r < 0 && errno == EINTR))
		if (r > 0)
			sb_addn(&b, buf, (size_t)r);
	return sb_take(&b);
}

typedef struct {
	int fd;
	char *text;
} reader;

static void *read_thread(void *arg)
{
	reader *r = arg;
	r->text = slurp(r->fd);
	return NULL;
}

int t_run(char *const argv[], const char *in, char **out, char **err)
{
	int po[2], pe[2], pi[2];
	if (pipe(po) || pipe(pe) || pipe(pi))
		return -1;
	pid_t pid = fork();
	if (pid == 0) {
		dup2(pi[0], 0);
		dup2(po[1], 1);
		dup2(pe[1], 2);
		close(pi[0]);
		close(pi[1]);
		close(po[0]);
		close(po[1]);
		close(pe[0]);
		close(pe[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(pi[0]);
	close(po[1]);
	close(pe[1]);
	reader ro = {po[0], NULL}, re = {pe[0], NULL};
	pthread_t a = thread_start(read_thread, &ro), b = thread_start(read_thread, &re);
	if (in)
		write_all(pi[1], in, strlen(in));
	close(pi[1]);
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	close(po[0]);
	close(pe[0]);
	int st = 0;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
	}
	if (out)
		*out = ro.text;
	else
		free(ro.text);
	if (err)
		*err = re.text;
	else
		free(re.text);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
}

static int rm_one(const char *p, const struct stat *st, int flag, struct FTW *f)
{
	(void)st;
	(void)flag;
	(void)f;
	chmod(p, 0700); /* tests make read-only things */
	remove(p);
	return 0;
}

static void rm_tree(const char *dir)
{
	/* undo chflags uchg and the like, which some tests set */
	char *cmd = xasprintf("chflags -R nouchg,noschg '%s' 2>/dev/null; chmod -R u+rwx '%s' 2>/dev/null", dir, dir);
	if (system(cmd) != 0) {
	}
	free(cmd);
	nftw(dir, rm_one, 32, FTW_DEPTH | FTW_PHYS);
}

/* Runs one case in a child; 0 pass, 1 fail, 2 skip. */
static int run_case(const t_case *c)
{
	fflush(NULL);
	pid_t pid = fork();
	if (pid == 0) {
		int r = setjmp(stop_jmp);
		if (r == 0)
			c->fn();
		if (tmpdir[0]) {
			if (keep)
				fprintf(stderr, "    kept %s\n", tmpdir);
			else
				rm_tree(tmpdir);
		}
		fflush(NULL);
		_exit(r == 2 && failed_here == 0 ? 2 : failed_here ? 1 : 0);
	}
	int st;
	while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {
	}
	if (WIFSIGNALED(st)) {
		fprintf(stderr, "    crashed: signal %d (%s)\n", WTERMSIG(st), strsignal(WTERMSIG(st)));
		return 1;
	}
	return WEXITSTATUS(st);
}

int main(int argc, char **argv)
{
	const char *only = NULL;
	bool list = false;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-run") == 0 && i + 1 < argc)
			only = argv[++i];
		else if (strcmp(argv[i], "-list") == 0)
			list = true;
		else if (strcmp(argv[i], "-keep") == 0)
			keep = true;
		else if (strcmp(argv[i], "-v") == 0)
			verbose = true;
	}
	signal(SIGPIPE, SIG_IGN);
	int pass = 0, fail = 0, skip = 0;
	int64_t t0 = mono_ns();
	for (size_t i = 0; i < cases.n; i++) {
		const t_case *c = &cases.v[i];
		if (only && strstr(c->name, only) == NULL)
			continue;
		if (list) {
			printf("%s\n", c->name);
			continue;
		}
		int64_t s = mono_ns();
		if (verbose)
			fprintf(stderr, "=== %s\n", c->name);
		int r = run_case(c);
		double secs = (double)(mono_ns() - s) / 1e9;
		if (r == 0) {
			pass++;
			if (verbose)
				fprintf(stderr, "--- ok   %s (%.2fs)\n", c->name, secs);
		} else if (r == 2) {
			skip++;
			fprintf(stderr, "--- skip %s\n", c->name);
		} else {
			fail++;
			fprintf(stderr, "--- FAIL %s (%.2fs)\n", c->name, secs);
		}
	}
	if (list)
		return 0;
	const char *me = strrchr(argv[0], '/');
	printf("%s %s: %d passed, %d failed, %d skipped (%.1fs)\n", fail ? "FAIL" : "ok  ",
	       me ? me + 1 : argv[0], pass, fail, skip, (double)(mono_ns() - t0) / 1e9);
	return fail ? 1 : 0;
}
