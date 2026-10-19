/* test_exit.c: exit has no Go tests; these check the refusal text, which
 * scripts and the docs rely on. */
#include "t.h"

#include "exit/exit.h"

TEST(new_refusal)
{
	exit_refusal *r = exit_new(EXIT_USAGE, "--%s takes one folder", "survey");
	CHECK_INT(r->code, 2);
	char *e = exit_refusal_error(r);
	CHECK_STR(e, "qclone: --survey takes one folder (exit 2)");
	free(e);
	exit_refusal_name(exit_refusal_name(r, "the folder given", "'/tmp/x'"), "root 2", "'/y'");
	CHECK_INT(r->paths.n, 2);
	CHECK_STR(r->paths.v[0], "qclone: the folder given is '/tmp/x'");
	CHECK_STR(r->paths.v[1], "qclone: root 2 is '/y'");
	exit_refusal_free(r);
}

TEST(block_refusal)
{
	exit_refusal *r = exit_block(EXIT_NESTED, "qclone: root 2 is inside root 1", "  pick one", NULL);
	CHECK_INT(r->code, EXIT_NESTED);
	char *e = exit_refusal_error(r);
	CHECK_STR(e, "qclone: root 2 is inside root 1\n  pick one (exit 14)");
	free(e);
	exit_refusal_free(r);
	CHECK_INT(EXIT_STOPPED, 130);
	CHECK_STR(EXIT_HELP_LINE, "qclone --help lists the exit codes");
}
