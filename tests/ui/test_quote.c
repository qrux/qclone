/* test_quote.c: Go's quote_test.go. */
#include "fixtures.h"

#include <unistd.h>

TEST(shell_quote)
{
	struct {
		const char *in, *want;
	} cs[] = {
	    {"/Volumes/Photos", "'/Volumes/Photos'"},
	    {"/Users/q/it's", "'/Users/q/it'\\''s'"},
	    {"/a b/c", "'/a b/c'"},
	    {"/café", "'/café'"},
	    {"/x\x1b[31m", "$'/x\\x1b[31m'"},
	    {"/a\nb", "$'/a\\x0ab'"},
	    {"/bad\xfe", "$'/bad\\xfe'"},
	    {"/c1\xc2\x85", "$'/c1\\xc2\\x85'"},
	    {"/it's\t", "$'/it\\'s\\x09'"},
	    {"/back\\slash\x7f", "$'/back\\\\slash\\x7f'"},
	};
	for (size_t i = 0; i < QC_LEN(cs); i++) {
		char *got = ui_shell_quote(cs[i].in);
		CHECK_STR(got, cs[i].want);
		free(got);
	}
}

/* shell_quote_pastes checks that zsh and bash read each quoted form back as
 * the original bytes. */
TEST(shell_quote_pastes)
{
	const char *shells[] = {"/bin/bash", "/bin/zsh"};
	const char *ins[] = {"/a b", "/it's", "/x\x1b[0m", "/a\nb", "/bad\xfe\xff", "/c1\xc2\x85", "/b\\s'", "/café"};
	for (size_t k = 0; k < QC_LEN(shells); k++) {
		if (access(shells[k], X_OK) != 0) {
			t_logf("%s not found; skipped", shells[k]);
			continue;
		}
		for (size_t i = 0; i < QC_LEN(ins); i++) {
			char *q = ui_shell_quote(ins[i]);
			char *cmd = xasprintf("printf %%s %s", q);
			char *argv[] = {(char *)shells[k], "-c", cmd, NULL};
			char *out = NULL, *err = NULL;
			int rc = t_run(argv, NULL, &out, &err);
			REQUIRE(rc == 0, "%s: exit %d: %s", shells[k], rc, err ? err : "");
			CHECK(out != NULL && strcmp(out, ins[i]) == 0, "%s read %s back as %s", shells[k], q, out ? out : "(null)");
			free(out);
			free(err);
			free(cmd);
			free(q);
		}
	}
}
