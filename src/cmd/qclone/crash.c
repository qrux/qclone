/* crash.c: what happens when qclone crashes, the C stand-in for Go's runtime
 * crash output (debug.SetCrashOutput) and for the recover in each mode.
 *
 * A fault (SIGSEGV, SIGBUS, SIGILL, SIGFPE) or an internal error (qc_fatal,
 * which aborts: SIGABRT) puts the terminal back, writes a backtrace to
 * stderr, logs the crash in the mode's error file (the named one, written
 * straight to its descriptor, or through the mode's own logger, which
 * creates the default one), says so on the terminal in 5.18.8's line, and
 * exits 4 (an internal error), as Go's recovered panic did. SIGQUIT writes
 * its backtrace to stderr and the named error file, as Go's SIGQUIT dump
 * did, then dies by its default action.
 *
 * stderr's stdio stream is replaced at the start by one that writes
 * straight through to the descriptor and keeps the last bytes written, so
 * the crash can put qc_fatal's line (base.c writes it there just before it
 * aborts) in the error file too. Nothing else writes stderr through stdio:
 * refusals write its descriptor (out.c). Where neither funopen (macOS) nor
 * fopencookie (glibc) exists, the reason is left out.
 *
 * backtrace() sees the crashing thread only; Go's dump had every goroutine. */
#include "cmd/qclone/qclone.h"

#include <execinfo.h>
#include <signal.h>
#include <unistd.h>

/* The last bytes written to stderr through stdio: a ring of KEPT bytes. */
#define KEPT 4096
static char kept[KEPT];
static atomic_size_t kept_n; /* bytes ever written */
static char alt_stack[1 << 16]; /* the main thread's signal stack, for a stack overflow */

static atomic_int crash_term = -1, crash_file = -1;
static atomic_bool tui_on, in_crash;
static void (*_Atomic crash_log)(void *ctx, const char *msg);
static void *_Atomic crash_log_ctx;

void crash_set_term(int fd) { atomic_store(&crash_term, fd); }
void crash_tui_active(bool on) { atomic_store(&tui_on, on); }
void crash_set_file(int fd) { atomic_store(&crash_file, fd); }

void crash_set_logger(void (*log)(void *ctx, const char *msg), void *ctx)
{
	atomic_store(&crash_log, NULL);
	atomic_store(&crash_log_ctx, ctx);
	atomic_store(&crash_log, log);
}

/* sig_name is the signal as Go's runtime names it. */
static const char *sig_name(int sig)
{
	switch (sig) {
	case SIGSEGV: return "SIGSEGV: segmentation violation";
	case SIGBUS: return "SIGBUS: bus error";
	case SIGILL: return "SIGILL: illegal instruction";
	case SIGFPE: return "SIGFPE: floating-point exception";
	case SIGABRT: return "SIGABRT: abort";
	case SIGQUIT: return "SIGQUIT: quit";
	}
	return "signal";
}

/* A fixed buffer to build text in, without malloc (the heap may be what
 * broke). */
typedef struct {
	char s[2048];
	size_t n;
} text;

static void add(text *t, const char *s, size_t n)
{
	if (n > sizeof t->s - 1 - t->n)
		n = sizeof t->s - 1 - t->n;
	memcpy(t->s + t->n, s, n);
	t->n += n;
	t->s[t->n] = 0;
}

static void adds(text *t, const char *s) { add(t, s, strlen(s)); }

/* keep notes bytes written to stderr. */
static void keep(const char *b, size_t n)
{
	size_t at = atomic_fetch_add(&kept_n, n);
	for (size_t i = 0; i < n; i++)
		kept[(at + i) % KEPT] = b[i];
}

#if defined(__APPLE__)
static int tee_write(void *cookie, const char *b, int n)
{
	(void)cookie;
	write_all(STDERR_FILENO, b, (size_t)n);
	keep(b, (size_t)n);
	return n;
}
#elif defined(__GLIBC__)
static ssize_t tee_write(void *cookie, const char *b, size_t n)
{
	(void)cookie;
	write_all(STDERR_FILENO, b, n);
	keep(b, n);
	return (ssize_t)n;
}
#endif

/* tee_stderr replaces stdio's stderr with one that writes through and
 * keeps what it wrote. */
static void tee_stderr(void)
{
	FILE *f = NULL;
#if defined(__APPLE__)
	f = funopen(NULL, NULL, tee_write, NULL, NULL);
#elif defined(__GLIBC__)
	f = fopencookie(NULL, "w", (cookie_io_functions_t){.write = tee_write});
#endif
	if (f != NULL) {
		setvbuf(f, NULL, _IONBF, 0);
		stderr = f;
	}
}

/* fatal_reason copies qc_fatal's message, the last one stderr kept, without
 * its "qclone: fatal: " and its newline, to out ("" when the crash didn't
 * come through qc_fatal). */
