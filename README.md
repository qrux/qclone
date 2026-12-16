# qclone

A local copy tool in the spirit of `rclone copy`, built first for a failing
SSD (a drive whose old, never-rewritten data needs so much error correction
that some regions read at 2 MB/s while freshly written ones still read at
500 MB/s), and since v6 for spinning disks on either side. Since v7.3 it also
scans trees for duplicated data, read-only (`--scan`).

```
qclone [flags] SRC [SRC...] DST
```

- **Unix source convention.** `qclone /path/to/source DST` copies the directory
  itself, to `DST/source/...`. `qclone /path/to/source/ DST` copies what's
  inside it, to `DST/...`. A trailing `/.` or a source of `.` also means
  contents. A file source lands in `DST` under its own name; a symlink source
  is copied as a link, unless it has a trailing slash.
- **Many sources.** Each one is resolved by the rule above. If two of them would
  write the same file, the second one is skipped and logged. On a destination
  that ignores letter case (most Mac volumes), `Docs/x` and `docs/x` count as
  the same file.
- **No copying into itself.** A source whose destination is inside it, or that is
  itself inside its destination, is refused. The check compares the folders
  themselves, not their names, so case, Unicode forms and links can't slip
  past it.
- **Like `rclone copy`:** files already at the destination with the same size and
  modification time (within 1 s) are skipped, so a rerun picks up where the last
  one stopped. Each file is written to a hidden `.qclone-*.part` file next to its
  destination, synced to disk, and only then renamed into place. A crash can't
  leave a file that looks complete (and would be skipped next time) but isn't.
  Modes, modification times, symlinks and empty directories are copied.
  Directories get their modes at the end, so a read-only source folder doesn't
  stop a rerun from retrying a file that failed in it. A symlink found where
  the destination needs a folder is never followed: that folder is skipped and
  logged.
- **Errors never go to the terminal.** They go to `<timestamp>-qclone-errors.txt`
  in the current directory (or `--errors FILE`). The file is created only when
  the first error happens. Exit status: 0 done, 1 some errors, 2 bad arguments,
  130 stopped.

## Interrupted copies resume; unreadable spots are mapped

This works like ddrescue's mapfile. While a file copies, qclone keeps a
`.qclone-<hash>.map` beside its `.part` file, recording which byte ranges are
written. The map is updated every 2 seconds, only after an `fsync`, so it never
claims more than the disk has. It is updated once more when the run stops.
Rerun the same command after Ctrl-C, a crash or a `kill`, and each file carries
on from where it stopped, if its source still has the same size and
modification time. A map for an older version of the source is thrown away.

A chunk that still can't be read after 3 tries is split in halves, and the
halves that fail are split again, down to 4 KiB sectors. Everything readable is
kept, and the unreadable ranges are recorded exactly. A single bad sector in a
1 MiB chunk costs about a dozen reads. A dying drive can take seconds per
failed read, so bisection of one chunk stops after 64 failed reads, and
whatever is still unresolved is recorded as one coarser range.

- **Without `--rescue`**, a file with unreadable spots is not installed. Its part
  and map stay, and the error file lists each spot ("4096 bytes at 2105344").
  A rerun reads only those spots, since drives sometimes succeed on a later try.
- **With `--rescue`**, the spots are filled with zeros and the file is installed.
  A `.qclone-<hash>.bad` marker next to it lists the spots. The marker matters:
  the file has the source's size and time, so without it every later run would
  skip it as unchanged, holes and all. With it, a later run clones the
  installed file (instant on APFS, a plain copy elsewhere), reads only the
  spots, and installs the result. When no spots are left, the marker goes away.

The display and the end-of-run summary show the bytes carried over from
earlier runs and the unreadable bytes, spots and files (counts only, never
names). The usual way to get everything off a failing drive is two passes: one
plain pass to get all the good data, then `--rescue` once nothing more comes
back.

## The rate never reads zero

