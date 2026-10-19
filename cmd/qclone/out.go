package main

import (
	"fmt"
	"io"
	"os"
	"runtime/debug"

	"qclone/internal/exit"
	"qclone/internal/tty"
	"qclone/internal/ui"
)

// Where qclone's output goes (spec qclone-v7.3 8.9, as amended by Q): its own
// output to the terminal's /dev/tty, and only when that's a terminal; with
// none, nothing. stderr carries only refusal and bad-usage lines, when
// there's no terminal (refuse). stdout carries only --help and --version
// (toStdout), so the release script and Homebrew's test can read the
// version. Nothing else in qclone writes either; a test checks the source.

// openTTY is the terminal, or nil; tests replace it.
var openTTY = tty.Open

// refuse reports why qclone won't start, and returns its exit status. With
// a terminal, the lines go there, followed by the paths of the arguments
// they name; with none, the lines alone go to stderr, since they name
// flags, arguments by number and at most a volume's mount point, never
// anything inside a volume. Either way one more line says --help lists the
// codes, and the usage text isn't printed. This is the only place qclone
// writes to stderr.
func refuse(term io.Writer, r *exit.Refusal) int {
	w := term
	if w == nil {
		w = os.Stderr
	}
	for _, l := range r.Lines {
		fmt.Fprintln(w, l)
	}
	if term != nil {
		for _, l := range r.Paths {
			fmt.Fprintln(w, l)
		}
	}
	fmt.Fprintln(w, exit.HelpLine)
	return r.Code
}

// toStdout prints --help's or --version's text. It's the only place qclone
// writes to stdout (Q's amendment to qclone-v7.3: those two are the
// exceptions to "nothing on stdout").
func toStdout(s string) { os.Stdout.WriteString(s) }

// say writes to the terminal, when there is one.
func say(term io.Writer, format string, a ...interface{}) {
	if term != nil {
		fmt.Fprintf(term, format, a...)
	}
}

