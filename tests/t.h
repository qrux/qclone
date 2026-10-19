/* t.h: qclone's test framework, the C stand-in for Go's testing package.
 *
 * Each directory tests/<module>/ builds into one binary, build/tests/<module>,
 * from its .c files plus tests/t.c (which has main). In a test file:
 *
 *   #include "t.h"
 *   TEST(parses_sizes) {
 *       CHECK(parse("1K") == 1024, "1K gave %lld", parse("1K"));
 *       REQUIRE(fd >= 0, "open: %s", strerror(errno));   // stops this test
 *       const char *dir = t_tmpdir();                      // removed after
 *   }
 *
 * The binary runs every test in file order, each in its own child process
 * (a crash fails that test, not the run), and exits 1 if any failed. Run one
 * with -run <substring>, list them with -list, keep temp folders with -keep,
 * and -v prints each name as it runs. SKIP(...) skips the rest of a test. */
#ifndef QCLONE_T_H
#define QCLONE_T_H

#include "base/base.h"

typedef void (*t_fn)(void);
void t_register(const char *name, t_fn fn, const char *file, int line);

#define TEST(name)                                                              \
	static void test_##name(void);                                              \
	__attribute__((constructor)) static void t_reg_##name(void)                 \
	{                                                                           \
		t_register(#name, test_##name, __FILE__, __LINE__);                     \
	}                                                                           \
	static void test_##name(void)

void t_fail(const char *file, int line, const char *fmt, ...) QC_PRINTF(3, 4);
void t_failc(const char *file, int line, const char *what, const char *cond, const char *fmt, ...)
    QC_PRINTF(5, 6);
_Noreturn void t_stop(void);
_Noreturn void t_skip(const char *fmt, ...) QC_PRINTF(1, 2);
void t_logf(const char *fmt, ...) QC_PRINTF(1, 2);

#define CHECK(cond, ...)                                                        \
	do {                                                                        \
		if (!(cond))                                                            \
			t_failc(__FILE__, __LINE__, "CHECK", #cond, "" __VA_ARGS__);        \
	} while (0)
#define REQUIRE(cond, ...)                                                      \
	do {                                                                        \
		if (!(cond)) {                                                          \
			t_failc(__FILE__, __LINE__, "REQUIRE", #cond, "" __VA_ARGS__);      \
			t_stop();                                                           \
		}                                                                       \
	} while (0)
#define CHECK_STR(got, want)                                                    \
	do {                                                                        \
		const char *g_ = (got), *w_ = (want);                                   \
		if (g_ == NULL || w_ == NULL || strcmp(g_, w_) != 0)                    \
			t_fail(__FILE__, __LINE__, "%s\n  got:  \"%s\"\n  want: \"%s\"", #got, \
			       g_ ? g_ : "(null)", w_ ? w_ : "(null)");                     \
	} while (0)
#define CHECK_INT(got, want)                                                    \
	do {                                                                        \
		long long g_ = (long long)(got), w_ = (long long)(want);                \
		if (g_ != w_)                                                           \
			t_fail(__FILE__, __LINE__, "%s = %lld, want %lld", #got, g_, w_);   \
	} while (0)
#define SKIP(...) t_skip(__VA_ARGS__)

/* A fresh temporary folder for this test, removed when it ends (unless
 * -keep). The same folder for every call within one test. */
const char *t_tmpdir(void);
/* Writes a file (parents made), mode 0644. */
void t_write_file(const char *path, const void *data, size_t n);
/* Reads a whole file; NULL if it can't. *n gets its length. */
char *t_read_file(const char *path, size_t *n);
/* Runs argv with the given stdin text (NULL: /dev/null); captures stdout and
 * stderr; returns the exit status (128+signal if killed). */
int t_run(char *const argv[], const char *in, char **out, char **err);
/* The repo's root (from the build), for golden files and the like. */
const char *t_repo(void);
/* True when QCLONE_TEST_SHORT is set: tests that take long may cut down. */
bool t_short(void);

#endif