A meter that counts bytes in the last second shows 0 B/s whenever one read
takes longer than a second, and on a degraded drive single reads can take
several. qclone measures from a baseline instead: the window reaches back at
least 4 seconds, and further until it holds at least 4 completed reads. While
a read is stuck the window keeps growing, so the rate decays toward the true
average rather than dropping to zero. If nothing has landed for a while, the
display says so ("no read finished for 12s") next to that decaying rate. The
per-disk numbers (read and write rate, operations per second, time per read,
queue depth) work the same way: they reach back up to two minutes to find
movement, and show "idle" only if there was none.

Reads and writes also bypass the macOS file cache (`F_NOCACHE`, `--cached` to
turn that off). That way the rate shown is the disk's own, not a burst into
memory followed by a stall while it flushes.

## Fresh data flows while old data grinds

Every file is cut into chunks, and a pool of readers takes chunks as they come
free. So a big file is read by several readers at once, and small files are
copied side by side. A chunk is the largest read the source disk takes in one
command (macOS cuts bigger reads into several; an enclosure's bridge may take
as little as 64 KiB), at most 256 KiB, so each read is one command to the
drive. Not every disk says what it takes, so qclone also checks its own reads
against the disk's counters every 2 seconds: when the disk counts half again
as many ops as qclone made reads, and the same bytes, the reads are being cut
up, and the chunk shrinks to the size of the ops. `--chunk` sets it.

Each 32 MiB of a file is a **region**, judged on its own by its reads. A read
of a healthy SSD takes about a millisecond; old data on a degraded one takes
hundreds of milliseconds, or seconds. A region is **unknown** until a read of
it comes back, **fresh** while its reads come back within 50 ms, and **slow**
(quarantined) once one doesn't. Data written together sits together and ages
together, so one read is a good guess for a region, while a big file (a disk
image, a database) can hold old and fresh regions side by side.

Three numbers govern what's in flight:

