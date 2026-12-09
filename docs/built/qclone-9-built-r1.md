---
title: "qclone 9, as built (r1): W0 read; W1 stopped on Q's calls; a Touch ID probe"
date: 2026-12-09
spec: ~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
previous: ~/proj/qclone/docs/built/qclone-v8-built.html
handoff: ~/proj/qclone/docs/plan/qclone-9-next-session-r1.md
author: the Claude Code session of December 9th, 2026
---

# qclone 9, as built (r1)

December 9th, 2026. Built from the spec `qclone-9.1-safe-to-delete-and-hash-records.md`, which is frozen. This is a
partial build: **W0 is done, and W1 is stopped on Q's calls**, as the spec requires. No qclone source was changed.
W2 to W7 haven't started.

## Flags for Q and the spec writer

1. **The build is stopped at W1.** The spec says to build no key code until Q rules on calls 4 and 5. Two parts of
   call 4 are answered (below). Q is being asked the rest one question at a time, and question 3 of 7 is open.
2. **Every work item after W1 also waits on Q.** W2 needs calls 1, 2, 3, 6 and 8. W3 needs call 3 (and call 7 to
   change plain `--scan`). W4 needs calls 1 and 9. W5's case 18 needs calls 3 and 6. W7 is call 10. Call 3 has to be
   ruled before W2 or W3 ships.
3. **A probe was added at Q's request** (not in the spec): `make touchid-probe`. It shows that qclone's key can be
   opened from a plain C/Objective-C binary with macOS's own Touch ID sheet, once per run. Q ran it, and it passed.
4. **A trap for W1:** a reloaded Secure Enclave key quietly comes back as a *different* key unless its wrapped blob
   is also passed as the `toid` attribute (below, "The probe").
5. **The v8 as-built's paths are stale.** It names the repo `~/proj/qrux/qclone` and its install command
   `cd ~/proj/qrux/qclone && make install`. The repo is now `~/proj/qclone`; `~/proj/qrux/qclone` doesn't exist.
   The v8 as-built wasn't edited.
6. **One log has the home folder's name in its header.** The first probe run (mine) recorded the command with
   the absolute build path: `~/proj/qclone/_logs/touchid-probe-20261209T212804Z.log`, line 1. The target was
   fixed to record `build/touchid-probe`. The log is in `~/jorp`, which is read-only to Claude, so whether to remove
   it is Q's call.

## Q's calls: where each stands

| Call | Subject | State |
| --- | --- | --- |
| 1 | Flag names (record mode, report mode, source/backup marking, report outputs) | Not asked yet |
| 2 | The record's attribute name | Not asked yet |
| 3 | Records that travel (a, b or c) | Not asked yet; must be ruled before W2 or W3 ships |
| 4 | Where the key lives, its format, its commands | Partly answered (below) |
| 5 | The YubiKey half; recovery codes; where TouchCrypt lives | Not asked yet |
| 6 | The hash time | Not asked yet |
| 7 | Plain `--scan` trusting records | Not asked yet |
| 8 | noatime for the record mode | Not asked yet |
| 9 | The report format | Not asked yet |
| 10 | `queries/duplog/backed-up.jq` | Not asked yet; the file is left alone, uncommitted |
| 11 | v8.2's path key | Not relevant until v8.2 is built |

What Q answered for call 4:

- **Location (question 1 of 7).** Claude proposed `~/Library/Application Support/qclone/`. Q: "No—this is a CLI
  app. config should live in ~/.config/qclone, which I've just created." The key file will be
  `~/.config/qclone/key.json`. The folder Q made is mode 0755. qclone will create the file at 0600, and won't change
  the folder's mode.
- **Format (question 2 of 7).** Q said yes to: the shape of Treeflow's `unlock.json` version 2
  (`{ v, se, yk?, recovery? }`: the Secure Enclave seal required, the YubiKey wrap and recovery codes as optional
  slots, each holding the same 32 bytes), with the Secure Enclave wrap written in C inside qclone plus one small
  Objective-C file for `LAContext`. No separate helper binary, so the installed qclone stays self-contained.
