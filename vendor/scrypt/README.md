# vendor/scrypt

scrypt's reference implementation, for qclone's recovery codes (qclone 9.1, W1).

- From `scrypt-1.3.3.tgz`, `https://www.tarsnap.com/scrypt/scrypt-1.3.3.tgz`, fetched December 9th, 2026.
  SHA-256 `1c2710517e998eaac2e97db11f092e37139e69886b21a1b2661f64e130215ae9`, the value in Tarsnap's signed
  `scrypt-sigs-1.3.3.asc` (the PGP signature itself wasn't checked: no Tarsnap key on this Mac).
- Copied unchanged: `crypto_scrypt-ref.c` (from `lib/crypto/`), `crypto_scrypt.h` (`lib-platform/crypto/`),
  `sysendian.h` (`libcperciva/util/`), `COPYRIGHT` (BSD 2-clause).
- `sha256.h` is qclone's, not Tarsnap's: it gives the reference file its one dependency, `PBKDF2_SHA256`, from
  Apple's CommonCrypto.

Checked against RFC 7914's test vectors in `tests/key/test_recovery.c`.
