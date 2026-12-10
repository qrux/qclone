/* key.h: the treeflow.ai-wide file key, 32 bytes (spec qclone-9.1 D8, D9,
 * W1, as Q re-ruled on December 10th, 2026): the key that hash records
 * (user.ai.treeflow.file.hmac-sha256) are made under, shared by every
 * treeflow.ai tool that holds it, and not Treeflow's master key.
 *
 * The key file is ~/.config/treeflow.ai/file-key.json (Q: it was
 * ~/.config/qclone/key.json until the key became treeflow.ai-wide), or
 * $TREEFLOW_FILE_KEY. qclone makes it (--make-key). It's shaped like Treeflow's unlock.json version 2 (Q,
 * question 2): { "v": 2, "made", "se", "yk", "recovery" }. "se" is the key
 * sealed to this Mac's Secure Enclave behind Touch ID (se.h), the everyday
 * way in. "recovery" holds ten codes (Q: yes, question 5; recovery.h), each
 * of which opens the key without the Secure Enclave. "yk" is null until the
 * YubiKey half is built (Q: later, question 4).
 *
 * The rules (W1): the 32 bytes never reach disk, a log, the error file, the
 * terminal or a report. They're made once by key_make, from the system's
 * secure random source, and opened once per run by key_open, which needs
 * Touch ID. A run that can't open the key is refused before it writes
 * anything (the refusals below).
 *
 * Tests (Q, question 7): a build with QCLONE_KEY_TEST_HOOK defined (the test
 * and race variants; never the release) has key_test_use, which hands the
 * run an in-memory key with no Touch ID and no file. The release binary has
 * no way to take a plaintext key. */
#ifndef QCLONE_KEY_KEY_H
#define QCLONE_KEY_KEY_H

#include "base/base.h"
#include "exit/exit.h"
#include "key/recovery.h"

#define KEY_LEN 32

/* The Touch ID sheet's reason. */
#define KEY_REASON "open qclone's hash key"

/* key_path is the key file's path: $TREEFLOW_FILE_KEY when set and not
 * empty, else $HOME/.config/treeflow.ai/file-key.json. NULL when neither can be had. The
 * caller frees it. */
char *key_path(void);

/* key_shown is a path for the terminal, with the home folder as ~. The
 * caller frees it. */
char *key_shown(const char *path);

/* key_make makes a new key and writes the key file at path, sealed to this
 * Mac's Secure Enclave and under ten new recovery codes, which it returns
 * in codes for the terminal (the caller wipes them). No Touch ID. It never
 * replaces a file (exit 12), and never makes the file's folder (exit 13
 * when it's missing). The file is written beside path, 0600, then linked
 * into place, so a reader never sees half of it. NULL, or why not. */
exit_refusal *key_make(const char *path, char codes[RECOVERY_CODES][RECOVERY_SHOWN]);

/* key_recover opens the key with a typed recovery code (no Touch ID), seals
 * it to this Mac's Secure Enclave again, and replaces the key file with one
 * that has the new seal and no longer has that code. The key itself is the
 * same, so records made under it stay good. Refusals: no key file (23), no
 * codes left or a code that isn't one of them (27), no Secure Enclave
 * (25), a file that can't be replaced (13). *left gets the codes left. */
exit_refusal *key_recover(const char *path, const char *typed, int *left);

/* key_show is what the key file holds, as lines for the terminal: when it
 * was made, and each way in. It doesn't open the key and needs no Touch ID;
 * it does check that this Mac's Secure Enclave still loads the sealed key.
 * NULL, or why not (exit 23, 27). */
exit_refusal *key_show(const char *path, strvec *lines);

/* key_open opens the key behind one Touch ID into out (zeroed on failure).
 * Refusals: no key file (23), Touch ID canceled (24), no Secure Enclave
 * (25), no session to ask in (26), a damaged file or another Mac's (27). The
 * caller wipes out with key_wipe when done. */
exit_refusal *key_open(const char *path, uint8_t out[KEY_LEN]);

/* key_wipe zeroes n bytes at p in a way the compiler keeps. */
void key_wipe(void *p, size_t n);

/* The file format, for key.c and the tests. */
typedef struct {
	int v;
	char made[40];
	uint8_t *toid, *pub, *box; /* se */
	size_t ntoid, npub, nbox;
	char alg[64];
	bool has_yk; /* a slot that isn't null */
	char rec_made[40];
	recovery_wrap codes[RECOVERY_CODES];
	size_t ncodes; /* 0: "recovery" is null */
} key_file;

/* key_file_parse reads a key file's text. 0, or -1 with why (128 bytes). */
int key_file_parse(const char *text, size_t n, key_file *out, char why[128]);
/* key_file_text is a key file's text, ending in a newline. */
char *key_file_text(const key_file *k);
void key_file_free(key_file *k); /* NULL-safe */

/* base64 (standard alphabet, padded), for the file. */
char *key_b64(const uint8_t *p, size_t n);
/* key_unb64 decodes s; NULL when s isn't padded standard base64. */
uint8_t *key_unb64(const char *s, size_t *n);

#ifdef QCLONE_KEY_TEST_HOOK
/* key_test_use makes key_open hand out k, with no file and no Touch ID,
 * until key_test_clear. Test builds only. */
void key_test_use(const uint8_t k[KEY_LEN]);
void key_test_clear(void);
#endif

#endif
