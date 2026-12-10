/* se.h: the Secure Enclave half of qclone's key (spec qclone-9.1 W1, D9):
 * seal 32 bytes to a new enclave key that needs user presence to use, check
 * that a stored wrapped enclave key still loads on this Mac, and open the
 * seal behind one Touch ID. The Objective-C is se_darwin.m (LAContext has
 * no C interface); se_other.c is the stub for every other platform, where
 * qclone has no key.
 *
 * Nothing here writes a file or prints: key.c does both. The 32 bytes go in
 * and come out through the caller's buffers only. */
#ifndef QCLONE_KEY_SE_H
#define QCLONE_KEY_SE_H

#include <stddef.h>
#include <stdint.h>

/* What a seal leaves: the enclave key's wrapped form (its "toid": useless
 * off this Mac), its public key (X9.63, 65 bytes), and the sealed box. Each
 * is malloc'd; se_sealed_free frees them. */
typedef struct {
	uint8_t *toid, *pub, *box;
	size_t ntoid, npub, nbox;
} se_sealed;

/* The outcomes. */
enum {
	SE_OK = 0,
	SE_NO_ENCLAVE = 1, /* no Secure Enclave, or it won't make or load the key */
	SE_NO_SESSION = 2, /* Touch ID (or the password) can't be asked for here */
	SE_CANCELED = 3,   /* Touch ID canceled, or failed */
	SE_DAMAGED = 4,    /* the stored parts don't fit together, or the box won't open */
	SE_OTHER = 5,      /* anything else; why says what */
};

/* The algorithm's name, as key.json records it. */
#define SE_ALG "ecies-p256-cofactor-varivx963-sha256-aesgcm"

/* se_seal makes a new enclave key (P-256, private-key usage plus user
 * presence, not saved in the keychain) and seals key[0..32) to it. No Touch
 * ID. why (128 bytes) gets a reason on failure. */
int se_seal(const uint8_t key[32], se_sealed *out, char why[128]);

/* se_check reloads the wrapped enclave key and checks its public key is the
 * stored one. No Touch ID: the private key isn't used. */
int se_check(const se_sealed *s, char why[128]);

/* se_open reloads the enclave key (the "toid" twice: as the data and as the
 * attribute, or a different key comes back), checks its public key against
 * the stored one, and opens the box into key[0..32) behind one Touch ID,
 * with reason shown on the sheet. On failure key is zeroed. */
int se_open(const se_sealed *s, const char *reason, uint8_t key[32], char why[128]);

void se_sealed_free(se_sealed *s); /* NULL-safe; leaves s zeroed */

#endif
