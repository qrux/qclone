---
title: "qclone 9: handoff for the next session (r1)"
date: 2026-12-09
spec: ~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
as_built: ~/proj/qclone/docs/built/qclone-9-built-r1.md
replaces: none (the first handoff for qclone 9)
---

# qclone 9: handoff for the next session (r1)

## 1. Status in one paragraph

qclone 9 (spec 9.1: safe-to-delete reports and keyed hash records) is at W1. W0 (reading) is done. W1 (qclone's
own 32-byte key, sealed to the Secure Enclave behind Touch ID) is stopped on Q's calls 4 and 5. Two parts of call 4
are answered: the key file is `~/.config/qclone/key.json`, shaped like Treeflow's `unlock.json` version 2, with
the Secure Enclave wrap in C plus one small Objective-C file inside qclone. Question 3 of 7, the key commands, is
open. No qclone source has changed since v8 (HEAD `0e0d21d` before this handoff's commit). A probe, `make
touchid-probe`, was added at Q's request and passed on Q's Mac (one Touch ID sheet, then none). It's uncommitted.
W2 to W7 haven't started.

## 2. Read first, in this order

The spec, frozen, read-only. Build only from it; v8.1 and v8.2 are unbuilt drafts, so build nothing from them:
```text
~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
```
This build's as-built: what's answered, the probe's findings, mistakes made:
```text
~/proj/qclone/docs/built/qclone-9-built-r1.md
```
The v8 as-built, for what's built and how it's tested (its repo paths, `~/proj/qrux/qclone`, are stale):
```text
~/proj/qclone/docs/built/qclone-v8-built.html
```
The probe, the working pattern for W1's Secure Enclave code (the `toid` reload, one `LAContext` per run):
```text
~/proj/qclone/probe/touchid/touchid.m
```
Treeflow's key as-built, section 6, the pattern D9 follows (`unlock.json` v2, YubiKey, recovery codes):
```text
~/jorp/treeflow/docs/spec/treeflow-tink-keys-built-r1.md
```
Treeflow's `tf-keyseal`, the Swift that does what W1 needs (seal, open, `open-many`, YubiKey):
```text
~/proj/treeflow/src/treeflow/keyseal/Sources/tf-keyseal/main.swift
```
Before W2 to W4: v7.3, for the scan's rules (read-only, noatime, outputs refused inside folders, stops,
`--remove-revfs-xattrs`):
```text
~/jorp/qclone/docs/spec/qclone-v7.3.html
```
Before W2: v6.2, for how copy mode copies extended attributes:
```text
~/jorp/qclone/docs/spec/qclone-v6.2.html
```

## 3. Where the repo stands

- Repo: `~/proj/qclone`, branch `main`, remote `origin` (github qrux/qclone). One tag, `v0.1.0`. No worktrees.
- HEAD: the commit that adds this handoff and the as-built, on top of `0e0d21d`.
- Uncommitted, this session's: `probe/touchid/touchid.m` (new) and `Makefile` (the `touchid-probe` target). Q
  hasn't asked for them to be committed.
- Uncommitted, not this session's: `queries/duplog/backed-up.jq`. Leave it alone; it's Q's call 10.
- Ignored, in the repo root: `20261020-102159-qclone-errors.txt`, an error file from a real run. It may hold Q's
  paths. Never open it.
- Outside the repo: `~/.config/qclone/` (empty, mode 0755, made by Q). Logs are in `~/proj/qclone/_logs`, a link
  to `~/jorp/qclone/logs`; one of them, `touchid-probe-20261209T212804Z.log`, names the home folder in line 1
  (the as-built's Flag 6). Nothing is installed.
- The project's log tool is `runlog` (`.treeflow/project-type`: `log=runlog`).

## 4. How Q works this build

From Q's instructions for this build, as given:

- "Work in ~/proj/qclone. There is no START_HERE.md or BUILD.md there; use the Makefile's targets, read the v8
  as-built (docs/built/qclone-v8-built.html) first, and ask Q before any install, release or signing target."
- "Do the work items W0 to W7 in order. The decisions are settled. Don't build the candidates. Don't decide Q's open
  calls: where a work item depends on one (W1 waits on calls 4 and 5; W2 and W3 can't ship before call 3), stop and
  ask Q."
- "No timed runs. Untimed tests are yours to run, in temporary folders the tests create. Never touch /Volumes, and
  never read Q's data."
- "Stop and ask Q when access or permissions look wrong, when a step can't be done as written, or when the spec
  leaves something open that has real consequences. Don't work around it."
- "Report in a new as-built ... never overwriting one: departures from the spec with reasons, the untimed tests
  including whether the planted bugs were caught, and mistakes made. End it with a short handoff for the next
  session. Commit only when Q asks."
- "American English."

From Q's standing rules (his CLAUDE.md files), the ones that come up here:

- Call him Q. Never write his name into anything stored.
- **Questions: plain text in the chat, never a picker or AskUserQuestion. Exactly one question per message,
  numbered ("Question 3 of 7").** Phrase each so a yes or a no can only mean one thing.
- Every command Q runs is a make target logged by the project's tool (runlog), with output still shown live. Hand it
  over in a fenced `bash` block, put every file path in its own labeled fence, and end the reply with the look prompt
  (`# &emsp;--==[ Run...then `kk`... ]==--`). When Q says `kk`, use the kk skill: read the log's last 12 lines
  first, and if the footer says `WARNING`, don't read the body without asking.
- GUI test windows never take over Q's screen. Anything that pops a dialog (Touch ID) is Q's to run.
- Keep each edited file's mode. Work on `main`: no branches, no worktrees. Never push unless asked.
- Installs are self-contained copies, never links into the repo; `make install` is Q's to run.
- Never touch `/Volumes` or any external volume. Never hard-delete Q's files. `~/jorp` is read-only.
- Something broken: say so at once, in one plain sentence, and ask before fixing.

## 5. What's next

1. **Ask question 3 of 7 (call 4, commands):** `--make-key` and `--show-key`? (Section 6.)
2. Ask questions 4 to 7, one at a time (section 6).
3. **Build W1** to the answers:
   - The key: 32 bytes from `SecRandomCopyBytes` (or `arc4random_buf`), sealed by ECIES to a P-256 enclave key
     (private-key usage + user presence, not in the keychain), as the probe does. Store the enclave key's `toid`
     blob and the sealed box, base64, in `key.json`'s `se` slot; write it beside the target and rename over it,
     0600.
   - Opening: reload with the blob as data *and* as `"toid"`, check the public key matches the stored one, one
     `LAContext` with a reason, one prompt per run. Zero the plaintext after use. It never reaches disk, a log, the
     error file, the terminal or a report.
   - Refusals before anything is written: no key file, Touch ID canceled, no Secure Enclave, no GUI session. Each
     gets a new exit number in the free range (5 to 9 or 23 to 129), added to `src/exit/exit.h`, the help and the
     README.
   - Build: the Objective-C file needs `-fobjc-arc` and `-framework Foundation -framework Security -framework
     LocalAuthentication` on Darwin only, plus a stub for `make linux-check` (other platforms refuse the key).
   - Tests: a test-only way to supply a key without Touch ID (question 7), which never ships in a release build.
4. Before W2: ask calls 1 (flag names), 2 (attribute name), 3 (records that travel: (a), (b) or (c); Claude
   recommended (a)), 6 (hash time) and 8 (noatime). Before W4: call 9 (report format). Call 7 (plain `--scan`) when
   W3 starts. Call 10 at W7.
5. W2 to W7 in order, then `make test` (every existing test still passing), then the planted bugs (W5 case 17), and
   a new as-built, `qclone-9-built-r2.md`, never overwriting r1.

Notes for W2 to W4:

- Keyed BLAKE3: `blake3_hasher_init_keyed` in `vendor/qachunk/vendor/blake3/blake3.h`.
- The D5 gaps: `included()` in `src/scan/report.c`; the counted kinds in `src/scan/walk.c` near line 290.
- The model for a mode that writes extended attributes: `src/cleanup/` (`--remove-revfs-xattrs`), including exit 18
  for a read-only volume.
- Base64 for paths that aren't UTF-8: `src/scan/duplog.c`.

## 6. Open questions for Q

Ask one per message, in this order. Each is numbered from the seven in W1's series (questions 1 and 2 are
answered).

