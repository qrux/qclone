/* test_errlog.c: errlog has no Go tests; these check the file's shape, which
 * other modules and the docs rely on. */
#include "t.h"

#include "errlog/errlog.h"

#include <fcntl.h>
#include <unistd.h>

static int lines(const char *s)
{
	int n = 0;
	for (; *s; s++)
		n += *s == '\n';
	return n;
}

TEST(created_only_at_first_error)
{
	char *p = path_join(t_tmpdir(), "e.txt");
	char *args[] = {"--buffer", "1G", "src", "dst"};
	errlog *l = errlog_new(p, args, QC_LEN(args), wall_ns());
	CHECK(!errlog_written(l), "written before anything was logged");
	CHECK(access(p, F_OK) != 0, "file made before the first error");
	errlog_note(l, "read", "a/b", "slow");
	CHECK(errlog_written(l), "a note didn't create the file");
	CHECK_INT(errlog_count(l), 0);
	errlog_log(l, "read", "a/c", "Input/output error");
	errlog_log(l, "write", "a/d", "No space left on device");
	CHECK_INT(errlog_count(l), 2);
	char *last = errlog_last(l);
	CHECK_STR(last, "write a/d: No space left on device");
	free(last);
	errlog_close(l);
	CHECK(errlog_written(l), "closed file not reported written");
	char *text = t_read_file(p, NULL);
	REQUIRE(text != NULL);
	CHECK(str_has_prefix(text, "# qclone errors\n# started "), "%s", text);
	CHECK(strstr(text, "\n# command: qclone --buffer 1G src dst\n") != NULL, "%s", text);
	CHECK(strstr(text, "  read   a/b: note: slow\n") != NULL, "%s", text);
	CHECK(strstr(text, "  read   a/c: Input/output error\n") != NULL, "%s", text);
	CHECK(strstr(text, "  write  a/d: No space left on device\n") != NULL, "%s", text);
	CHECK(strstr(text, "# stopped ") != NULL && str_has_suffix(text, ", 2 errors\n"), "%s", text);
	CHECK_INT(lines(text), 7);
	free(text);
	CHECK(!errlog_write_err(l, NULL), "write error reported");
	errlog_free(l);
	free(p);
}

TEST(clean_run_leaves_nothing)
{
	char *p = path_join(t_tmpdir(), "e.txt");
	errlog *l = errlog_new(p, NULL, 0, wall_ns());
	errlog_close(l);
	CHECK(access(p, F_OK) != 0, "a clean run left a file");
	CHECK(!errlog_written(l));
	errlog_log(l, "read", "x", "after close");
	CHECK(access(p, F_OK) != 0, "logging after close made the file");
	errlog_free(l);
	free(p);
}

TEST(default_path)
{
	char *p = errlog_default_path(wall_ns());
	CHECK(strlen(p) == strlen("20261019-213000-qclone-errors.txt") && str_has_suffix(p, "-qclone-errors.txt"),
	      "%s", p);
	free(p);
}

static int opened;

static int my_open(const char *path, void *ctx, qerr *err)
{
	opened++;
	CHECK_STR((const char *)ctx, "ctx");
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
	if (fd < 0)
		qerr_sys(err, errno, "create", path);
	return fd;
}

TEST(opener_and_open_now)
{
	char *p = path_join(t_tmpdir(), "e.txt");
	errlog *l = errlog_new(p, NULL, 0, wall_ns());
	errlog_set_opener(l, my_open, "ctx");
	qerr err;
	int fd = errlog_open_now(l, &err);
	REQUIRE(fd >= 0, "%s", err.msg);
	CHECK_INT(errlog_open_now(l, &err), fd);
	errlog_log(l, "read", "x", "boom");
	CHECK_INT(opened, 1);
	errlog_close(l);
	char *text = t_read_file(p, NULL);
	CHECK(str_has_prefix(text, "# qclone errors\n") && strstr(text, "\n# command: qclone \n") != NULL, "%s",
	      text);
	free(text);
	errlog_free(l);
	/* The opener refuses an existing file: the error is kept. */
	l = errlog_new(p, NULL, 0, wall_ns());
	errlog_set_opener(l, my_open, "ctx");
	errlog_log(l, "read", "x", "boom");
	CHECK(!errlog_written(l));
	REQUIRE(errlog_write_err(l, &err), "no write error");
	CHECK_INT(err.code, EEXIST);
	CHECK(str_has_prefix(err.msg, "create "), "%s", err.msg);
	CHECK_INT(errlog_count(l), 1);
	errlog_free(l);
	free(p);
}

static void *logger(void *arg)
{
	errlog *l = arg;
	for (int i = 0; i < 200; i++)
		errlog_log(l, "read", "f", "Input/output error");
	return NULL;
}

/* Logging from several threads at once loses nothing (the C stand-in for
 * running under Go's race detector). */
TEST(concurrent)
{
	char *p = path_join(t_tmpdir(), "e.txt");
	errlog *l = errlog_new(p, NULL, 0, wall_ns());
	pthread_t t[4];
	for (int i = 0; i < 4; i++)
		t[i] = thread_start(logger, l);
	for (int i = 0; i < 4; i++)
		pthread_join(t[i], NULL);
	CHECK_INT(errlog_count(l), 800);
	errlog_close(l);
	char *text = t_read_file(p, NULL);
	CHECK_INT(lines(text), 3 + 800 + 1);
	free(text);
	errlog_free(l);
	free(p);
}
