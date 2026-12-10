/* se_darwin.m: se.h on macOS, from probe/touchid/touchid.m (qclone 9.1 W1).
 *
 * Two things the probe found (as-built qclone-9-built-r1, "What the probe
 * settled"):
 * - An enclave key has no export. Its wrapped form is the "toid" attribute
 *   of SecKeyCopyAttributes; no public constant names it.
 * - Reloading needs that blob twice: as SecKeyCreateWithData's data and as
 *   the "toid" attribute. Without the attribute the call succeeds and gives
 *   a different enclave key. So every reload compares public keys. */
#import <Foundation/Foundation.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>

#include "key/se.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static SecKeyAlgorithm alg(void) { return kSecKeyAlgorithmECIESEncryptionCofactorVariableIVX963SHA256AESGCM; }

static void wipe(void *p, size_t n)
{
	volatile uint8_t *v = p;
	while (n--)
		*v++ = 0;
}

static int fail(char why[128], int code, const char *what, CFErrorRef err)
{
	if (err != NULL) {
		NSError *e = (__bridge NSError *)err;
		snprintf(why, 128, "%s: %s %ld", what, e.domain.UTF8String, (long)e.code);
		CFRelease(err);
	} else {
		snprintf(why, 128, "%s", what);
	}
	return code;
}

static uint8_t *dup_bytes(CFDataRef d, size_t *n)
{
	*n = (size_t)CFDataGetLength(d);
	uint8_t *p = malloc(*n ? *n : 1);
	if (p == NULL)
		abort();
	memcpy(p, CFDataGetBytePtr(d), *n);
	return p;
}

/* pub_of is a key's public key, X9.63; NULL if it has none. */
static CFDataRef pub_of(SecKeyRef k)
{
	SecKeyRef pub = SecKeyCopyPublicKey(k);
	if (pub == NULL)
		return NULL;
	CFDataRef d = SecKeyCopyExternalRepresentation(pub, NULL);
	CFRelease(pub);
	return d;
}

int se_seal(const uint8_t key[32], se_sealed *out, char why[128])
{
	memset(out, 0, sizeof *out);
	why[0] = 0;
	@autoreleasepool {
		CFErrorRef err = NULL;
		SecAccessControlRef ac = SecAccessControlCreateWithFlags(
			kCFAllocatorDefault, kSecAttrAccessibleWhenUnlockedThisDeviceOnly,
			kSecAccessControlPrivateKeyUsage | kSecAccessControlUserPresence, &err);
		if (ac == NULL)
			return fail(why, SE_OTHER, "access control", err);
		NSDictionary *attrs = @{
			(id)kSecAttrKeyType : (id)kSecAttrKeyTypeECSECPrimeRandom,
			(id)kSecAttrKeySizeInBits : @256,
			(id)kSecAttrTokenID : (id)kSecAttrTokenIDSecureEnclave,
			(id)kSecPrivateKeyAttrs : @{
				(id)kSecAttrIsPermanent : @NO,
				(id)kSecAttrAccessControl : (__bridge id)ac,
			},
		};
		SecKeyRef priv = SecKeyCreateRandomKey((__bridge CFDictionaryRef)attrs, &err);
		CFRelease(ac);
		if (priv == NULL)
			return fail(why, SE_NO_ENCLAVE, "make the Secure Enclave key", err);
		NSDictionary *pattrs = CFBridgingRelease(SecKeyCopyAttributes(priv));
		NSData *toid = pattrs[@"toid"];
		CFDataRef pub = pub_of(priv);
		SecKeyRef pubk = SecKeyCopyPublicKey(priv);
		CFRelease(priv);
		if (toid == nil || pub == NULL || pubk == NULL) {
			if (pub)
				CFRelease(pub);
			if (pubk)
				CFRelease(pubk);
			return fail(why, SE_NO_ENCLAVE, "read the enclave key's wrapped form", NULL);
		}
		if (!SecKeyIsAlgorithmSupported(pubk, kSecKeyOperationTypeEncrypt, alg())) {
			CFRelease(pub);
			CFRelease(pubk);
			return fail(why, SE_OTHER, "the sealing algorithm isn't supported", NULL);
		}
		/* the 32 bytes are read where they are: no copy to wipe */
		CFDataRef plain = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, key, 32, kCFAllocatorNull);
		CFDataRef box = SecKeyCreateEncryptedData(pubk, alg(), plain, &err);
		CFRelease(plain);
		CFRelease(pubk);
		if (box == NULL) {
			CFRelease(pub);
			return fail(why, SE_OTHER, "seal", err);
		}
		out->toid = dup_bytes((__bridge CFDataRef)toid, &out->ntoid);
		out->pub = dup_bytes(pub, &out->npub);
		out->box = dup_bytes(box, &out->nbox);
		CFRelease(pub);
		CFRelease(box);
	}
	return SE_OK;
}