3. **Key commands (call 4).** `--make-key` (create and seal; no Touch ID; refuses to overwrite) and `--show-key`
   (what wraps it; no Touch ID; doesn't open it)? Suggested: yes. Ask first; it blocks W1.
4. **The YubiKey half (call 5): now, later or never?** Treeflow's YubiKey wrap has never run on the device (`ykman`
   couldn't see the key on November 17th). Suggested: later. Leave the `yk` slot in the format, so adding it later
   needs no migration.
5. **Recovery codes (call 5): ten scrypt-stretched codes, as Treeflow's master has?** Suggested: yes, now. Without
   them or the YubiKey, a dead logic board loses the key, and D8 says every record is then useless.
6. **Where TouchCrypt lives now (call 5).** It isn't under `~/proj` or `~/jorp`. Needed only if the YubiKey half
   is built; Treeflow's `tf-keyseal` may be enough of a reference.
7. **How tests get a key without Touch ID.** Suggested: a hook compiled only into the test build that hands the run
   an in-memory key, plus `QCLONE_KEY_FILE` pointing at a temporary folder for the file-format tests. Nothing in
   the release binary accepts a plaintext key.

Also worth asking once, when it fits: did the probe's Touch ID sheet show the reason text "open qclone's hash
key", or macOS's generic wording? If generic, the reason has to be set another way (for example, by evaluating the
context with `evaluateAccessControl:operation:localizedReason:` before the open).