- **Q, the queue:** the most reads in flight in all, so nothing piles up
  waiting in macOS. Since a read is one command, Q counts what the drive
  counts. (If macOS cut each read into four commands, 32 reads would be 128
  commands for a drive that holds 32. The rest wait in macOS, first come first
  served, and a fresh read waiting behind old ones takes a second or more, so
  it's judged slow: fresh data looks old.) It's measured before copying
  starts: qclone reads 4 KiB
  pieces of the first fresh file it finds at 1, 2, 4 ... 64 at a time, and Q is
  where more stops adding reads per second. A drive reports its own queue
  length, but an enclosure's bridge can take fewer, or pass commands on one at
  a time; measuring covers every layer at once. With no fresh data found
  within 5 seconds, Q is 32, a SATA drive's queue. `--queue N` sets it.
- **R, the slow lane:** how many reads of slow regions go on at once while
  there's fresh work too. It's measured like the flying reads below, from 4,
  and is at most Q - 8 (half of a queue of 16 or less): those 8 slots, the
  **reserve**, are never the slow lane's, so there's always room for fresh
  data, tries and probes. `--slow-lane N` sets it.
- **W, the flying reads:** reads of fresh regions (below).

A file found slow is **quarantined**: qclone sends it no more reads unless it
holds a place in the slow lane. A reader that comes free goes, in this order:

1. **The slow lane:** R quarantined files at a time get reads, one read each,
   chosen by fewest bytes left to copy. Each keeps its place until its slow
   work is done, so files get finished rather than all read a little. Every
   other slow file is paused. These R slots are kept for slow work whenever
   there is any.
2. **Flying reads:** while fewer than W are out, a fresh region's next chunk.
   While fresh work waits, nothing else goes out ahead of it.
3. **Tries,** when there's no fresh work: the first read of a region nobody
   has read yet, breadth first. Every open file's first region, then a new
   file's, then a level deeper in the open files: their middles, then their
   quarters, and so on. So a few tries sample whole files before any part is
   looked at closely. A try that turns out slow finishes its read (no read is
   ever canceled), and its file joins the quarantine.
4. **Probes,** when there's nothing to try: a slow region read again, the one
   whose verdict is oldest, one probe per file at a time, at most 8 at once. A
   verdict is one read at one moment; a region judged slow while the drive was
   busy, or that reads fast now, comes back fresh, and flying reads take it.
   A probe copies what it reads, like every read, so probing costs no bytes.

Flying reads, tries and probes share the Q - R slots the slow lane doesn't
keep, and those stay open for exploring as long as anything in the source is
left to look at. Once the whole source has been explored and nothing is fresh,
slow work fills the queue, to the end, but probes come first on the reserve's 8
slots, pass after pass over the slow regions. A slot the probes can't use
(everything slow already has a read out) goes to slow work rather than sitting
idle. Up to 1,024 files can be open
at once (explored, paused or being read). `--no-lanes` turns all of this off and
reads the way rclone does, to compare: `--readers` files at once, one read
each, in order.

Files go in hash order by default: of the next 1,024 files the walk has found,
the one whose path hashes lowest goes next. Data written together usually sits
together in folders, so this mixes old and new data, and tries find fresh work
sooner. `--order dfs` copies depth first with names sorted; `--order dirent`
copies depth first as the disk lists them.

W and R tune themselves the same way. Each starts at 4 and adds 4 at a time
while each step makes its own reads at least 5% faster; when one doesn't, it
goes back. Small steps stop close to where more reads stop paying. Every so
often (30 s for W, 60 s for R) each tries 4 more and 4 fewer, against a fresh
measurement of the current number, and moves only to one that is at least 5%
faster. W is judged only on flying reads, which all read fresh data at about
the same speed, so a plain before-and-after comparison holds; throughput
counting every read would mostly measure which slow files happened to be open.
R is judged on every read, while there's slow work and it isn't filling the
queue: the slow lane's slots come out of the other lanes', so judged on its
own reads it would always find more slots pay (taking the drive's time from
the tries); only the drive's total says whether they do. Slow reads finish in
lumps seconds apart, so each of its measurements waits 2 seconds for the reads
already out to finish, then takes at least 3 seconds and 20 reads.

Whether more reads in flight speed up a degraded drive's old data depends on
its controller. If error correction runs on each flash die separately, more
reads overlap it, and R climbs. If the controller recovers one read at a time,
R stays low, and fresh reads keep most of the queue.

## Spinning disks and layout (v6)

Each side is treated by what its disk says it is (IOKit's medium on macOS, the
rotational bit on Linux; `--medium-src` and `--medium-dst` override it):

| | to an SSD | to a spinning disk |
|---|---|---|
| **from an SSD** | everything above: lanes, tries, probes | one writer, through the files in layout order; the reads run ahead into a buffer |
| **from a spinning disk** | read in disk order, flat out; written wherever | disk order into the buffer a subtree at a time; written in layout order |

- **A spinning destination** is written by one writer, in the layout's order,
  each file in one run into space reserved for all of it, so the head only
  moves forward. Every folder is made first. Flushes come in batches (256
  MiB, 1,000 files or 2 seconds): one real flush, then the renames, then the
  attributes. A crash loses at most the last batch, and nothing looks
  complete that isn't.
- **Layout.** `finder` (the default on APFS and HFS+) puts each folder's files
  first, in Finder's own name order (`IMG_2` before `IMG_10`), as one run,
  then its folders: arrowing through a folder of 10,000 frames in Finder and
  QuickLook reads one stretch of the disk. `unix` (the default elsewhere)
  sorts names byte by byte, files and folders together, as `find` and `tar` do.
- **The buffer** sits between the readers and the writer: `--buffer` of RAM
  (default: the smaller of free and half of available memory), then
  `--scratch FOLDER` on a spare SSD.
- **A spinning source** is walked first (extents and all), then read in disk
  order by a one-way elevator, 1 MiB at a time, three reads in flight. A read
  slower than 0.5 s means a weak spot: the next stretch is skipped instead of
  waited on (the skip doubles each stall in a row, as ddrescue's does). Then a
  gentle return to what was skipped, once, in disk order; then the grind,
  v5's retries and bisection, for what still fails. Before reading, qclone
  caps the drive's own error recovery at 7 seconds when smartctl can reach it
  (`--no-erc` not to).
- **The problem state.** A disk that shows a problem (a read error, its own
  error or retry counters moving, a stall, SMART pending sectors, `--rescue`)
  gets nothing more written to it for the rest of the run. A destination with
  a problem stops the copy.
- **No hash records.** v6.2 wrote hash records (`user.qrux.revfs.*`) on every
  file it copied, and on its source; since v7.3 qclone writes none, reads
  none, and copies none to a destination. `--remove-revfs-xattrs` removes the
  ones already on disk (below). `--verify` reads each file back from the
  destination past the cache and checks it against what was written; the
  hashes it compares live in memory only.
- **Finder's yellow tag** marks anything not finished: a folder until
  everything in it is done, and a file installed with zeros by `--rescue`.
  Any other tag is left alone.
- **`--survey FOLDER`** reports on the terminal, without copying or writing
  anything, how the files sit on their disk: extents per file, the gaps
  between them, and how far the layout's order is from disk order.

## Scanning for duplicates, the mask study, and old records (v7.3, v8)

`--scan` and `--mask-study` write nothing in the folders they read: no data,
no attribute, no tag, no temporary file, no access time (by default the
volume must be mounted noatime or read-only). `--remove-revfs-xattrs`
removes only `user.qrux.revfs.*` attributes, and only with `--apply`. qclone
writes nothing to standard output except `--help` and `--version`; what it
shows goes to the terminal, and with no terminal it shows nothing: the exit
status says how it went.

```
qclone --scan [flags] FOLDER [FOLDER...]
qclone --mask-study [flags] FOLDER [FOLDER...]
qclone --remove-revfs-xattrs [--apply] [flags] FOLDER [FOLDER...]
```

- **What a scan reports**: whole-file duplication (contents with more than
  one copy, every name counting) and chunk-level duplication, with Chk-PHTE,
  the keyed chunker RevFS uses (one implementation, in the `qachunk` library
  both link: 16 KiB minimum, 256 KiB maximum, about 64 KiB on average). qclone
  chunks under a fresh random key each run, never written anywhere (RevFS
  never gives its keys to a utility), so the chunk figures estimate what RevFS
  would store rather than predict it chunk for chunk. Hard links and
  clones count as copies but waste nothing they share on disk, edited clones
  included (APFS; Btrfs and XFS on Linux; skipped where files can't share
  blocks, such as HFS+). Two tables, by extension and by size, show where the
  waste is. Folders on different disks are read at the same time; on one
  disk, one after another. A spinning disk is read in disk order.
- **An SSD (v8)** is read at the drive's own speed: every file front to back,
  with as many reads in flight as the drive turns out to want (measured as it
  goes), at most 64 files open, and a fixed pool of read buffers, so memory
  stays flat however many files there are. Chunking and naming run on the
  performance cores (`--workers N` to use more, say all of them); a big scan
  of an internal SSD is limited by the processor, not the drive. At the first
  sign of trouble (a read that fails or takes over half a second, the disk's
  own error counters moving) qclone switches that disk to copy mode's
  cautious reading for the rest of the run, still front to back. A file that
  makes no progress for 5 seconds on a healthy drive gets a stall record in
  the error file, and the error file's header gives the run's bounds (open
  files, read buffers, memory).
- **`--files-only`** reads only files whose size another file shares, and
  says plainly that chunk sharing wasn't measured. Run a full scan once per
  drive.
- **`--duplog FILE`** writes every distinct content, with its size, its
  copies and every path where it appeared, as JSON Lines. It's created
  before anything is read (outside every folder scanned, never over a file
  that exists) and written at the end. A scan stopped by Ctrl-C or by its
  memory budget still writes it, marked partial in its first line. No hash
  of any kind is in it.
- **Memory**: everything is held in RAM, within `--buffer` (default: half of
  available memory), or the scan stops (exit 3). An SSD needs a hold of at
  least 1 GiB inside the budget, so a budget under 1.25G is refused
  (exit 17).
- **Records**: the scan counts the files and folders that carry v6.2's hash
  records (by attribute name only), and prints the command that removes
  them.

The queries, in `queries/duplog/` (jq 1.6 or later; macOS 15 ships it):

```
jq -n -r -f queries/duplog/most-copies.jq DUPLOG
jq -n -r -f queries/duplog/most-wasted.jq DUPLOG
jq -n -r -f queries/duplog/biggest.jq DUPLOG
```

and the check that the tables are views of the log:

```
diff <(jq -n -c -f queries/duplog/tables.jq DUPLOG) <(jq -c -f queries/duplog/footer-tables.jq DUPLOG) && echo match
```

**The mask study** measures six candidate masks on real data and prints
numbers only (no name, no path, nothing about a volume but its type), as a
block to paste into chat. On a disk without the repo, run it by hand:

```
qclone --mask-study /Volumes/SomeDisk/study-folder
```

If the volume isn't mounted noatime, qclone refuses (exit 10) and prints the
`sudo mount -u -o noatime` command for it; run that and start again, or add
`--ignore-noatime`. Copy the block from `--- qclone mask study 3 ---` to
`--- end 32 lines ---`, or add `--create-mask-stats FILE` and copy the file.
Study 3 measures the same six masks as study 2, now on Chk-PHTE's cipher
output; the old flag name, `--create-fastcdc-mask-stats`, still works.

**Old records**: `qclone --remove-revfs-xattrs FOLDER` counts them;
`--apply` removes them, from sources and from earlier copies alike. It never
follows a symlink, touches no other attribute, and refuses a volume mounted
read-only (exit 18).

Exit status, for every mode:

| Code | Meaning |
|---|---|
| 0 | done |
| 1 | done, with errors (the error file lists them) |
| 2 | bad usage |
| 3 | `--scan` or `--mask-study` stopped at its memory budget; what it had is written, marked partial |
| 4 | stopped by an internal error (details in the error file) |
| 10 | a volume isn't mounted noatime (or read-only) |
| 11 | an output would be inside a folder given |
| 12 | `--duplog` or `--create-mask-stats` names a file that exists |
| 13 | an output can't be created |
| 14 | one folder given is inside another |
| 15 | a folder given isn't a folder, or can't be opened |
| 16 | flags that don't go together |
| 17 | `--buffer` leaves no room for the SSD hold (give 1.25G or more) |
| 18 | `--remove-revfs-xattrs` on a volume mounted read-only |
| 19 to 22 | copy mode: a missing source, a destination that's a file, copying into itself, two sources to one place |
| 130 | stopped (Ctrl-C, SIGTERM or SIGHUP) |

## The display

A full-screen ASCII display, redrawn four times a second:

- an overall progress bar, counts and ETA
- a log-scale speed chart (2 MB/s and 500 MB/s on one chart), colored by how
  slow each moment was (a cell is `:` full, `.` partly full), with the reads in flight charted beneath it. It starts
  at the first byte copied (time spent scanning or skipping unchanged files
  isn't drawn), its columns split the copy so far evenly across the width (the
  last 30 minutes at most), its axis follows the range on screen with every row
  in use, and its height only grows, so it doesn't jump as files come and go
- the reads in flight in each lane (flying, slow, trying, probing), the queue
  and how it was found, the slow regions waiting, and each tuner's test in
  progress or its last verdict. While slow work fills the queue, the slow line
  says so ("filling the queue: everything's been tried and nothing is fresh;
  probes first on 8 slots"); once probing has begun, a line shows the probes out, how far the
  current pass over the slow regions has got, and how many came back fresh
- the source and destination disks (model, interface, rates, the size of each
  op, time per read, queue depth, the disk's own error and retry counters). The
  source's size per op should match the chunk: if it's smaller, something
  below cut the reads up
- one progress bar per file in flight (`[------->....]`), furthest along
  first, so the bars step down. Files that are quarantined (paused), or parked with no read in flight,
  are grayed out, and a file quarantined for 8 frames in a row (2 seconds)
  moves to the bottom. Files in the slow lane show normally. Rates have one
  decimal and are padded to three digits (" 90.4 kB/s"), so the column never
  moves; then what each file has left to copy (the number the slow lane
  picks files by) in MB with thousands commas (kB under 1 MB), as wide as
  99 TB, over its size, short: "2,200 MB /   3.4 GB", always one decimal and
  padded so the column stays right-aligned. Each column is aligned down the list; a long path keeps its folders from the top and loses the
  middle of the file name (start and extension stay). A file that was slow and is reading fresh data again is
  green, and goes gray again if it drops back into old data
- with a spinning source, the phase (sweep, gentle return, grind), what's
  been skipped, and the next skip, in place of the readers' lines
- with a spinning destination, the buffer (RAM, scratch, the subtree being
  read) and the layout
- a line for a disk in the problem state
- with a scan of a healthy SSD (v8), in place of the lanes: the reads in
  flight against the number wanted and, when short, which limit held them
  back (no free buffer, open-file cap, no unread bytes, workers behind); the
  tuner for that number, which waits rather than measure while short; the
  workers, how busy they are, and the read buffers in use; qclone's own read
  rate beside the whole disk's; the files oldest-opened first, each with its
  window of reads; and the stall count
- the error count, the error file, and the last error

The display always goes to `/dev/tty`; nothing goes to stdout. With no
terminal (a script, cron), nothing is shown, and the exit status and the error
file say how the copy went. `--plain` puts a status line on the terminal every
10 seconds instead of the full screen.

## Flags

```
-j, --readers N      flying reads at the start (default 4); raised 4 at a time
                     while that makes them faster
    --max-readers N  most flying reads, if you want a limit (default: none;
                     they're raised only while that pays; 256 at most)
    --slow-lane N    keep N reads of slow regions going (default: measured, from
                     4, at most the queue less 8, or half a queue of 16 or
                     less); 0: no slow lane
    --queue N        most reads in flight in all, which with the default chunk
                     is commands to the drive (default: measured at the start
                     on fresh data, else 32)
    --no-lanes       read every region alike, files in order, --readers at a
                     time with one read each (rclone's way, to compare)
    --chunk SIZE     bytes per read, e.g. 64K, 4M (default: the largest read the
                     source disk takes in one command, at most 256K; measured
                     from the disk's counters when it doesn't say)
    --order ORDER    hash (default), dfs or dirent: the order files go in, to an SSD
    --fixed          don't tune: keep --readers and --slow-lane as given
    --layout L       finder or unix: the order files land on a spinning
                     destination (default: finder on APFS and HFS+, else unix)
    --buffer SIZE    RAM for reading ahead of the writer, e.g. 16G
    --scratch FOLDER a folder on a spare SSD for what the RAM can't hold
    --medium-src ssd|hdd, --medium-dst ssd|hdd
                     override what a disk says it is
    --no-erc         don't cap a spinning source's error recovery
    --verify         read each file back past the cache and check it
    --survey         report how a folder's files sit on their disk; no copy
    --errors FILE    where errors go (default: <timestamp>-qclone-errors.txt here)
    --rescue         install files with unreadable spots, zeros there (listed in the
                     error file; a later run tries those spots again)
    --cached         read and write through the OS file cache
    --plain          no full-screen display: a status line every 10 seconds,
                     on the terminal
    --no-color       no colors (NO_COLOR is honored too)
    --simulate degraded|failing|bridged|spinning|weak
                     pretend the source is a degraded SSD (for a demo or a test);
                     "failing" adds some sectors that can't be read; "bridged"
                     is one behind a bridge that cuts reads into 64K commands,
                     32 at a time in the drive; "spinning" is a spinning disk,
                     "weak" one with weak spots that stall it
```

Flags may go anywhere on the line, as with rclone. Ctrl-C stops cleanly: reads
already in flight finish, and partial files are removed. A second Ctrl-C quits
at once.

## Installing

```
brew install qrux/tap/qclone
```

Homebrew builds it from the release's source on your Mac, with the C compiler
from Xcode's command line tools; the chunker library (`vendor/qachunk`) comes
in the same source. Releases are published with `make release VERSION=x.y.z`;
see `packaging/homebrew/`.

## Building and trying it

```
make build       # build/qclone and the demo-data generator
make test        # all tests, built with the address and undefined-behavior sanitizers
make race        # all tests again under the thread sanitizer
make linux-check # compile everything for Linux (x86-64 and arm64, with zig cc)
make ceilings DIR=/path/to/scratch   # the drive's and the processor's ceilings, and a scan judged against them
make demo        # ~1 GB copy on a simulated degraded SSD, to watch the tuner work
make demo-spinning # the same tree from a simulated spinning disk with weak spots,
                 # onto a destination treated as spinning: the three phases
make survey VOL=/path/to/folder   # extents, gaps, and S against disk order
make scan DIR=/path/to/folder   # the read-only duplication scan, logged
make mask-study DIR=/path/to/folder   # the masks compared; the block lands in _logs
make qachunk-sync  # take ~/proj/qrux/qachunk's main into vendor/qachunk
make qachunk-check # vendor/qachunk is qachunk's main, unchanged
make tuner-diag  # the tuners' decisions on the demo tree, through simulated drives
make demo-fixed  # the same copy the way rclone does it: 4 files at once, one 1M read each
make demo-rescue # a failing drive: a plain pass, then a --rescue pass
make install     # refuses: qclone is installed only through Homebrew (release, then brew upgrade)
make release VERSION=x.y.z   # tag, and publish the formula to the Homebrew tap
make brew-check  # install from the tap exactly as a user would
```

The simulated drive (`--simulate degraded`) treats any path component starting
with "old" as slow (0.6 MB/s per read, 8 MB/s for the whole drive), along with
about 30% of the 32 MiB regions inside big files. Everything else is fast (500
MB/s). Data really is copied; only the timing is simulated. `--simulate failing`
also makes about one 4 KiB sector in 6000 of the slow regions unreadable (each
failed read takes 200 ms, as on a real drive). `--simulate bridged` is a
degraded SATA SSD behind a bridge: reads are cut into 64 KiB commands, the
drive works on 32 at a time while the rest wait in the host's queue, old data
comes at about 4 MB/s and never under 60 ms a command, fresh data at 400 MB/s,
and inside the drive the two are served apart.

## Limits

- Local to local only: no cloud remotes.
- macOS first; Linux builds (disk counters from /sys/block, extents from
  FIEMAP) but its tests haven't been run there yet.
- Written in C since v8 (it was Go through v7.3); the chunker and BLAKE3 are
  the `qachunk` library RevFS links too.
- Copied since v6: extended attributes (and with them resource forks and
  Finder tags). Not copied: ACLs, file flags, ownership, hard links (each link
  becomes its own file), symlink times, and the attributes of symlinks.
- exFAT keeps attributes as `._` files; qclone doesn't work around that.
- A destination file with unreadable spots stays unfinished until you add
  `--rescue`. The hidden `.part`, `.map` and `.bad` files stay in the
  destination until the file is whole.

## License

Copyright © 2026 Qrux. qclone was created by Qrux.

Licensed under the Apache License, Version 2.0 ([LICENSE](LICENSE)). Anyone who
distributes qclone, or a version changed from it, must include the attribution in
[NOTICE](NOTICE) (section 4(d) of the license).