/* reload is the enclave key from s, checked against the stored public key;
 * ctx (may be nil) is the context its use will authenticate with. */
static int reload(const se_sealed *s, LAContext *ctx, SecKeyRef *out, char why[128])
{
	*out = NULL;
	NSData *toid = [NSData dataWithBytes:s->toid length:s->ntoid];
	NSMutableDictionary *load = [@{
		@"toid" : toid,
		(id)kSecAttrKeyType : (id)kSecAttrKeyTypeECSECPrimeRandom,
		(id)kSecAttrKeyClass : (id)kSecAttrKeyClassPrivate,
		(id)kSecAttrTokenID : (id)kSecAttrTokenIDSecureEnclave,
	} mutableCopy];
	if (ctx != nil)
		load[(id)kSecUseAuthenticationContext] = ctx;
	CFErrorRef err = NULL;
	SecKeyRef k = SecKeyCreateWithData((__bridge CFDataRef)toid, (__bridge CFDictionaryRef)load, &err);
	if (k == NULL)
		return fail(why, SE_NO_ENCLAVE, "this Mac's Secure Enclave won't load the key", err);
	CFDataRef pub = pub_of(k);
	bool same = pub != NULL && (size_t)CFDataGetLength(pub) == s->npub &&
	            memcmp(CFDataGetBytePtr(pub), s->pub, s->npub) == 0;
	if (pub)
		CFRelease(pub);
	if (!same) {
		CFRelease(k);
		return fail(why, SE_DAMAGED, "the enclave key that loaded isn't the one sealed to (another Mac's?)",
		            NULL);
	}
	*out = k;
	return SE_OK;
}

int se_check(const se_sealed *s, char why[128])
{
	why[0] = 0;
	int rc;
	@autoreleasepool {
		SecKeyRef k;
		rc = reload(s, nil, &k, why);
		if (rc == SE_OK)
			CFRelease(k);
	}
	return rc;
}

int se_open(const se_sealed *s, const char *reason, uint8_t key[32], char why[128])
{
	why[0] = 0;
	memset(key, 0, 32);
	int rc = SE_OK;
	@autoreleasepool {
		LAContext *ctx = [LAContext new];
		ctx.localizedReason = [NSString stringWithUTF8String:reason];
		NSError *lae = nil;
		if (![ctx canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication error:&lae]) {
			snprintf(why, 128, "can't ask for Touch ID: %s %ld", lae.domain.UTF8String, (long)lae.code);
			return SE_NO_SESSION;
		}
		SecKeyRef k;
		if ((rc = reload(s, ctx, &k, why)) != SE_OK)
			return rc;
		CFDataRef box = CFDataCreate(kCFAllocatorDefault, s->box, (CFIndex)s->nbox);
		CFErrorRef err = NULL;
		CFDataRef plain = SecKeyCreateDecryptedData(k, alg(), box, &err);
		CFRelease(box);
		CFRelease(k);
		if (plain == NULL) {
			NSError *e = (__bridge NSError *)err;
			bool canceled = e != nil && (([e.domain isEqualToString:LAErrorDomain] &&
			                              (e.code == LAErrorUserCancel || e.code == LAErrorSystemCancel ||
			                               e.code == LAErrorAppCancel || e.code == LAErrorAuthenticationFailed)) ||
			                             e.code == errSecUserCanceled || e.code == errSecAuthFailed);
			bool nosession = e != nil && [e.domain isEqualToString:LAErrorDomain] && e.code == LAErrorNotInteractive;
			return fail(why, canceled ? SE_CANCELED : nosession ? SE_NO_SESSION : SE_DAMAGED, "open", err);
		}
		if (CFDataGetLength(plain) == 32)
			memcpy(key, CFDataGetBytePtr(plain), 32);
		else
			rc = fail(why, SE_DAMAGED, "the box held something other than 32 bytes", NULL);
		/* The plaintext's own buffer is the framework's; wipe it before it
		 * goes back, as no API does. */
		wipe((void *)CFDataGetBytePtr(plain), (size_t)CFDataGetLength(plain));
		CFRelease(plain);
	}
	return rc;
}

void se_sealed_free(se_sealed *s)
{
	if (s == NULL)
		return;
	free(s->toid);
	free(s->pub);
	free(s->box);
	memset(s, 0, sizeof *s);
}
