---
title: "qclone 9, as built (r3): W2, --record-hashes; and copy mode's open-files fix"
date: 2026-12-10
spec: ~/jorp/qclone/docs/spec/qclone-9.1-safe-to-delete-and-hash-records.md
previous: ~/proj/qclone/docs/built/qclone-9-built-r2.md
handoff: ~/proj/qclone/docs/plan/qclone-9-next-session-r3.md
---

# qclone 9, as built (r3): W2, `--record-hashes`

r2 still holds for W1 and for every ruling it records; r3 adds what this session built. The spec is frozen and
read-only; where Q re-ruled it, r2's section "After W1: the shared record" is the authority.

## 1. Summary

- **Copy mode's open-files bug (v8), fixed and committed as `0fed325`.** `make test` failed in Q's shell on
  `copier/ordered_batches`: "too many open files". The ordered writer kept a batch's parts open (up to 1,000, or
  2,000 with `--verify`) and the readers up to 1,024 sources, with no regard to `RLIMIT_NOFILE`. A macOS shell
  starts programs at a soft limit of 256. Earlier sessions' shells had about 1M, so the test passed there. Q asked
  for the fix to be committed on its own ("Yes").
- **W2 is built: `--record-hashes [flags] FOLDER...`.** It's a scan mode (`SCAN_RECORD`). It reads every regular file
  through the scan's readers for each kind of disk, and writes its record to the attribute
  `user.ai.treeflow.file.hmac-sha256` through the descriptor it read the file by. Fresh records are skipped (D11).
  Stale, foreign, damaged and malformed ones are replaced. A file it can't stand behind gets no record, and any old
  one stays. Read-only volumes are refused (18). There's no noatime rule (call 8).
- **Tests:** 19 new. `make test` at a soft limit of 256: 334 passed, 0 failed, 2 skipped (the 2 skips are old).
  `make linux-check` passes. The record tests also pass under the thread sanitizer.
- **Not committed:** W2 is in the working tree only. Q's standing rule is to commit only when Q asks.

## 2. The open-files fix (`0fed325`)

- `src/base`: `fd_limit()` and `fd_limit_raise()`. The second lifts the soft limit to the hard limit, capped on
  macOS at `kern.maxfilesperproc`, falling back to `OPEN_MAX` when the hard limit is unlimited. `main` calls it
  once at startup.
- `src/copier`: `cp_fd_split()` takes the limit minus `QC_FD_RESERVE` (64) and splits it. Half goes to the readers'
  open sources (`dispatch` `max_open`, at most 1,024). The other half goes to the ordered writer's batches, halved
  again with `--verify`, at most `CP_BATCH_FILES`. At 256 that's 96 sources and 96 files per batch (48 with
  `--verify`). With a high limit, nothing changes. Scan mode already capped its opens (`src/scan/ssd.c`
  `open_cap`).
- Tests: `ordered_batches_low_limit` (plain and `--verify`, at a soft limit of 256), `copy_low_limit`, `fd_split`,
  and base's `fd_limit_raises`. With the cap patched out, `ordered_batches_low_limit` fails, so it catches the bug.
  `copy_low_limit` passed without the cap too, so it's a guard, not a reproduction.
- **A mistake of mine, caught.** To prove the test, I patched the fix out and restored `ordered.c` with `cp -p`. That
  kept the file's old timestamp, so make didn't rebuild the object, and Q's next `make test` ran the patched-out
  build: same failure, plus `fd_split` reporting 1,024 and 1,000. Touching the file and rebuilding fixed it. The
  committed source was right all along. Lesson: never restore a source file with its old timestamp.

## 3. W2: what was built

### The record (`src/hashrec/`)

The file key is never used directly. HKDF-SHA256 (RFC 5869, no salt, one block each) derives three values:

| Value | Bytes | HKDF `info` |
| --- | --- | --- |
| key id | 8 | `ai.treeflow key id` |
| content key | 32 | `ai.treeflow file record v1 content` |
| record key | 32 | `ai.treeflow file record v1 record` |

