/* keyopen.c: Q's check of qclone's key on a real Mac (spec qclone-9.1 W1),
 * the one step the tests can't take: opening the key through the Secure
 * Enclave, which shows the Touch ID sheet. It isn't part of qclone.
 *
 * In a temporary folder of its own (never ~/.config/treeflow.ai), it makes a key
 * file with qclone's own code, opens the key with Touch ID (key_open), and
 * opens it again with recovery code 1, then says whether the two match.
 * Then it recovers with code 2 and opens the new seal with Touch ID again.
 * It prints outcomes only: no key, no code, no path. The folder and its
 * file are its own, and it removes them at the end.
 *
 * Build and run: make key-open-check. */
#include "key/key.h"
#include "key/recovery.h"

#include <stdio.h>
#include <unistd.h>

static void say(const char *s) { fputs(s, stdout), fflush(stdout); }

int main(void)
{
	char dir[] = "/tmp/qclone-keyopen-XXXXXX";
	if (mkdtemp(dir) == NULL) {
		say("FAIL a temporary folder\n");
		return 1;
	}
	char *path = path_join(dir, "key.json");
	int rc = 1;
	char codes[RECOVERY_CODES][RECOVERY_SHOWN];
	uint8_t by_touch[KEY_LEN], by_code[KEY_LEN], again[KEY_LEN];
	exit_refusal *r = key_make(path, codes);
	if (r != NULL) {
		printf("FAIL make: %s\n", r->lines.v[0]);
		goto out;
	}
	say("ok   key made, sealed, ten codes (not shown)\n");

	say("open 1: the Touch ID sheet should appear now\n");
	if ((r = key_open(path, by_touch)) != NULL) {
		printf("FAIL open 1: %s\n", r->lines.v[0]);
		goto out;
	}
	say("ok   opened with Touch ID\n");

	/* code 1, through the file: the same bytes? */
	{
		size_t n = 0;
		FILE *f = fopen(path, "r");
		char *text = xmalloc(1 << 16);
		if (f != NULL)
			n = fread(text, 1, (1 << 16) - 1, f), fclose(f);
		key_file k;
		char why[128], c[RECOVERY_CHARS + 1];
		bool ok = key_file_parse(text, n, &k, why) == 0 && recovery_normalize(codes[0], c) == 0 &&
		          recovery_open(&k.codes[0], c, by_code) == 0;
		key_wipe(c, sizeof c);
		key_file_free(&k);
		free(text);
		if (!ok) {
			say("FAIL code 1 didn't open the key file\n");
			goto out;
		}
		bool same = memcmp(by_touch, by_code, KEY_LEN) == 0;
		printf("%s Touch ID and code 1 open to %s\n", same ? "ok  " : "FAIL", same ? "the same key" : "different bytes");
		if (!same)
			goto out;
	}

	int left = 0;
	if ((r = key_recover(path, codes[1], &left)) != NULL) {
		printf("FAIL recover with code 2: %s\n", r->lines.v[0]);
		goto out;
	}
	printf("ok   recovered with code 2 and sealed again; %d codes left\n", left);
	say("open 2: the Touch ID sheet should appear again (a new enclave key)\n");
	if ((r = key_open(path, again)) != NULL) {
		printf("FAIL open 2: %s\n", r->lines.v[0]);
		goto out;
	}
	bool same = memcmp(by_touch, again, KEY_LEN) == 0;
	printf("%s after recovery, Touch ID opens to %s\n", same ? "ok  " : "FAIL", same ? "the same key" : "different bytes");
	rc = same ? 0 : 1;
out:
	key_wipe(codes, sizeof codes);
	key_wipe(by_touch, sizeof by_touch);
	key_wipe(by_code, sizeof by_code);
	key_wipe(again, sizeof again);
	exit_refusal_free(r);
	unlink(path);
	rmdir(dir);
	free(path);
	say(rc == 0 ? "done: all matched\n" : "done: failed\n");
	return rc;
}
