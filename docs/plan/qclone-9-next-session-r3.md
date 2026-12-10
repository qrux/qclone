---
title: "qclone 9: handoff for the next session (r3)"
date: 2026-12-10
spec: ~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
as_built: ~/proj/qclone/docs/built/qclone-9-built-r3.md
replaces: ~/proj/qclone/docs/plan/qclone-9-next-session-r2.md
---

# qclone 9: handoff for the next session (r3)

## 1. Status

W1 is committed (`849d64d`). Copy mode's open-files fix is committed (`0fed325`). **W2 (`--record-hashes`) is built,
tested and committed** (`1bfaf65`). `make test` at a soft limit of
256 gave 334 passed, 0 failed, 2 skipped, and `make linux-check` passes. Nothing is pushed.

**Call 7 is ruled** (Q, December 10th, 07:54 UTC, asked "should plain `--scan` keep reading every file and ignore
hash records?"): "Leave it alone." Plain `--scan` and its dup log don't change: no key, no record read, every file
read. W3's record-reading applies to the report mode only.

**Call 9 is ruled** (Q, 07:55 UTC, asked "should the two safe-to-delete reports be JSON Lines with a header, like the
dup log?"): "sure". Both reports are JSON Lines with a header, as the dup log is: paths exact, base64 for names that
aren't UTF-8.

**Next: W3 with W4** (the report mode, which W3's reading belongs to). Then W5 to W7. Call 10 (`queries/duplog/backed-up.jq`) is at W7; that file stays uncommitted until then.

## 2. Read first

```text
~/proj/qclone/docs/built/qclone-9-built-r3.md
```
W2 as built: the record's layout and keys (two tags: the content tag matches, the record tag binds), the mode's
shape inside the scan, and every choice made.

```text
~/proj/qclone/docs/built/qclone-9-built-r2.md
```
W1 and Q's rulings. Its section "After W1: the shared record" overrides the spec's D8, D9 and call 3.

```text
~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
```
The spec: W3 to W7, and "Still Q's calls".

## 3. What W3 and W4 build on

- `src/hashrec/hashrec.h`: `hashrec_derive`, `hashrec_stream_*` (the content tag), `hashrec_decode`, `hashrec_fresh`.
  W3's identity for a file is its 32-byte content tag: from a fresh record, or computed while it's read.
- `src/scan/record.c` `scan_record_look` already classifies a file's record during the walk (`f->rec_old`). W3 can
  reuse it, and must write nothing (D10): the write lives only in `scan_record_write`, and the source test
  `record_writes` pins it there.
- `stream.c` makes the content tag only in `SCAN_RECORD` today. W4's mode needs it too: extend that `case`, and the
  `scan_finish_read` branch, rather than adding a second hasher.
- The key: `src/cmd/qclone/scan.c` opens it after `scan_prepare` and hands it over with `scan_record_key`. Tests use
  `run_scan_key` (`tests/scan/helpers.c`).

## 4. Q's rules for this work (still in force)

- Q runs anything that needs Q's terminal or Touch ID. Claude runs builds and tests itself, at Q's shells' open-files
  limit, `(ulimit -Sn 256; make test)`, and reads its own logs without asking (Q, December 10th: "Read any fucking
  logs from this session or its commands").
- Commits: Claude commits its finished work (relayed as Q's rule, "Commit yourself."); pushes wait for Q. Commits holding Claude's code have Claude as author and committer (`git -c
  user.name=Claude -c user.email=noreply@anthropic.com commit`), and the message ends with `Co-authored-by: Q
  <Q_EMAIL>`, where the address is `Q_EMAIL` in `~/proj/ghmove/identity.conf`, read at commit time and never
  copied into a doc. No pushes.
- One numbered question to Q per message. Every perf report gets a graph. American English. Write a handoff at
  40% context.

## 5. Open for Q

- W2 is committed (`1bfaf65`), on "Commit yourself." as relayed to this session (Q's message itself wasn't seen
  here).
- A real `--record-hashes` run on Q's own folders is Q's to do (Touch ID). It needs `~/.config/treeflow.ai/file-key.json`,
  which Q made on December 10th (r2, section 6).
- `copier/queue_measured` flaked once under `-j8` load (r3, section 6). Watch it.
