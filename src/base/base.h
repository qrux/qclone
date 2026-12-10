/* base.h: what every qclone module shares: memory, strings, growable
 * arrays, errors, time, threads and their plumbing (a channel, a wait group,
 * a stop token), a hash map, and paths. See docs/c-conventions.md. */
#ifndef QCLONE_BASE_H
#define QCLONE_BASE_H

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#define QC_PRINTF(f, a) __attribute__((format(printf, f, a)))
#define QC_UNUSED __attribute__((unused))
/* Each argument is evaluated once, so QC_MAX(end, command()) runs command
 * once, as Go's max(end, command()) does. */
#define QC_CAT2_(a, b) a##b
#define QC_CAT_(a, b) QC_CAT2_(a, b)
#define QC_MINMAX_(a, b, op, n)                                                \
	({                                                                         \
		__auto_type QC_CAT_(qa_, n) = (a);                                     \
		__auto_type QC_CAT_(qb_, n) = (b);                                     \
		QC_CAT_(qa_, n) op QC_CAT_(qb_, n) ? QC_CAT_(qa_, n) : QC_CAT_(qb_, n); \
	})
#define QC_MIN(a, b) QC_MINMAX_(a, b, <, __COUNTER__)
#define QC_MAX(a, b) QC_MINMAX_(a, b, >, __COUNTER__)
#define QC_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* --- memory: out of memory is fatal (Go's runtime does the same) ------- */

void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);
char *xstrndup(const char *s, size_t n);
char *xasprintf(const char *fmt, ...) QC_PRINTF(1, 2);
char *xvasprintf(const char *fmt, va_list ap);
_Noreturn void qc_fatal(const char *fmt, ...) QC_PRINTF(1, 2);

/* --- growable arrays ---------------------------------------------------
 *   VEC(int) v = {0};  vec_push(&v, 3);  v.v[0], v.n;  vec_free(&v);      */

#define VEC(T)                                                               \
	struct {                                                                 \
		T *v;                                                                \
		size_t n, cap;                                                       \
	}
#define vec_reserve(a, want)                                                 \
	do {                                                                     \
		if ((want) > (a)->cap) {                                             \
			size_t nc_ = (a)->cap ? (a)->cap * 2 : 8;                        \
			while (nc_ < (want))                                             \
				nc_ *= 2;                                                    \
			(a)->v = xrealloc((a)->v, nc_ * sizeof(*(a)->v));                \
			(a)->cap = nc_;                                                  \
		}                                                                    \
	} while (0)
#define vec_push(a, x)                                                       \
	do {                                                                     \
		vec_reserve((a), (a)->n + 1);                                        \
		(a)->v[(a)->n++] = (x);                                              \
	} while (0)
#define vec_free(a)                                                          \
	do {                                                                     \
		free((a)->v);                                                        \
		(a)->v = NULL;                                                       \
		(a)->n = (a)->cap = 0;                                               \
	} while (0)

typedef VEC(char *) strvec; /* owns its strings */
void strvec_push(strvec *v, const char *s); /* copies s */
void strvec_free(strvec *v);
char *strvec_join(const strvec *v, const char *sep);

/* --- string builder ---------------------------------------------------- */

typedef struct {
	char *s; /* always NUL-terminated once anything is added */
	size_t n, cap;
} sbuf;

void sb_add(sbuf *b, const char *s);
void sb_addn(sbuf *b, const char *s, size_t n);
void sb_addc(sbuf *b, char c);
void sb_printf(sbuf *b, const char *fmt, ...) QC_PRINTF(2, 3);
void sb_vprintf(sbuf *b, const char *fmt, va_list ap);
const char *sb_str(sbuf *b); /* "" when empty */
char *sb_take(sbuf *b);      /* the string, now the caller's; b is empty */
void sb_reset(sbuf *b);
void sb_free(sbuf *b);

bool str_has_prefix(const char *s, const char *prefix);
bool str_has_suffix(const char *s, const char *suffix);

/* --- errors -------------------------------------------------------------
 * A function that can fail takes a qerr *err (NULL to ignore), returns -1 (or
 * NULL), and fills it. code is an errno (0 when the failure isn't a system
 * call's); msg reads like Go's: "open <path>: No such file or directory". */

typedef struct {
	int code;
	char msg[1024];
} qerr;

int qerr_set(qerr *e, int code, const char *fmt, ...) QC_PRINTF(3, 4);
/* An errno's text as Go prints it: strerror's, with the first letter
 * lowercased unless the second is a capital ("no such file or directory"). */
const char *errno_text(int code, char out[128]);
/* "<op> <path>: <errno_text(code)>", code saved; returns -1. */
int qerr_sys(qerr *e, int code, const char *op, const char *path);
/* Puts "<prefix>: " in front of the message; returns -1. */
int qerr_wrap(qerr *e, const char *fmt, ...) QC_PRINTF(2, 3);
void qerr_clear(qerr *e);

/* --- time ---------------------------------------------------------------
 * Durations and instants are int64 nanoseconds. Monotonic for intervals,
 * wall for what a person reads. */

#define NS_US 1000LL
#define NS_MS 1000000LL
#define NS_S 1000000000LL

