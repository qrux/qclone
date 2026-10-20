/* signals.c: Ctrl-C, SIGTERM and SIGHUP, the C stand-in for Go's os/signal.
 * The three are blocked in every thread from the start, and one thread waits
 * for them with sigwait, so no thread of the library's is ever interrupted
 * by one. A mode that handles them registers a handler (signal.Notify);
 * otherwise each acts as it would by default, killing qclone (or, if it was
 * ignored when qclone started, staying ignored), as in Go before Notify and
 * after signal.Stop. */
#include "cmd/qclone/qclone.h"

#include <signal.h>
#include <unistd.h>

static const int watched[] = {SIGINT, SIGTERM, SIGHUP};

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static void (*handler)(void *ctx, int n);
static void *handler_ctx;
static int count;
static bool ignored[3]; /* ignored when qclone started, in watched's order */
static sigset_t start_mask; /* the signal mask qclone started with */

/* die_by acts on sig as the default action would: the signal, unblocked in
 * this thread, kills the process. */
static void die_by(int sig)
{
	struct sigaction sa = {0};
	sa.sa_handler = SIG_DFL;
	sigaction(sig, &sa, NULL);
	sigset_t one;
	sigemptyset(&one);
	sigaddset(&one, sig);
	pthread_sigmask(SIG_UNBLOCK, &one, NULL);
	raise(sig);
	_exit(128 + sig); /* not reached */
}

static void *wait_thread(void *arg)
{
	(void)arg;
	sigset_t set;
	sigemptyset(&set);
	for (size_t i = 0; i < QC_LEN(watched); i++)
		sigaddset(&set, watched[i]);
	for (;;) {
		int sig = 0;
		if (sigwait(&set, &sig) != 0)
			continue;
		pthread_mutex_lock(&mu);
		if (handler == NULL) {
			bool ign = false;
			for (size_t i = 0; i < QC_LEN(watched); i++)
				if (watched[i] == sig)
					ign = ignored[i];
			pthread_mutex_unlock(&mu);
			if (!ign)
				die_by(sig);
			continue;
		}
		/* held while the handler runs, so signals_stop waits for it */
		handler(handler_ctx, ++count);
		pthread_mutex_unlock(&mu);
	}
	return NULL;
}

/* in_child gives a child process (smartctl, which copy mode runs) the
 * signals as qclone found them, as Go's children get them: not blocked, and
 * ignored only if they were ignored then. */
static void in_child(void)
{
	for (size_t i = 0; i < QC_LEN(watched); i++) {
		struct sigaction sa = {0};
		sa.sa_handler = ignored[i] ? SIG_IGN : SIG_DFL;
		sigaction(watched[i], &sa, NULL);
	}
	pthread_sigmask(SIG_SETMASK, &start_mask, NULL);
}

void signals_init(void)
{
	pthread_sigmask(SIG_SETMASK, NULL, &start_mask);
	pthread_atfork(NULL, NULL, in_child);
	sigset_t set;
	sigemptyset(&set);
	for (size_t i = 0; i < QC_LEN(watched); i++) {
		struct sigaction old;
		sigaction(watched[i], NULL, &old);
		ignored[i] = old.sa_handler == SIG_IGN;
		/* an ignored signal is dropped before sigwait sees it; Go's Notify
		 * un-ignores it too */
		struct sigaction sa = {0};
		sa.sa_handler = SIG_DFL;
		sigaction(watched[i], &sa, NULL);
		sigaddset(&set, watched[i]);
	}
	pthread_sigmask(SIG_BLOCK, &set, NULL);
	pthread_t t = thread_start(wait_thread, NULL);
	pthread_detach(t);
}

void signals_notify(void (*fn)(void *ctx, int n), void *ctx)
{
	pthread_mutex_lock(&mu);
	handler = fn;
	handler_ctx = ctx;
	count = 0;
	pthread_mutex_unlock(&mu);
}

void signals_stop(void)
{
	pthread_mutex_lock(&mu);
	handler = NULL;
	handler_ctx = NULL;
	pthread_mutex_unlock(&mu);
}
