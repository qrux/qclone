/* keycmd.c: --make-key and --show-key (spec qclone-9.1 W1; the names and
 * what they do are Q's, question 3), and --recover-key (Q, question 9).
 * None needs Touch ID; --make-key and --show-key never open the key. All
 * print to the terminal only; with none, the exit status says how it went,
 * and the two that show or ask for codes refuse (exit 28). */
#include "cmd/qclone/qclone.h"

#include "key/key.h"

#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

static exit_refusal *no_args(const char *flag, size_t npos)
{
	if (npos == 0)
		return NULL;
	return exit_new(EXIT_USAGE, "--%s takes no arguments", flag);
}

static exit_refusal *where(char **path)
{
	*path = key_path();
	if (*path == NULL)
		return exit_new(EXIT_CREATE, "there's no home folder to keep the key file in (set HOME or TREEFLOW_FILE_KEY)");
	return NULL;
}

/* named adds the key file's path to a refusal, for the terminal. */
static exit_refusal *named(exit_refusal *r, const char *path)
{
	char *shown = key_shown(path), *q = quote(shown);
	exit_refusal_name(r, "the key file", q);
	free(q);
	free(shown);
	return r;
}

/* --make-key shows the recovery codes once, on the terminal, so with no
 * terminal it makes nothing (exit 28). */
int run_make_key(int term, size_t npos)
{
	exit_refusal *r = no_args("make-key", npos);
	if (r != NULL)
		return refuse(term, r);
	if (term < 0)
		return refuse(term, exit_new(EXIT_NOTERM,
		                             "--make-key shows its recovery codes on the terminal, and there's none"));
	char *path;
	if ((r = where(&path)) != NULL)
		return refuse(term, r);
	char codes[RECOVERY_CODES][RECOVERY_SHOWN];
	if ((r = key_make(path, codes)) != NULL) {
		int code = refuse(term, named(r, path));
		free(path);
		return code;
	}
	char *shown = key_shown(path);
	say(term, "qclone: made qclone's key and sealed it to this Mac's Secure Enclave\n");
	say(term, "  key file: %s\n", shown);
	say(term, "  Touch ID opens it, once per run that needs it.\n");
	say(term, "\n");
	say(term, "Recovery codes. Each opens the key once without this Mac: if it dies, these\n");
	say(term, "are the only way back to the key, and to every hash record made under it.\n");
	say(term, "They're shown this once and never again. Write them down and keep them apart\n");
	say(term, "from this Mac:\n\n");
	for (int i = 0; i < RECOVERY_CODES; i++)
		say(term, "  %2d  %s\n", i + 1, codes[i]);
	say(term, "\n");
	key_wipe(codes, sizeof codes);
	free(shown);
	free(path);
	return EXIT_OK;
}

int run_show_key(int term, size_t npos)
{
	exit_refusal *r = no_args("show-key", npos);
	if (r != NULL)
		return refuse(term, r);
	char *path;
	if ((r = where(&path)) != NULL)
		return refuse(term, r);
	strvec lines = {0};
	if ((r = key_show(path, &lines)) != NULL) {
		int code = refuse(term, named(r, path));
		free(path);
		return code;
	}
	for (size_t i = 0; i < lines.n; i++)
		say(term, "%s\n", lines.v[i]);
	strvec_free(&lines);
	free(path);
	return EXIT_OK;
}

/* ask reads one line from the terminal with echo off (a recovery code is a
 * secret). The caller wipes and frees it. NULL when nothing could be read. */
static char *ask(int term, const char *prompt)
{
	/* qclone's terminal descriptor is write-only (tty_open): reading needs
	 * its own */
	int in = open("/dev/tty", O_RDONLY | O_NOCTTY | O_CLOEXEC);
	if (in < 0)
		return NULL;
	/* echo off first, then the prompt: nothing typed after the prompt is
	 * flushed or shown */
	struct termios old, quiet;
	bool restore = tcgetattr(in, &old) == 0;
	if (restore) {
		quiet = old;
		quiet.c_lflag &= ~(tcflag_t)(ECHO | ECHONL);
		tcsetattr(in, TCSAFLUSH, &quiet);
	}
	say(term, "%s", prompt);
	char buf[256];
	size_t n = 0;
	bool got_line = false;
	while (n + 1 < sizeof buf) {
		char c;
		ssize_t r = read(in, &c, 1);
		if (r <= 0)
			break;
		if (c == '\n' || c == '\r') {
			got_line = true;
			break;
		}
		buf[n++] = c;
	}
	buf[n] = 0;
	if (restore)
		tcsetattr(in, TCSAFLUSH, &old);
	close(in);
	say(term, "\n");
	char *line = got_line || n > 0 ? xstrdup(buf) : NULL;
	key_wipe(buf, sizeof buf);
	return line;
}

int run_recover_key(int term, size_t npos)
{
	exit_refusal *r = no_args("recover-key", npos);
	if (r != NULL)
		return refuse(term, r);
	if (term < 0)
		return refuse(term, exit_new(EXIT_NOTERM, "--recover-key asks for a recovery code on the terminal, "
		                                          "and there's none"));
	char *path;
	if ((r = where(&path)) != NULL)
		return refuse(term, r);
	char *typed = ask(term, "qclone: type one recovery code (it isn't shown): ");
	if (typed == NULL) {
		free(path);
		return refuse(term, exit_new(EXIT_BADKEY, "no recovery code was typed"));
	}
	int left = 0;
	r = key_recover(path, typed, &left);
	key_wipe(typed, strlen(typed));
	free(typed);
	if (r != NULL) {
		int code = refuse(term, named(r, path));
		free(path);
		return code;
	}
	char *shown = key_shown(path);
	say(term, "qclone: opened qclone's key with that code and sealed it to this Mac's Secure Enclave\n");
	say(term, "  key file: %s\n", shown);
	say(term, "  That code is used up; %d left. The key is the same, so its records stay good.\n", left);
	free(shown);
	free(path);
	return EXIT_OK;
}
