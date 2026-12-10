/* touchid.m: a probe for qclone 9's key (spec qclone-9.1, W1), to see the
 * Touch ID prompt before any key code is built. It is not part of qclone.
 *
 * What it does, the way qclone's key would work:
 *   1. makes a Secure Enclave key (P-256, not saved in the keychain) whose
 *      private half needs user presence: Touch ID, or the login password
 *      when there's no sensor;
 *   2. seals 32 random bytes to it (ECIES, cofactor, variable IV, X9.63
 *      SHA-256, AES-GCM), which needs no Touch ID;
 *   3. reloads the enclave key from its wrapped bytes, as a run would from
 *      the key file, with one LAContext carrying the prompt's reason;
 *   4. opens the seal twice with that one context: the first open shows the
 *      Touch ID sheet, the second should not (one prompt per run).
 *
 * --seal-only stops after step 3: no prompt, nothing shown on screen.
 *
 * Nothing is written anywhere: the enclave key and the sealed bytes live
 * only in memory, and the 32 bytes are never printed (only "match" or
 * "differ"). Output is outcomes and error codes, no paths.
 *
 * Build and run: make touchid-probe (or SEAL_ONLY=1). */
#import <Foundation/Foundation.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Security/Security.h>
#include <stdio.h>
#include <string.h>

static int fail(const char *step, CFErrorRef err)
{
	if (err != NULL) {
		NSError *e = (__bridge NSError *)err;
		printf("FAIL %s: %s code %ld: %s\n", step, e.domain.UTF8String, (long)e.code,
		       e.localizedDescription.UTF8String);
		CFRelease(err);
	} else {
		printf("FAIL %s\n", step);
	}
	return 1;
}