int64_t mono_ns(void);
int64_t wall_ns(void);
void sleep_ns(int64_t ns);
/* 2026-10-19T21:30:00-07:00 (Go's time.RFC3339, local time). */
void fmt_rfc3339(char out[40], int64_t wall);
/* 20261019-213000 (local), the error file's default name stamp. */
void fmt_stamp(char out[20], int64_t wall);

/* --- threads ----------------------------------------------------------- */

typedef void *(*thread_fn)(void *);
pthread_t thread_start(thread_fn fn, void *arg); /* fatal if it can't */
/* Waits on c for at most ns; returns 0, or ETIMEDOUT. */
int cond_wait_ns(pthread_cond_t *c, pthread_mutex_t *m, int64_t ns);
/* macOS: run this thread at user-initiated QoS, which the scheduler places
 * on the performance cores (qclone v8 Behavior 4.2). No-op elsewhere. */
void thread_qos_user_initiated(void);

/* A wait group, as Go's sync.WaitGroup. */
typedef struct {
	pthread_mutex_t m;
	pthread_cond_t c;
	long n;
} waitgroup;
void wg_init(waitgroup *w);
void wg_add(waitgroup *w, long d);
void wg_done(waitgroup *w);
void wg_wait(waitgroup *w);
void wg_destroy(waitgroup *w);

/* A stop token, for Go's context cancellation: one writer cancels, any
 * number of threads check or sleep on it. */
typedef struct {
	atomic_bool stopped;
	pthread_mutex_t m;
	pthread_cond_t c;
} stoptok;
void stop_init(stoptok *s);
void stop_cancel(stoptok *s);
static inline bool stop_done(stoptok *s)
{
	return atomic_load_explicit(&s->stopped, memory_order_acquire);
}
/* Sleeps ns or until cancelled; returns true if cancelled. */
bool stop_sleep(stoptok *s, int64_t ns);
void stop_destroy(stoptok *s);

/* A channel of pointers, as a Go channel: cap 0 is treated as 1. Send blocks
 * while full; receive blocks while empty. After close, sends are refused
 * and receives drain what's left, then report closed. */
typedef struct chan chan;
chan *chan_new(size_t cap);
bool chan_send(chan *c, void *v);            /* false: closed */
bool chan_recv(chan *c, void **v);           /* false: closed and empty */
int chan_recv_ns(chan *c, void **v, int64_t ns); /* 1 got, 0 timed out, -1 closed and empty */
bool chan_try_send(chan *c, void *v);        /* false: full or closed */
bool chan_try_recv(chan *c, void **v);       /* false: empty */
void chan_close(chan *c);
size_t chan_len(chan *c);
void chan_free(chan *c); /* after every user is done */

/* --- hash map: 64-bit keys to pointers, open addressing ----------------- */

typedef struct {
	uint64_t *keys;
	void **vals;
	uint8_t *used; /* 0 empty, 1 live, 2 deleted */
	size_t n, dead, cap;
} u64map;
void u64map_init(u64map *m);
void *u64map_get(const u64map *m, uint64_t key, bool *found);
void u64map_put(u64map *m, uint64_t key, void *val);
bool u64map_del(u64map *m, uint64_t key);
void u64map_free(u64map *m);
/* Iterate: for (size_t i = 0; i < m.cap; i++) if (m.used[i] == 1) ... */

uint64_t hash_bytes(const void *p, size_t n); /* FNV-1a 64 */
static inline uint64_t hash_str(const char *s) { return hash_bytes(s, strlen(s)); }
static inline uint64_t hash_u64(uint64_t x)
{
	x ^= x >> 33;
	x *= 0xff51afd7ed558ccdULL;
	x ^= x >> 33;
	x *= 0xc4ceb9fe1a85ec53ULL;
	return x ^ (x >> 33);
}

/* --- paths, as Go's path/filepath on Unix ------------------------------- */

char *path_join(const char *a, const char *b); /* cleaned; "" when both are empty, as Go */
char *path_clean(const char *p);
char *path_base(const char *p);
char *path_dir(const char *p);
char *path_abs(const char *p, qerr *err);
bool path_is_abs(const char *p);

/* --- small I/O helpers ------------------------------------------------- */

/* write(2) all of it, retrying on EINTR and short writes. 0 or -1. */
int write_all(int fd, const void *p, size_t n);
int dprintf_all(int fd, const char *fmt, ...) QC_PRINTF(2, 3);
/* pread(2) up to n, retrying on EINTR; returns bytes (short only at EOF) or -1. */
ssize_t pread_full(int fd, void *p, size_t n, off_t off);

/* --- the open-files limit ------------------------------------------------ */

/* QC_FD_RESERVE is the descriptors kept back from any budget computed from
 * the limit: stdio, logs, the error file, attribute and directory work. */
#define QC_FD_RESERVE 64
/* fd_limit is the soft open-files limit now (RLIMIT_NOFILE), at most
 * INT_MAX; 256, macOS's default, if it can't be read. */
int fd_limit(void);
/* fd_limit_raise raises the soft limit as far as the system allows (the hard
 * limit, and on macOS kern.maxfilesperproc), once at startup; it returns the
 * limit after. A failure leaves the limit as it was. */
int fd_limit_raise(void);

#endif