- **Why the Objective-C file.** Q asked whether C gives the macOS Touch ID sheet. It does: the access-control flag
  on the enclave key makes macOS show it during the unwrap. But the prompt's reason text and one context for the
  whole run belong to `LAContext`, which is Objective-C. The C-only way to set the text, `kSecUseOperationPrompt`,
  has been deprecated since macOS 11.
- **Commands (question 3 of 7), open.** Proposed: `--make-key` (create the key and seal it to this Mac's Secure
  Enclave with no Touch ID; refuse to overwrite an existing key) and `--show-key` (show what wraps it, with no Touch
  ID and without opening it). Recovery waits on call 5.
- `QCLONE_KEY_FILE` as an override of the key file's path, so tests never touch `~/.config/qclone`. Proposed and
  not objected to, but not ruled explicitly.

## W0. Read first: done

Read: the v8 as-built, the 9.1 spec, the Makefile, `src/scan/report.c`, the kinds in `src/scan/walk.c`,
`src/cleanup/cleanup.h`, `src/exit/exit.h`, and section 6 of Treeflow's key as-built
(`~/jorp/treeflow/docs/spec/treeflow-tink-keys-built-r1.md`) with the `tf-keyseal` source it describes
(`~/proj/treeflow/src/treeflow/keyseal/Sources/tf-keyseal/main.swift`). The v7.3 and v6.2 specs weren't read in
full; the parts W2 to W4 depend on are listed in the handoff.

Confirmed in the source:

- `included()` in `src/scan/report.c` leaves out files that aren't `ST_DONE` (or `ST_UNIQUE` after a full walk),
  so unreadable and changed files are missing from the duplog, as D5 says.
- `src/scan/walk.c` (around line 290) only counts symlinks, FIFOs and sockets.
- Keyed BLAKE3 is already vendored: `blake3_hasher_init_keyed` in `vendor/qachunk/vendor/blake3/blake3.h`. No new
  dependency is needed for W2 or W3.
- No Secure Enclave, keychain or LocalAuthentication code is in `src/`.
- The exit table (`src/exit/exit.h`) leaves 5 to 9 and 23 to 129 free for new refusals.
- TouchCrypt isn't at `~/proj/touchcrypt`, `~/proj/qrux/touchcrypt`, `~/proj/*/touchcrypt` or `~/jorp/touchcrypt`.
  Treeflow's port (`tf-keyseal`) is the reference that exists.

## W1. The key: not built (stopped on calls 4 and 5)

No key code is in `src/`.

### The probe (Q asked for it)

- `probe/touchid/touchid.m` and the Makefile target `touchid-probe [SEAL_ONLY=1]`. It builds `build/touchid-probe`
  with `cc -fobjc-arc` and Foundation, Security and LocalAuthentication, then runs it under the project's log tool
  (runlog).
- What it does: it makes a P-256 Secure Enclave key in memory (not in the keychain) with private-key usage and user
  presence, and seals 32 random bytes to its public key with ECIES
  (`kSecKeyAlgorithmECIESEncryptionCofactorVariableIVX963SHA256AESGCM`). Then it reloads the enclave key from its
  wrapped form with one `LAContext` (reason "open qclone's hash key"), checks that the public key is the same, and
  opens the seal twice with that context. It writes nothing and never prints the 32 bytes.
- **My run, `SEAL_ONLY=1`** (no prompt possible): macOS 27.2.1, biometrics available. Key made, 113-byte seal, a
  427-byte wrapped form, reloaded with the same public key. Exit 0. Log:
  `~/proj/qclone/_logs/touchid-probe-20261209T212930Z.log`.
- **Q's run, the full probe:** open 1 matched after a 2.9 s wait (the Touch ID sheet, answered); open 2 matched
  in 0.0 s with no sheet. Exit 0. Log: `~/proj/qclone/_logs/touchid-probe-20261209T225040Z.log`. Only its last 12
  lines were read. runlog's `WARNING` there points at line 1, the repo-relative command `build/touchid-probe`, a
  false positive.
