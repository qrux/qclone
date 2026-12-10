/* recovery.c: see recovery.h. */
#include "key/recovery.h"

#include "crypto_scrypt.h"

#include <stdio.h>
#include <string.h>

#ifdef __APPLE__
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#include <Security/SecRandom.h>
#endif

static const char alphabet[] = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"; /* Crockford base32 */

/* What the MAC covers before the box's own bytes: a label, so a box can't
 * be taken for anything else, and the code's number. */
#define MAC_LABEL "qclone key recovery v1"

static void wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n--)
		*v++ = 0;
}

bool recovery_available(void)
{
#ifdef __APPLE__
	return true;
#else
	return false;
#endif
}

#ifdef QCLONE_KEY_TEST_HOOK
static int log2n = 15;
void recovery_test_cost(int n) { log2n = n; }
#else
enum { log2n = 15 };
#endif

int recovery_kdf(const char *code, const uint8_t salt[RECOVERY_SALT], uint8_t out[64])
{
	return crypto_scrypt((const uint8_t *)code, strlen(code), salt, RECOVERY_SALT, 1ULL << log2n, 8, 1, out, 64) == 0
	           ? 0
	           : -1;
}

int recovery_normalize(const char *typed, char out[RECOVERY_CHARS + 1])
{
	size_t n = 0;
	for (const char *p = typed; *p; p++) {
		char c = *p;
		if (c == '-' || c == ' ' || c == '\t' || c == '\n' || c == '\r')
			continue;
		if (c >= 'a' && c <= 'z')
			c = (char)(c - 'a' + 'A');
		if (c == 'O')
			c = '0';
		if (c == 'I' || c == 'L')
			c = '1';
		if (strchr(alphabet, c) == NULL || c == 0 || n == RECOVERY_CHARS) {
			wipe(out, RECOVERY_CHARS + 1);
			return -1;
		}
		out[n++] = c;
	}
	out[n] = 0;
	if (n != RECOVERY_CHARS) {
		wipe(out, RECOVERY_CHARS + 1);
		return -1;
	}
	return 0;
}

#ifdef __APPLE__
static int random_bytes(void *p, size_t n) { return SecRandomCopyBytes(kSecRandomDefault, n, p) == errSecSuccess ? 0 : -1; }

/* ctr is AES-256-CTR, both ways. */
static int ctr(const uint8_t k[32], const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t n)
{
	CCCryptorRef c = NULL;
	if (CCCryptorCreateWithMode(kCCEncrypt, kCCModeCTR, kCCAlgorithmAES, ccNoPadding, iv, k, 32, NULL, 0, 0,
	                            kCCModeOptionCTR_BE, &c) != kCCSuccess)
		return -1;
	size_t moved = 0;
	CCCryptorStatus s = CCCryptorUpdate(c, in, n, out, n, &moved);
	CCCryptorRelease(c);
	return s == kCCSuccess && moved == n ? 0 : -1;
}

static void mac(const uint8_t k[32], int id, const uint8_t salt[RECOVERY_SALT], const uint8_t *ivct, uint8_t out[32])
{
	CCHmacContext h;
	uint8_t idb[4] = {(uint8_t)(id >> 24), (uint8_t)(id >> 16), (uint8_t)(id >> 8), (uint8_t)id};
	CCHmacInit(&h, kCCHmacAlgSHA256, k, 32);
	CCHmacUpdate(&h, MAC_LABEL, sizeof MAC_LABEL - 1);
	CCHmacUpdate(&h, idb, sizeof idb);
	CCHmacUpdate(&h, salt, RECOVERY_SALT);
	CCHmacUpdate(&h, ivct, 16 + 32);
	CCHmacFinal(&h, out);
	wipe(&h, sizeof h);
}

static int wrap(const uint8_t key[32], const char *code, int id, recovery_wrap *w)
{
	uint8_t dk[64];
	w->id = id;
	if (random_bytes(w->salt, sizeof w->salt) != 0 || random_bytes(w->box, 16) != 0 ||
	    recovery_kdf(code, w->salt, dk) != 0)
		return -1;
	int rc = ctr(dk, w->box, key, w->box + 16, 32);
	if (rc == 0)
		mac(dk + 32, id, w->salt, w->box, w->box + 48);
	wipe(dk, sizeof dk);
	return rc;
}

int recovery_make(const uint8_t key[32], char shown[RECOVERY_CODES][RECOVERY_SHOWN],
                  recovery_wrap out[RECOVERY_CODES])
{
	for (int i = 0; i < RECOVERY_CODES; i++) {
		/* 25 characters of 5 bits from 16 random bytes (the top 125 bits) */
		uint8_t r[16];
		char code[RECOVERY_CHARS + 1];
		if (random_bytes(r, sizeof r) != 0)
			goto fail;
		for (int c = 0; c < RECOVERY_CHARS; c++) {
			int bit = c * 5, v = 0;
			for (int b = 0; b < 5; b++, bit++)
				v = v << 1 | (r[bit / 8] >> (7 - bit % 8) & 1);
			code[c] = alphabet[v];
		}
		code[RECOVERY_CHARS] = 0;
		wipe(r, sizeof r);
		snprintf(shown[i], RECOVERY_SHOWN, "%.5s-%.5s-%.5s-%.5s-%.5s", code, code + 5, code + 10, code + 15,
		         code + 20);
		int rc = wrap(key, code, i + 1, &out[i]);
		wipe(code, sizeof code);
		if (rc != 0)
			goto fail;
	}
	return 0;
fail:
	wipe(shown, sizeof(char[RECOVERY_CODES][RECOVERY_SHOWN]));
	wipe(out, sizeof(recovery_wrap[RECOVERY_CODES]));
	return -1;
}

int recovery_open(const recovery_wrap *w, const char code[RECOVERY_CHARS + 1], uint8_t key[32])
{
	memset(key, 0, 32);
	uint8_t dk[64], tag[32];
	if (recovery_kdf(code, w->salt, dk) != 0)
		return -1;
	mac(dk + 32, w->id, w->salt, w->box, tag);
	uint8_t d = 0;
	for (int i = 0; i < 32; i++)
		d |= tag[i] ^ w->box[48 + i];
	int rc = -1;
	if (d == 0)
		rc = ctr(dk, w->box, w->box + 16, key, 32);
	if (rc != 0)
		wipe(key, 32);
	wipe(dk, sizeof dk);
	wipe(tag, sizeof tag);
	return rc;
}
#else
int recovery_make(const uint8_t key[32], char shown[RECOVERY_CODES][RECOVERY_SHOWN],
                  recovery_wrap out[RECOVERY_CODES])
{
	(void)key, (void)shown, (void)out;
	return -1;
}

int recovery_open(const recovery_wrap *w, const char code[RECOVERY_CHARS + 1], uint8_t key[32])
{
	(void)w, (void)code;
	memset(key, 0, 32);
	return -1;
}
#endif
