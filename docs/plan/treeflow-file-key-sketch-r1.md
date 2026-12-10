---
title: "Sketch: one treeflow.ai-wide key for keyed file-hash records (r1)"
date: 2026-12-10
status: a sketch for Q to rule on; not a spec, no code
context: ~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md (D8, D9, W1); ~/proj/qclone/docs/built/qclone-9-built-r2.md
---

# Sketch: one treeflow.ai-wide key for keyed file-hash records (r1)

Q ruled on December 10th, 2026 (00:12): the shared hash record is **keyed with one treeflow.ai-wide key**:
"treeflow.ai tools share it, nothing else can read it, and there's a key to distribute and protect." Q: "Yep—this
needs to be it." The algorithm (keyed BLAKE3 or HMAC-SHA256) and the attribute name are still open.

## 1. What W1 already gives

qclone 9's W1 built nearly all of this, for qclone alone (as-built r2):

- A 32-byte key in a JSON file shaped like Treeflow's `unlock.json` v2: sealed to this Mac's Secure Enclave
  (Touch ID, one prompt per run), ten scrypt-stretched recovery codes, an empty YubiKey slot.
- `--make-key`, `--show-key`, `--recover-key`. `--recover-key` already re-seals the key to *whichever Mac it runs
  on*, so it is also how a second Mac gets the key.
- The Secure Enclave wrap needs **no keychain and no entitlement**: the enclave key isn't saved in the keychain;
  its wrapped form (`toid`) lives in the file. The probe and the tests ran it from an unsigned, ad-hoc binary. So
  any process on the Mac that can read the file can open it, behind its own Touch ID. That is what makes sharing
  easy.

## 2. Where the shared key lives, and how tools get it

**Recommended: one file, read by every tool, opened by each with its own Touch ID.**

- **The file:** `~/.config/treeflow.ai/file-key.json` (folder name and file name are Q's call), 0600, same format
  as W1's `key.json`. `$TREEFLOW_FILE_KEY` overrides the path, as `$QCLONE_KEY_FILE` does now.
- **qclone** (C): W1's `src/key/` with the path changed. Nothing else.
- **RevFS** (C): the same three files (`key.c`, `se_darwin.m`, `recovery.c`) and `vendor/scrypt`, shared rather
  than copied. Simplest: they move into **qachunk**, which both already vendor, or into a new small shared library.
  Copying them into RevFS would leave two copies to keep in step.
- **Treeflow** (Electron): `tf-keyseal open-many` already opens Treeflow's master and the store's keys behind one
  Touch ID per launch. Add the file key to that call, so Treeflow pays no extra prompt. `tf-keyseal` is Swift, so
  it needs only a reader for the format, not the C code.
- **Making it:** one tool owns `--make-key` (qclone's, renamed, or a tiny `treeflow-key` CLI). The others refuse
  with "no file key; make one with ...".
- **One prompt per run, per tool.** Each tool is its own process, so each asks once. No daemon or agent holds the
  key between runs. That would save prompts but would keep the key in memory long-term.

**Not recommended: the keychain with a shared access group.** Sharing a keychain item between tools needs every
tool signed with the same team ID and a `keychain-access-groups` entitlement. qclone, RevFS and the CLI tools are
ad-hoc builds, so this would force signing on all of them. It also brings back the per-rebuild password prompts
Treeflow got rid of (Treeflow as-built r1, section 6).

## 3. Other machines

- **Another Mac:** type one recovery code (`--recover-key`): the same key, sealed to that Mac. Each code works
  once, so ten codes cover ten moves. A command to make a fresh set of codes isn't built (Q, question 9).
- **Linux:** there's no Secure Enclave. The choices are the YubiKey slot (PIV 9d, as TouchCrypt and Treeflow do; Q
  put it off), a TPM-sealed slot, or the key under a passphrase. None is built. Until one is, Linux tools can't open
  the key and must treat every record as unverifiable (they read the file again).
- **TouchCrypt** (`~/proj/touchcrypt/src/se-crypt.swift`) is the reference for the YubiKey half when it comes.

## 4. One key, several purposes

Don't use the 32 bytes directly. Derive a subkey per purpose with HKDF-SHA256 (CommonCrypto has HMAC; HKDF is a
few lines on top), for example `info = "ai.treeflow file record v1"`. Then a later use of the same key (say, v8.2's
path key, call 11) can't collide with the records. It also gives a **key id**: the first 8 bytes of
HKDF(key, `"ai.treeflow key id"`). Each record carries it, so a tool can tell "made under another key" (W3's
rule: ignore it, read the file) from "damaged".

**Is it Treeflow's master key?** D9 said qclone gets its own key, not Treeflow's master. A file key separate from
the master keeps a leak of one from exposing the other. Recommended: separate. It's Q's call, because using the
master would save a file and a set of codes.

## 5. What D8 (and D9) would need to say

A proposed replacement, for whoever writes the next spec revision. The spec is frozen, and Claude Code doesn't
edit it:

> **D8. Hash records are keyed, under one treeflow.ai-wide file key.** Every treeflow.ai tool that hashes files
> (qclone, RevFS, Treeflow) reads and writes the same record, under the same key, so a record one tool wrote, another
> can trust. Without the key the value means nothing, so no one else can confirm that Q holds a given file or line
> files up across drives. The hash is [keyed BLAKE3 | HMAC-SHA256] of the file's whole contents, under a subkey
> derived from the file key for records. Each record carries the key's id. What it gives up: a key to distribute
> and protect. Losing it (no Mac, no codes, no YubiKey) makes every record useless and every file is read again.
>
> **D9. The file key** is 32 bytes in `~/.config/treeflow.ai/file-key.json`, sealed to each Mac's Secure Enclave
> behind Touch ID, with ten recovery codes; the YubiKey slot later. It isn't Treeflow's master key. Each tool opens
> it once per run.

D10 and D11 stand as written. Call 2 (the attribute name) and call 3 (records that travel) still need ruling.
Call 3 matters more now: with every tool trusting every record, a record copied onto a bad copy would vouch for it
in every tool, not just qclone. Option (a), binding the record to volume UUID, inode and size under the key, covers
that.

## 6. What changes in what's built

If Q takes this: W1's code moves (path, file name, flag names, perhaps into a shared library), and the format
stays. Nothing has been written to `~/.config/qclone` yet: Q hasn't run `make make-key`. So nothing on disk needs
migrating, as long as Q holds off on `make make-key` until this is settled.

## 7. Open, for Q

1. The algorithm: keyed BLAKE3 or HMAC-SHA256 (asked).
2. The attribute name (paused).
3. The file key's folder and file name, and which tool makes it.
4. Whether the shared key code lives in qachunk, in a new shared library, or is copied.
5. A separate file key, or Treeflow's master.
6. Call 3, records that travel.
