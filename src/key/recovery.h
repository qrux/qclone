/* recovery.h: qclone's key's recovery codes (spec qclone-9.1 W1; Q's
 * questions 5 and 8). Ten codes, each able to open the key without the
 * Secure Enclave, so a dead Mac doesn't lose it.
 *
 * Like Treeflow's master key's: 25 characters of Crockford base32 (125
 * bits) in five groups of five, each stretched with scrypt (N 2^15, r 8,
 * p 1). Unlike Treeflow's, the box isn't AES-GCM, which macOS's C crypto
 * doesn't offer: it's AES-256-CTR then HMAC-SHA256 over it (encrypt then
 * MAC), both from Apple's CommonCrypto, with the 64 bytes from scrypt split
 * into the cipher key and the MAC key (Q, question 8: "Do whatever is
 * strong, but aligns with export controls, and also aligns with easiest
 * path to releasing apps"). scrypt is Tarsnap's reference, in
 * vendor/scrypt. Typing a code is forgiving: case, dashes and spaces don't
 * matter; O reads as 0, I and L as 1. */
#ifndef QCLONE_KEY_RECOVERY_H
#define QCLONE_KEY_RECOVERY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RECOVERY_CODES 10
#define RECOVERY_CHARS 25           /* a code, normalized */
#define RECOVERY_SHOWN 30           /* XXXXX-XXXXX-XXXXX-XXXXX-XXXXX and a NUL */
#define RECOVERY_SALT 16
#define RECOVERY_BOX (16 + 32 + 32) /* IV, the key under AES-256-CTR, HMAC-SHA256 */

/* The names key.json records. */
#define RECOVERY_KDF "scrypt-n32768-r8-p1"
#define RECOVERY_ALG "aes256ctr-hmacsha256"

/* One code's wrap of the key: its number (1 to 10, kept when others are
 * used up), its scrypt salt and its box. */
typedef struct {
	int id;
	uint8_t salt[RECOVERY_SALT];
	uint8_t box[RECOVERY_BOX];
} recovery_wrap;

/* recovery_make makes ten new codes (shown[i], for the terminal only) and
 * wraps key under each (out[i], ids 1 to 10). 0, or -1 when the random
 * source or the crypto fails. The caller wipes shown. */
int recovery_make(const uint8_t key[32], char shown[RECOVERY_CODES][RECOVERY_SHOWN],
                  recovery_wrap out[RECOVERY_CODES]);

/* recovery_normalize reads a typed code: 0 and out (26 bytes) the 25
 * characters, or -1 when it isn't one. */
int recovery_normalize(const char *typed, char out[RECOVERY_CHARS + 1]);

/* recovery_open opens w with a normalized code into key. 0, or -1 when the
 * code isn't w's (key is then zeroed). The MAC is checked first, in
 * constant time; nothing is decrypted under a wrong code. */
int recovery_open(const recovery_wrap *w, const char code[RECOVERY_CHARS + 1], uint8_t key[32]);

/* recovery_kdf is scrypt(code, salt, N 2^15, r 8, p 1) to 64 bytes, for the
 * tests. 0, or -1. */
int recovery_kdf(const char *code, const uint8_t salt[RECOVERY_SALT], uint8_t out[64]);

/* recovery_available says whether this build can make and open codes (a
 * Mac: CommonCrypto). */
bool recovery_available(void);

#ifdef QCLONE_KEY_TEST_HOOK
/* recovery_test_cost sets scrypt's N to 2^log2n for this process, so the
 * sanitized tests don't spend seconds per code. Test builds only; a file
 * made at another cost doesn't open in a release build. */
void recovery_test_cost(int log2n);
#endif

#endif