The attribute's value is 97 bytes, integers little-endian:

| Offset | Bytes | Field |
| --- | --- | --- |
| 0 | 1 | version, 1 |
| 1 | 8 | key id |
| 9 | 8 | size |
| 17 | 8 | modification time, ns since 1970 |
| 25 | 8 | hash time, ns since 1970 (the wall clock when the read began, per call 6) |
| 33 | 32 | **content tag**: HMAC-SHA256(content key, the whole file) |
| 65 | 32 | **record tag**: HMAC-SHA256(record key, bytes 0 to 64) |

A record is **fresh** when it parses, its key id is this key's, its record tag checks, its size and mtime equal
the file's now, and its hash time is later than that mtime. HMAC-SHA256 is CommonCrypto's (`CCHmac`). Off macOS
there's no key, so the code is never reached there; it aborts if it is.

**A departure from r2's suggested value, and why.** r2's handoff suggested one HMAC "over all of that plus the
contents". That would make the tag depend on the size, mtime and hash time, so two files with the same bytes
would get different tags. W4's matching (D2: the exact bytes, anywhere on the backup) could then never use a
record. So the record has two tags. The **content tag** depends on the bytes alone, and it's what matches. The
**record tag** binds the size, the times and the content tag under the key (call 3: "include a timestamp of the
hash"), so none of them can be edited or damaged without the record failing its check. Every other treeflow.ai tool
must derive and lay out the record exactly as above.

### The mode (`SCAN_RECORD` in `src/scan/`)

- **Why inside the scan, not beside `src/cleanup/`:** the spec says it reads "as v7.3 and v8 built them" for each
  kind of disk. The scan already has those readers (healthy SSD, dispatcher fallback, HDD in disk order), plus
  stops, the display and the after-read check. W3 and W4 also need the scan to hash with this key and read records.
- **Walk** (`walk.c`): each regular file's record is read with `getxattr` (`XATTR_NOFOLLOW`) through a new seam
  call, `scan_fs.get_xattr`. A fresh one makes the file `ST_FRESH`, and it isn't read. Dataless (iCloud) files
  aren't read, as in the scan, and get no record. `--cross-mounts` enters another volume unless it's mounted
  read-only (with a note).
- **Read** (`stream.c`): `stream_new` stamps `hashed_at = wall_ns()` and starts the HMAC, and `feed` updates it.
- **Write** (`hdd.c` `scan_finish_read` calls `record.c` `scan_record_write`): only after the whole read passed the
  scan's after-read check (size, mtime and ctime unchanged; same inode). The write is `fsetxattr` on the descriptor
  the file was read by, which works on an `O_RDONLY` descriptor, so a path swapped mid-run can't get someone else's
  record. A file whose mtime is at or after the hash time gets no record (call 6). A failed write goes to the error
  file.
- **Empty files** get a record too ("each regular file"): they're opened, checked, and given the empty content's
  tag. **Hard links** share an inode, so their names share one record.
- **Failures:** unreadable, changed while read, future mtime, or write failed. The scan's own error line is written,
  and when the file had an old record, a note says it's left as it was (`scan_record_kept`).
- **Refusals** (`scan_record_volumes`, in place of the noatime check): a ROOT on a read-only volume is refused with
  18. The key is opened after every other refusal and before anything is written (`src/cmd/qclone/scan.c`), so a
  key refusal (23 to 27) leaves nothing behind, the error file included. That's tested.
- **What it changes:** the attribute, and with it each file's change time (no call can keep that), and access
  times (call 8). Nothing else: the test snapshots the tree before and after (modes, owners, sizes, inodes, mtimes,
  birth times, flags, every attribute's value, extents, contents, ACLs) and finds only those differences.
- **Summary:** counts only, plus the ROOTs' and the error file's paths: records written (new or replacing), fresh
  and not read, and no record (unreadable, changed, future, write failed, dataless).
- **Flags:** `--scan`'s reading flags, plus `--cross-mounts`, `--workers` and `--errors`. `--ignore-noatime` and
  `--duplog` are refused (16).
- **Exit codes:** no new ones. 0, 1 (files it couldn't record), 3 (memory budget), 18 (read-only), 23 to 27 (the
  key), 130 (stopped: the records written stay). The help's lines for 1, 3, 18 and 130 now mention it.

### What the scan's read-only promise became

v7.3's source test (`tests/scan/test_source.c`, `source_read_only`) forbade any write in `src/scan/`. It still does
for every file but `src/scan/record.c`. A new test, `record_writes`, checks that file alone: exactly one writing
call, `xattr_fset(fd, HASHREC_ATTR, ...)`, nothing opened to write, nothing to stdout or stderr, no copier, tag or
cleanup code. `xattr_fset` joined the list of writing calls that every other scan file is checked against. Plain
`--scan` writes nothing, as before: the write is reached only in `SCAN_RECORD`.

## 4. Choices the spec left open, and how they were settled (all mine, within Q's rulings)

| Choice | Settled |
| --- | --- |
| Record layout | The two-tag, 97-byte layout above (r2 left it to the builder) |
| Fresh | Size and mtime equal to the file's, and hash time later than mtime (D11, plus the size and mtime the record carries) |
| Empty files | Recorded |
| Mtime equal to the hash time | No record, the same as a future one (such a record would never be fresh) |
| Write path | `fsetxattr` on the read's descriptor, not the path |
| Foreign or damaged records | Replaced (the spec's "stale is replaced"; one treeflow.ai-wide key) |
| Read-only mount under `--cross-mounts` | Not entered, with a note |
| Help section title | "Removing old hash records (the one mode that changes the folders it's given)" is no longer true, so the title is now "Removing old hash records:", and a new "Hash records" section sits before it |

## 5. Tests

- `tests/hashrec` (6): HMAC-SHA256 (RFC 4231 case 2), HKDF (RFC 5869 cases 1 and 3), the derived values, the content
  tag, encoding with every edited byte failing the tag, and freshness.
- `tests/scan/test_record.c` (11): every file recorded and right (sizes, an empty file, a hard link, a symlink
  skipped, the same bytes in two files giving one tag); nothing else changed; fresh records skipped (0 B read) and
  untouched; stale replaced; foreign, damaged and malformed replaced; future mtime; unreadable; immutable (write
  fails); read-only refused (18); no noatime rule; the HDD reader; 200 files on the SSD reader.
- `tests/scan/test_source.c`: `record_writes` (new), and `source_read_only` amended as above.
- `tests/qclone`: `record_hashes_refusals` (no key: 23 and no error file; no folder; a file; `--ignore-noatime`,
  `--duplog` and `--scan` refused with 16; an error file inside: 11). `help_text` and `refusal_wording` updated, and
  the golden help regenerated.
- The real Touch ID path through `--record-hashes` isn't tested here: tests hand the scan a key directly
  (`run_scan_key`). The key's own Touch ID open was verified by Q in W1 (`make key-open-check`).

## 6. Seen, not fixed

- `copier/queue_measured` failed once in a full run (it measured a queue of 16 against 8 to 12). It passed
  standalone (3 of 3), in a copier-suite rerun and in the next full run. It's a timing test of one file, so open
  files play no part. Probably load from `-j8`; unproven.

## 7. Files

New: `src/hashrec/hashrec.{c,h}`, `src/scan/record.c`, `tests/hashrec/test_hashrec.c`, `tests/scan/test_record.c`.
Changed: `src/scan/{scan.h,internal.h,scan.c,start.c,walk.c,run.c,stream.c,hdd.c,reader.c,ssd.c,finish.c,display.c,snapshot.c,fs.c}`,
`src/xattr/*` (`xattr_fset`), `src/cmd/qclone/{main.c,qclone.h,scan.c,out.c}`, `tests/scan/{helpers.c,helpers.h,test_source.c}`,
`tests/qclone/{test_key.c,test_help.c,test_exit.c}`, `tests/golden/qclone/help.txt`. Not touched:
`queries/duplog/backed-up.jq` (call 10). The README isn't updated (W6).
