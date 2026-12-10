/* sha256.h: qclone's, not Tarsnap's. crypto_scrypt-ref.c needs only
 * PBKDF2_SHA256 from libcperciva's sha256.h; on macOS this one gives it
 * from Apple's CommonCrypto, so no SHA-256 or HMAC code is vendored.
 *
 * Off macOS qclone has no key (src/key/se_other.c), so scrypt is never
 * reached there; this aborts if it ever is. */
#ifndef QCLONE_SCRYPT_SHA256_SHIM_H
#define QCLONE_SCRYPT_SHA256_SHIM_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef __APPLE__
#include <CommonCrypto/CommonCryptoError.h>
#include <CommonCrypto/CommonKeyDerivation.h>
#endif

static inline void PBKDF2_SHA256(const uint8_t *passwd, size_t passwdlen, const uint8_t *salt, size_t saltlen,
                                 uint64_t c, uint8_t *buf, size_t dkLen)
{
#ifdef __APPLE__
	if (CCKeyDerivationPBKDF(kCCPBKDF2, (const char *)passwd, passwdlen, salt, saltlen, kCCPRFHmacAlgSHA256,
	                         (unsigned)c, buf, dkLen) != kCCSuccess)
		abort();
#else
	(void)passwd, (void)passwdlen, (void)salt, (void)saltlen, (void)c, (void)buf, (void)dkLen;
	abort();
#endif
}

#endif