- **Not verified:** whether the sheet showed the reason text "open qclone's hash key" or macOS's generic wording.
  Only Q saw it.

### What the probe settled for W1

- **An enclave key has no export.** `SecKeyCopyExternalRepresentation` fails with OSStatus -4, "export not
  implemented". Its wrapped form is the key's `toid` attribute (the token object id, 427 bytes here): the blob
  CryptoKit calls `dataRepresentation`, and what Treeflow stores. No public constant names it, so the code uses the
  string `"toid"`.
- **Reloading needs the blob twice.** It's needed as `SecKeyCreateWithData`'s data *and* as the `"toid"` attribute.
  Without the attribute, the call succeeds and returns a different enclave key: its public key differs, ECDH gives a
  different secret, and every ECIES variant fails with "Failed to aes-gcm decrypt data (err -69)". The failure is
  loud, not wrong bytes, but the real code should compare public keys after reloading, as the probe does.
- **All four ECIES variants** (cofactor or standard, fixed or variable IV) open on a correctly reloaded key. This
  was checked with a key that has no user-presence flag, so no prompt was possible. The scratch programs aren't kept;
  the trap and its check are in the probe.
- **One prompt per run works** with one `LAContext` passed as `kSecUseAuthenticationContext` when reloading.

## W2 to W7: not started

They're blocked on Q's calls (Flag 2). W7: `queries/duplog/backed-up.jq` is untouched and uncommitted.

## Departures from the spec

- **The probe** (`probe/touchid/`, `make touchid-probe`) isn't in the spec. Q asked for it, to see the prompt
  before deciding on call 4. It has no key code for qclone and isn't linked into qclone.
- No other departures. No work item was built ahead of a call it depends on.

## Tests

- None of W5's cases were written: they test W2 to W4, which aren't built. The planted bugs (W5 case 17) weren't
  run, so whether the tests catch them isn't known yet.
- `make test` wasn't run: no qclone source changed.
- The probe runs are the only runs this session (above).

## Mistakes made

- **A path in a log.** The first version of the target recorded `$(B)/touchid-probe`, an absolute path that names
  the home folder, in the header of `touchid-probe-20261209T212804Z.log`. The Makefile's own header says recorded
  command lines use repo-relative paths. Fixed to `build/touchid-probe`. The old log is still there (Flag 6).
- **The wrong export call.** The first probe used `SecKeyCopyExternalRepresentation` on the enclave key, which
  isn't supported. Found on the seal-only run; fixed by reading `toid`.
- **A reload without `toid`.** In scratch tests, reloading without the attribute gave a different key. Caught
  before it reached the probe.
- **A no-op `sed` on the Makefile.** The `.PHONY` list spans two lines, so a one-line `sed` changed nothing, and an
  `Edit` was refused on a file not yet read. Fixed with `Edit` after reading. The Makefile kept mode 0644.
- **A location proposal Q overruled.** Claude proposed Application Support for a CLI's config; Q chose
  `~/.config/qclone`.

## Files this session touched

- New, uncommitted: `probe/touchid/touchid.m`.
- Changed, uncommitted: `Makefile` (the `touchid-probe` target, and its name in `.PHONY`).
- New: this as-built and the handoff, committed together.
- Not touched: `queries/duplog/backed-up.jq` (Q's call 10), the ignored error file in the repo root (from a real
  run; not opened), every spec, the v8 as-built.

## Handoff

The next session starts at W1 by asking Q question 3 of 7 (the key commands), then questions 4 to 7: the YubiKey
half, recovery codes, where TouchCrypt lives, and how tests get a key without Touch ID. Then it builds W1. After
that, it asks Q's calls 1, 2, 3, 6 and 8 before W2. Full details, rules and the reading order are in
`~/proj/qclone/docs/plan/qclone-9-next-session-r1.md`.
