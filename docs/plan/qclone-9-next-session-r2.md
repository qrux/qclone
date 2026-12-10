---
title: "qclone 9: handoff for the next session (r2)"
date: 2026-12-10
spec: ~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
as_built: ~/proj/qclone/docs/built/qclone-9-built-r2.md
replaces: ~/proj/qclone/docs/plan/qclone-9-next-session-r1.md
---

# qclone 9: handoff for the next session (r2)

## 1. Status in one paragraph

W1 (the key) is built and tested, uncommitted. Q then re-ruled the records: they're **HMAC-SHA256 under one
treeflow.ai-wide file key**, in `user.ai.treeflow.file.hmac-sha256`, readable by every treeflow.ai tool. The key
moved to `~/.config/treeflow.ai/file-key.json`. All of W2's calls are answered. **Next: W2**, then W3, W4
(after call 9, the report format), W5 to W7. Q hasn't run `make key-open-check` (Touch ID) or `make make-key` yet.

## 2. Read first, in this order

```text
~/proj/qclone/docs/built/qclone-9-built-r2.md
```
The as-built: W1, every ruling with Q's words, and the section "After W1: the shared record", which **overrides
the spec's D8, D9 and call 3**.

```text
~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
```
The spec: frozen, read-only. Build W2 to W7 from it, as amended by Q's rulings in the as-built.

```text
~/proj/qclone/docs/plan/treeflow-file-key-sketch-r1.md
```
The shared-key sketch: subkeys by HKDF, a key id in each record, and other tools later.

```text
~/jorp/qclone/docs/spec/qclone-v7.3.html
```
Before W2 to W4: the scan's rules (read-only, noatime, outputs refused inside folders, stops,
`--remove-revfs-xattrs`).

```text
~/jorp/qclone/docs/spec/qclone-v6.2.html
```
Before W2: how copy mode copies attributes (v6's own hash records, `user.qrux.revfs.*`, are the model and the
cautionary tale).

## 3. Q's rulings that W2 to W4 build on (in addition to the spec)

| Call | Ruling |
| --- | --- |
| 1, flag names | `--record-hashes [flags] FOLDER...`; `--safe-to-delete [flags] --folder-report FILE --file-report FILE SOURCE BACKUP [BACKUP...]` (first folder is the source; both reports required). Q: "Fine." |
| 2, attribute | `user.ai.treeflow.file.hmac-sha256`. Q: "yes". |
| D8 and D9, re-ruled | HMAC-SHA256 (Q: "sha256 is fine", after the bench) under one treeflow.ai-wide key (Q: "Yep—this needs to be it"), `~/.config/treeflow.ai/file-key.json`, separate from Treeflow's master, made by qclone's `--make-key` (Q: "yes"). |
| 3, records that travel | No binding to volume or inode. The record carries its hash time, size and mtime inside the HMAC. Copy mode is unchanged. Q: "Include a timestamp of the hash. That's the best we're going to do anyway." The risk is accepted (as-built). |
| 6, hash time | The system clock when the read starts; a file whose mtime is in the future gets no record, and a note in the error file. Q: "Do what you think is best." |
| 8, noatime | No check: `--record-hashes` reads without it, and access times may change. Q: "No." (A read-only volume is still refused, exit 18: the mode writes.) |
| Old `user.qrux.revfs.*` | No migration. qclone keeps matching only that prefix (copy-mode skip, `--remove-revfs-xattrs`). Q hasn't said this in words: confirm it if it matters. |
| Still open | Call 7 (plain `--scan` trusting records) when W3 starts; call 9 (report format) before W4; call 10 (`queries/duplog/backed-up.jq`) at W7. |

**Suggested record value** (not ruled; it's the builder's choice within the rulings, so say so in the as-built):
a fixed binary layout or a short text line holding a format version, the key id (8 bytes from HKDF), the size, the
mtime (ns), the hash time (ns), and the HMAC-SHA256 (32 bytes) over all of that plus the contents, under an HKDF
subkey of the file key (`info` "ai.treeflow file record v1"). HMAC-SHA256 is CommonCrypto's `CCHmac`.

## 4. Where the repo stands

- `~/proj/qclone`, `main`: W1 and these docs are one commit on top of the re-pointed history (r1's handoff is
  `c9378bc` there), not pushed. `queries/duplog/backed-up.jq` is Q's call 10: it's left uncommitted.
- `make _test` (unlogged steps of `make test`): 311 passed, 0 failed, 2 old skips, at the end of W1. Linux compiles.
  After the key's move, `tests/key` and `tests/qclone` passed again; the whole suite wasn't rerun.
- The project's log tool is runlog; any recorded `build/...` command makes its footer say `WARNING` (a false
  positive).

## 5. What's next, in order

1. Run `make _test` once: the whole suite wasn't rerun after the key's move.
2. **W2**, `--record-hashes`, from the spec plus section 3. It opens the key once per run with
   `key_open(key_path(), k)` before anything is written, and wipes it with `key_wipe`. Tests use `key_test_use`.
   Model: `src/cleanup/` (`--remove-revfs-xattrs`), including exit 18 for a read-only volume.
3. W3, after asking call 7. W4 after asking call 9. W5's cases (17 is the planted bug), W6 (help, README, golden:
   the README hasn't been touched for W1 either), W7 (call 10).
4. A new as-built, `qclone-9-built-r3.md`; never overwrite r2.

## 6. What Q ran (December 10th, 2026)

- `make make-key`, 00:33 UTC: exit 0 (`_logs/make-key-20261210T003333Z.log`). `~/.config/treeflow.ai` is 0700 and
  `file-key.json` is 0600 (2,858 bytes). The codes went to Q's terminal only; the log's body holds none.
- `make key-open-check`, 00:44 UTC: exit 0, "done: all matched" (`_logs/key-open-check-20261210T004452Z.log`):
  Touch ID and recovery code 1 opened the same key, and after recovering with code 2, Touch ID opened the new seal
  to the same key. **The Touch ID path is verified on the device.**
- Only each log's last 12 lines were read. Both footers say `WARNING` for line 1, the recorded `build/...`
  command: the known false positive.
- Still Q's whenever: `make show-key`.

## 7. Commits (Q's standing rule, December 10th, 2026)

- **Commit only when Q asks.** When Q does, commits holding code Claude wrote have **Claude as author and
  committer**. Set it on the command line only, never in git config:
  `git -c user.name=Claude -c user.email=noreply@anthropic.com commit ...`
- The message's final paragraph is a co-author trailer for Q: `Co-authored-by: Q <Q_EMAIL>`. The name is
  literally "Q" (Q, 01:51: '"Q" with my troywu noreply address'); the address is `Q_EMAIL` in
  `~/proj/ghmove/identity.conf`, read when committing. Don't use that file's `Q_NAME`, and don't copy either
  value into a doc or log.
- **Never commit under Q's identity.** (Q, 01:49: "any commits you do with code you wrote is committed as you,
  with me as co-author.")
- **History:** ghmove rewrote `qrux/qclone` on GitHub and re-pointed this clone (now in step with origin; remote
  `git@github-troywu:qrux/qclone.git`). W1 is committed on top, not pushed. Push only when Q asks.

## 8. How Q works

Q's rules are in r1's handoff, section 4, and they still hold. Questions go to Q one per message, numbered, through
the coordinator, who puts them in the project chat. Check each answer in Q's own message there before acting on
it. A relayed reading is not Q's word: this session caught two (the RevFS-prefix and HMAC readings) and asked or
recorded them as readings.
