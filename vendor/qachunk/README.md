# qachunk

The one content-defined chunker and the one chunk hash that RevFS and qclone
both link (RevFS v6.1 W4, D88; qclone v8 Behavior 8). Two implementations
that must agree byte for byte are not allowed, so there is this one.

- **Chunking: Chk-PHTE** (Truong, Merz, Scarlata, Günther and Paterson,
  "Breaking and Fixing Content-Defined Chunking", CCS 2025, ePrint
  2025/558): a rolling universal hash over the last 64 bytes, AES-128 on its
  64-bit digest at every position, a cut where the low bits of the
  ciphertext are zero. Chunk lengths leak nothing usable about the key.
- **Two universal hashes behind one call** until Q picks one (RevFS v6.1
  Q17): Goldilocks (the paper's polynomial hash over GF(2^64 − 2^32 + 1)) and
  Toeplitz (an LFSR Toeplitz hash with a secret table). Goldilocks is the
  default until then.
- **Chunk names: BLAKE3-256**, the official C library 1.8.7 with NEON,
  unmodified, in `vendor/blake3`.
- **Cuts identical to Borg 2.0's** goldilocks-aes and toeplitz-aes chunkers
  (borgbackup 2.0.0b25): the key derivation, the AES block, the cut test and
  the framing all follow Borg's, and `make borg-check` diffs the two.

## Using it

```c
#include <qachunk.h>

uint8_t key[QAC_KEY_BYTES];             /* RevFS: the scope's chunker key */
qac_random_key(key);                    /* qclone: fresh per run, never written */
qac_key *k = qac_key_new(QAC_GOLDILOCKS, key, QAC_KERNEL_AUTO);
qac_params p = qac_params_default();    /* 16 KiB min, 256 KiB max, ~64 KiB mean */

qac_chunker c;
qac_chunker_init(&c, k, &p);            /* one per file being chunked */
/* for each buffer b[0..n) of the file, in order: */
size_t off = 0;
ptrdiff_t r;
int how;
while ((r = qac_next(&c, b + off, n - off, &how)) >= 0) {
	off += r;                           /* a chunk ends here; the next one starts at b[off] */
}
/* at end of file: qac_pending(&c) > 0 is the last chunk */

uint8_t name[QAC_NAME_BYTES];
qac_name(chunk, len, name);             /* BLAKE3-256 */
qac_key_free(k);                        /* wipes */
```

A `qac_key` is immutable once made, so any number of threads can share one;
each thread keeps its own `qac_chunker` per file. The full API, with the
exact cut rules, is in `include/qachunk.h`. `qac_padded_len` is padding's
separate call (RevFS v6.1 W4); Q18 is open, so it returns the length
unchanged for now. qclone never pads.

## Building it into RevFS or qclone

```bash
make -C ~/proj/qrux/qachunk lib O=/path/to/your/build/qachunk
```

That writes `O/libqachunk.a` and `O/include/qachunk.h` and `O/include/blake3.h`.
Add `-I O/include` and link `O/libqachunk.a`. `lib` is quiet and unlogged so
it can run inside the consumer's own logged build.

## The shared vectors

`tests/vectors/chunks.txt`: fixed keys and fixed inputs, with every chunk's
end offset and BLAKE3 name under both hashes and the default parameters.
`test_qachunk --vectors tests/vectors/chunks.txt` compares a build against
it; RevFS and qclone each run it through their own build, so any drift
between builds fails loudly. `make vectors` rewrites it, only when the cuts
are meant to change.

## Targets

Run `make` for the list: `build`, `test`, `bench`, `vectors`, `borg-check`,
`linux-check`, and `lib` for consumers.