static void fatal_reason(char out[1024])
{
	size_t total = atomic_load(&kept_n), n = total < KEPT ? total : KEPT;
	char flat[KEPT + 1];
	for (size_t i = 0; i < n; i++)
		flat[i] = kept[(total - n + i) % KEPT];
	flat[n] = 0;
	out[0] = 0;
	const char *p = NULL;
	for (const char *q = flat; (q = memmem(q, (size_t)(flat + n - q), "qclone: fatal: ", 15)) != NULL; q++)
		p = q;
	if (p == NULL)
		return;
	p += 15;
	size_t k = strcspn(p, "\n");
	if (k > 1023)
		k = 1023;
	memcpy(out, p, k);
	out[k] = 0;
}

static void on_alarm(int sig)
{
	(void)sig;
	_exit(EXIT_INTERNAL); /* the mode's logger hung: give up on the error file */
}

/* log_with is the default error file's record, through the mode's logger,
 * which takes locks and allocates: a watchdog ends it if it hangs. */
static void log_with(void (*log)(void *ctx, const char *msg), void *ctx, const char *head, void **frames, int n)
{
	struct sigaction sa = {0};
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	sigset_t al;
	sigemptyset(&al);
	sigaddset(&al, SIGALRM);
	pthread_sigmask(SIG_UNBLOCK, &al, NULL);
	alarm(5);
	char **sym = backtrace_symbols(frames, n);
	size_t len = strlen(head) + 1;
	for (int i = 0; sym != NULL && i < n; i++)
		len += strlen(sym[i]) + 1;
	char *msg = malloc(len);
	if (msg != NULL) {
		strcpy(msg, head);
		for (int i = 0; sym != NULL && i < n; i++) {
			strcat(msg, sym[i]);
			strcat(msg, "\n");
		}
		size_t k = strlen(msg);
		if (k > 0 && msg[k - 1] == '\n')
			msg[k - 1] = 0; /* the log adds its own */
		log(ctx, msg);
	}
	alarm(0);
}

static void handler(int sig, siginfo_t *info, void *uctx)
{
	(void)info;
	(void)uctx;
	if (atomic_exchange(&in_crash, true))
		_exit(EXIT_INTERNAL); /* a crash while handling one */
	int term = atomic_load(&crash_term), file = atomic_load(&crash_file);
	if (term >= 0 && atomic_load(&tui_on)) {
		static const char restore[] = "\x1b[?25h\x1b[?1049l";
		write_all(term, restore, sizeof restore - 1);
	}
	void *frames[64];
	int n = backtrace(frames, (int)QC_LEN(frames));
	char reason[1024];
	fatal_reason(reason);

	/* stderr: after qc_fatal's line, if any, the signal and the backtrace */
	text e = {0};
	adds(&e, sig_name(sig));
	adds(&e, "\nbacktrace:\n");
	write_all(STDERR_FILENO, e.s, e.n);
	backtrace_symbols_fd(frames, n, STDERR_FILENO);

	/* the record: an error file's line, as the mode's recover logged it */
	text head = {0};
	if (sig != SIGQUIT) {
		if (reason[0] != 0)
			adds(&head, reason);
		else
			adds(&head, "internal error");
		adds(&head, "\n[signal ");
		adds(&head, sig_name(sig));
		adds(&head, "]\nbacktrace:\n");
	} else {
		adds(&head, "SIGQUIT: quit\nbacktrace:\n");
	}
	void (*log)(void *, const char *) = atomic_load(&crash_log);
	void *log_ctx = atomic_load(&crash_log_ctx);
	if (file >= 0) {
		text line = {0};
		if (sig != SIGQUIT) {
			char now[40];
			fmt_rfc3339(now, wall_ns());
			adds(&line, now);
			adds(&line, "  panic  qclone: ");
		}
		add(&line, head.s, head.n);
		write_all(file, line.s, line.n);
		backtrace_symbols_fd(frames, n, file);
	} else if (sig != SIGQUIT && log != NULL) {
		log_with(log, log_ctx, head.s, frames, n);
	}

	if (sig == SIGQUIT) {
		struct sigaction sa = {0};
		sa.sa_handler = SIG_DFL;
		sigaction(SIGQUIT, &sa, NULL);
		sigset_t q;
		sigemptyset(&q);
		sigaddset(&q, SIGQUIT);
		pthread_sigmask(SIG_UNBLOCK, &q, NULL);
		raise(SIGQUIT);
		_exit(128 + SIGQUIT);
	}
	if (term >= 0) {
		static const char said[] = "qclone: stopped by an internal error; details in the error file (exit 4)\n";
		write_all(term, said, sizeof said - 1);
	}
	_exit(EXIT_INTERNAL);
}

void crash_install(void)
{
	tee_stderr();
	stack_t ss = {.ss_sp = alt_stack, .ss_size = sizeof alt_stack};
	sigaltstack(&ss, NULL);
	/* backtrace loads what it needs on its first call: not in the handler */
	void *warm[4];
	backtrace(warm, 4);
	struct sigaction sa = {0};
	sa.sa_sigaction = handler;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	sigemptyset(&sa.sa_mask);
	static const int sigs[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGQUIT};
	for (size_t i = 0; i < QC_LEN(sigs); i++)
		sigaction(sigs[i], &sa, NULL);
}