Then calls 1, 2, 3, 6, 7, 8, 9 and 10 as their work items come up (section 5), one per message. The options for
each are in the spec's "Still Q's calls".

## 7. Facts learned that may matter later

- **An enclave key has no export.** `SecKeyCopyExternalRepresentation` gives OSStatus -4. Its wrapped form is the
  `toid` attribute from `SecKeyCopyAttributes` (427 bytes on this Mac), the blob CryptoKit calls
  `dataRepresentation`. No public constant names it.
- **The `toid` trap.** `SecKeyCreateWithData(toid, {kSecAttrTokenID: SecureEnclave, kSecAttrKeyClass: private,
  kSecAttrKeyType: EC})` *without* `"toid": toid` in the dictionary succeeds and returns a **different** enclave
  key: another public key, another ECDH secret, and ECIES fails with "Failed to aes-gcm decrypt data (err -69)".
  With the attribute, it's the same key. Always compare public keys after reloading.
- All four ECIES-with-AES-GCM variants work on a correctly reloaded enclave key.
- One `LAContext` passed as `kSecUseAuthenticationContext` at reload time gives one Touch ID for any number of
  opens in the run (Q's run: 2.9 s for the first open, 0.0 s for the second).
- Non-permanent enclave keys work in an unsigned (linker ad-hoc) binary; no keychain entitlement is needed.
- runlog flags any repo-relative path in the recorded command (`build/...`) as "looks private". It's a false
  positive, but it makes the footer say `WARNING`. Never record an absolute path: the home folder's name ends up
  in the log.
- The Makefile's `.PHONY` list spans two lines.
- Treeflow moved from `~/proj/qrux/treeflow` to `~/proj/treeflow` on December 9th, 2026; qclone is at
  `~/proj/qclone`, and qachunk at `~/proj/qachunk` (the Makefile's `../qachunk` resolves).
