---
title: "qclone 9: handoff for the next session (r3)"
date: 2026-12-10
spec: ~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
as_built: ~/proj/qclone/docs/built/qclone-9-built-r3.md
replaces: ~/proj/qclone/docs/plan/qclone-9-next-session-r2.md
---

# qclone 9: handoff for the next session (r3)

## 1. Status

W1 is committed (`849d64d`). Copy mode's open-files fix is committed (`0fed325`). **W2 (`--record-hashes`) is built
and tested, and not committed**, unless Q has said to since: check `git status` first. `make test` at a soft limit of
256 gave 334 passed, 0 failed, 2 skipped, and `make linux-check` passes. Nothing is pushed.

**Next: W3** (the report mode reads records), after asking Q **call 7**: does plain `--scan` (and its dup log) trust
records too? Then W4 after **call 9** (the report format), W5 to W7. Call 10 (`queries/duplog/backed-up.jq`) is at
W7; that file stays uncommitted until then.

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
- Commit only when Q asks. Commits holding Claude's code have Claude as author and committer (`git -c
  user.name=Claude -c user.email=noreply@anthropic.com commit`), and the message ends with `Co-authored-by: Q
  <Q_EMAIL>`, where the address is `Q_EMAIL` in `~/proj/ghmove/identity.conf`, read at commit time and never
  copied into a doc. No pushes.
- One numbered question to Q per message. Every perf report gets a graph. American English. Write a handoff at
  40% context.

## 5. Open for Q

- Whether to commit W2 (asked at the end of the W2 session).
- A real `--record-hashes` run on Q's own folders is Q's to do (Touch ID). It needs `~/.config/treeflow.ai/file-key.json`,
  which Q made on December 10th (r2, section 6).
- `copier/queue_measured` flaked once under `-j8` load (r3, section 6). Watch it.