const usage = `usage: qclone [flags] SRC [SRC...] DST
       qclone --survey [--layout L] FOLDER
       qclone --scan [flags] FOLDER [FOLDER...]
       qclone --mask-study [flags] FOLDER [FOLDER...]
       qclone --remove-revfs-xattrs [--apply] [flags] FOLDER [FOLDER...]

Copies each SRC into the directory DST (created if missing):
  qclone /path/to/source  DST    copies the directory: DST/source/...
  qclone /path/to/source/ DST    copies what's inside it: DST/...
Files already at DST with the same size and modification time are skipped.

Each disk is solid state (ssd) or spinning (hdd), from what it says:
  ssd -> ssd  read as below (lanes, tries, probes), written anywhere
  ssd -> hdd  one writer, through the files in layout order; reads run ahead
  hdd -> ssd  the source read in disk order, flat out; written anywhere
  hdd -> hdd  disk order into a buffer, a subtree at a time; written in order

Extended attributes are copied, all but old user.qrux.revfs.* hash records.
Anything not finished wears Finder's yellow tag.

flags:
Reading an SSD: each 32 MiB of a file is a region, judged by its reads: fresh
while they come back within 50 ms, slow (quarantined) once one doesn't. Once
there's nothing new to look at, 8 slots probe slow regions again, oldest
verdict first, in case they read fast now.

  -j, --readers N      flying reads at the start (default 4): reads of fresh
                       regions. Raised 4 at a time while that makes them faster
      --max-readers N  most flying reads, if you want a limit (default: none;
                       they're raised only while that pays; 256 at most)
      --slow-lane N    keep N reads of slow regions going, measured otherwise
                       (from 4, at most the queue length less 8, or half a
                       queue of 16 or less); 0: none
      --queue N        most reads in flight in all, which with the default
                       chunk is commands to the drive (default: measured at
                       the start on fresh data, else 32)
      --no-lanes       read every region alike, files in order, --readers at a
                       time with one read each (rclone's way, to compare)
      --chunk SIZE     bytes per read, e.g. 64K, 4M (default: the largest read
                       the source disk takes in one command, at most 256K, so
                       one read is one command; when the disk doesn't say,
                       its own counters show it, and the chunk shrinks to fit)
      --order ORDER    to an SSD: hash (default): by a hash of each path, among
                       the next 1,024 files found, to mix old and new data;
                       dfs: depth first, names sorted; dirent: depth first, as
                       the disk lists them
      --fixed          don't tune: keep --readers and --slow-lane as given

Spinning disks:
      --layout L       the order files land on a spinning destination: finder
                       (each folder's files in Finder's order, then its
                       folders) or unix (names byte by byte, files and folders
                       together). Default: finder on APFS and HFS+, else unix
      --buffer SIZE    RAM for reading ahead of the writer, e.g. 16G (default:
                       the smaller of free and half of available memory)
      --scratch FOLDER a folder on a spare SSD for what the RAM can't hold
      --medium-src ssd|hdd, --medium-dst ssd|hdd
                       override what a disk says it is (enclosures and RAID
                       controllers can say the wrong thing)
      --no-erc         don't cap a spinning source's error recovery at 7 s
                       (smartctl -l scterc,70,70, tried when smartctl is there)
A spinning source is read in three phases: a sweep in disk order that skips
past any read slower than 0.5 s; a gentle return to what was skipped; then a
grind of what still fails. A disk that shows a problem (a read error, its own
error counters moving, a stall) gets nothing written to it; a destination
with a problem stops the copy.

      --verify         read each file back from the destination, past the
                       cache, and check it against what was written
      --errors FILE    where errors go (default: <timestamp>-qclone-errors.txt
                       here)
      --rescue         install files that have unreadable spots, with zeros
                       there (each spot is listed in the error file; a later
                       run tries those spots again)
      --cached         read and write through the OS file cache
      --plain          no full-screen display: a status line every 10 seconds
                       on the terminal
      --no-color       no colors
      --simulate degraded|failing|bridged|spinning|weak
                       pretend the source is a degraded SSD (for a demo or a
                       test); "failing" adds some sectors that can't be read;
                       "bridged" is one behind a bridge that cuts reads into
                       64K commands, 32 at a time in the drive; "spinning" is
                       a spinning disk with files scattered over it; "weak"
                       adds weak spots that stall it
      --survey         don't copy: report how FOLDER's files sit on their disk
                       (extents, gaps, how far the layout is from disk order)
      --version        print the version and exit
  -h, --help           this help

An interrupted copy resumes: rerun the same command and each file carries on
from where it stopped. A spot the source can't read is narrowed down to 4 KiB;
without --rescue that file isn't installed, and a rerun retries just its
unreadable spots.

Scanning (writes nothing in the folders it reads):
      --scan           don't copy: count how much of the folders' data is
                       duplicated, by whole files and by chunks, as RevFS
                       would store it. Volumes must be mounted noatime (or
                       read-only). Counts, sizes and extensions on the
                       terminal; files are listed only in --duplog's file
      --duplog FILE    also write every duplicated file's paths to FILE (JSON
                       Lines; queries in queries/duplog/: most-copies.jq,
                       most-wasted.jq, biggest.jq). If the scan stops
                       early, FILE is still written, marked partial
      --files-only     whole files only: faster, but chunk sharing isn't
                       measured. Run a full scan once per drive
      --cross-mounts   enter other volumes under a folder
      --ignore-noatime scan a volume not mounted noatime anyway; reading may
                       change access times
      --buffer SIZE    the memory budget: the scan stops at it (default: half
                       of available memory)
      --mask-study     don't copy or scan: compare FastCDC's candidate masks
                       on the folders' data; numbers only
      --create-fastcdc-mask-stats FILE
                       with --mask-study: also write its numbers to FILE

Removing old hash records (the one mode that changes the folders it's given):
      --remove-revfs-xattrs
                       count the user.qrux.revfs.* attributes (old hash
                       records) under the folders; with --apply, remove them.
                       Nothing else is touched; symlinks are never followed;
                       a volume mounted read-only is refused
      --apply          with --remove-revfs-xattrs: remove, not just count

Errors never go to the terminal; they go to the error file, which is only
created if there is an error. Everything else qclone prints goes to the
terminal (/dev/tty) and never to standard output, except this help and
--version, which go to standard output: with no terminal it prints nothing
else, and the exit status says how it went.

Exit status:
  0    done
  1    done, with errors: files that couldn't be read or copied, or changed
       while read, or attributes --remove-revfs-xattrs couldn't remove (the
       error file lists them)
  2    bad usage: an unknown flag, a bad value, or a missing or extra argument
  3    --scan or --mask-study stopped at its memory budget (see --buffer);
       what it had is written, marked partial
  4    stopped by an internal error (details in the error file)
  10   refused: a volume isn't mounted noatime (or read-only); remount it
       noatime as the message says, or pass --ignore-noatime
  11   refused: an output (--duplog, --create-fastcdc-mask-stats, --errors,
       or the default error file here) would be inside a folder given
  12   refused: --duplog or --create-fastcdc-mask-stats names a file that
       already exists
  13   refused: an output can't be created
  14   refused: one folder given is inside another
  15   refused: a folder given isn't a folder, or can't be opened
  16   refused: flags that don't go together (a copying flag with --scan,
       two modes at once, --apply without --remove-revfs-xattrs, ...)
  17   refused: --buffer leaves no room for the SSD hold (give 1.25G or more)
  18   refused: --remove-revfs-xattrs on a volume mounted read-only
  19   refused: a source doesn't exist, or isn't a file, folder or link
  20   refused: the destination exists and isn't a folder
  21   refused: copying into itself (the destination inside a source, a
       source inside the destination, or a source onto itself)
  22   refused: two sources would be copied to the same place
  130  stopped (Ctrl-C, SIGTERM or SIGHUP); --scan and --mask-study write
       what they had, marked partial
A refusal changes nothing and creates nothing. Its reason goes to the
terminal, or with no terminal to stderr as a short line that names no
path but, at most, a volume's mount point.
`

var quote = ui.ShellQuote

// crashTo sends a crash's traceback (an unrecovered panic, a fatal error,
// SIGQUIT) to the error file as well as stderr, when the user named one with
// --errors: on a terminal, the full-screen display can hide stderr. The
// file is created now, through the mode's own checks, rather than at the
// first error. open is the mode's ErrorFile.
func crashTo(named string, open func() (*os.File, error)) {
	if named == "" {
		return
	}
	if f, err := open(); err == nil {
		debug.SetCrashOutput(f, debug.CrashOptions{})
	}
}