static bool same(const uint8_t *a, const uint8_t *b, size_t n)
{
	uint8_t d = 0;
	for (size_t i = 0; i < n; i++)
		d |= a[i] ^ b[i];
	return d == 0;
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		bool seal_only = argc > 1 && strcmp(argv[1], "--seal-only") == 0;
		NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
		printf("touchid probe: macOS %ld.%ld.%ld, %s\n", (long)v.majorVersion, (long)v.minorVersion,
		       (long)v.patchVersion, seal_only ? "seal only (no prompt)" : "seal, then open twice");

		LAContext *probe = [LAContext new];
		NSError *bioErr = nil;
		BOOL bio = [probe canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:&bioErr];
		printf("biometrics available: %s%s\n", bio ? "yes" : "no",
		       bio ? "" : " (user presence falls back to the login password)");

		const SecKeyAlgorithm alg = kSecKeyAlgorithmECIESEncryptionCofactorVariableIVX963SHA256AESGCM;
		CFErrorRef err = NULL;

		/* 1. the enclave key */
		SecAccessControlRef ac = SecAccessControlCreateWithFlags(
			kCFAllocatorDefault, kSecAttrAccessibleWhenUnlockedThisDeviceOnly,
			kSecAccessControlPrivateKeyUsage | kSecAccessControlUserPresence, &err);
		if (ac == NULL)
			return fail("access control", err);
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
			return fail("make the Secure Enclave key", err);
		printf("ok   Secure Enclave key made (not saved)\n");

		/* 2. seal 32 random bytes to its public half */
		uint8_t secret[32];
		if (SecRandomCopyBytes(kSecRandomDefault, sizeof secret, secret) != errSecSuccess)
			return fail("random bytes", NULL);
		SecKeyRef pub = SecKeyCopyPublicKey(priv);
		if (pub == NULL || !SecKeyIsAlgorithmSupported(pub, kSecKeyOperationTypeEncrypt, alg))
			return fail("public key / algorithm", NULL);
		NSData *plain = [NSData dataWithBytes:secret length:sizeof secret];
		CFDataRef sealed = SecKeyCreateEncryptedData(pub, alg, (__bridge CFDataRef)plain, &err);
		CFRelease(pub);
		if (sealed == NULL)
			return fail("seal", err);
		printf("ok   sealed 32 bytes (%ld bytes sealed), no prompt\n", (long)CFDataGetLength(sealed));

		/* 3. reload the key from its wrapped bytes, as a run would */
		/* An enclave key has no external representation
		 * (SecKeyCopyExternalRepresentation: "export not implemented").
		 * Its wrapped form is the "toid" attribute, the token object id:
		 * the same blob CryptoKit calls dataRepresentation. There's no
		 * public constant for that name. Reloading needs it twice, as
		 * the data and as the "toid" attribute: without the attribute,
		 * SecKeyCreateWithData quietly gives a different enclave key. */
		NSDictionary *pattrs = CFBridgingRelease(SecKeyCopyAttributes(priv));
		NSData *toid = pattrs[@"toid"];
		SecKeyRef pub0 = SecKeyCopyPublicKey(priv);
		CFRelease(priv);
		if (toid == nil || pub0 == NULL)
			return fail("read the enclave key's wrapped bytes (toid)", NULL);
		CFDataRef wrapped = CFBridgingRetain(toid);
		printf("ok   enclave key's wrapped form is %ld bytes (useless off this Mac)\n",
		       (long)CFDataGetLength(wrapped));
		LAContext *ctx = [LAContext new];
		ctx.localizedReason = @"open qclone's hash key";
		NSDictionary *load = @{
			@"toid" : toid,
			(id)kSecAttrKeyType : (id)kSecAttrKeyTypeECSECPrimeRandom,
			(id)kSecAttrKeyClass : (id)kSecAttrKeyClassPrivate,
			(id)kSecAttrTokenID : (id)kSecAttrTokenIDSecureEnclave,
			(id)kSecUseAuthenticationContext : ctx,
		};
		SecKeyRef again = SecKeyCreateWithData(wrapped, (__bridge CFDictionaryRef)load, &err);
		CFRelease(wrapped);
		if (again == NULL)
			return fail("reload the enclave key", err);
		SecKeyRef pub1 = SecKeyCopyPublicKey(again);
		NSData *p0 = CFBridgingRelease(SecKeyCopyExternalRepresentation(pub0, NULL));
		NSData *p1 = pub1 ? CFBridgingRelease(SecKeyCopyExternalRepresentation(pub1, NULL)) : nil;
		CFRelease(pub0);
		if (pub1)
			CFRelease(pub1);
		if (p0 == nil || ![p0 isEqual:p1])
			return fail("reload the enclave key: a different key came back", NULL);
		printf("ok   enclave key reloaded (same public key), no prompt\n");

		if (seal_only) {
			CFRelease(again);
			CFRelease(sealed);
			memset(secret, 0, sizeof secret);
			printf("done: seal only; the Touch ID half is Q's to run (make touchid-probe)\n");
			return 0;
		}

		/* 4. open it twice with the one context */
		int rc = 0;
		for (int i = 1; i <= 2; i++) {
			printf("open %d: %s\n", i, i == 1 ? "the Touch ID sheet should appear now" : "no sheet should appear");
			fflush(stdout);
			NSDate *t0 = [NSDate date];
			CFDataRef out = SecKeyCreateDecryptedData(again, alg, sealed, &err);
			double secs = -[t0 timeIntervalSinceNow];
			if (out == NULL) {
				rc = fail(i == 1 ? "open 1" : "open 2", err);
				break;
			}
			bool ok = CFDataGetLength(out) == sizeof secret &&
			          same(CFDataGetBytePtr(out), secret, sizeof secret);
			printf("%s open %d: bytes %s (waited %.1f s: %s)\n", ok ? "ok  " : "FAIL", i, ok ? "match" : "differ",
			       secs, secs > 0.5 ? "a prompt was answered" : "no prompt");
			CFRelease(out);
			if (!ok)
				rc = 1;
		}
		CFRelease(again);
		CFRelease(sealed);
		memset(secret, 0, sizeof secret);
		printf("%s\n", rc == 0 ? "done: both opens matched" : "done: failed");
		return rc;
	}
}
