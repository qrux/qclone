package main

// --help and --version (spec qclone-v7.3 5.20.4-6, 10.19, as amended by Q:
// these two are the only things qclone prints on stdout, with or without a
// terminal, and they exit 0 with nothing on stderr).

import (
	"path/filepath"
	"strings"
	"testing"
)

// exitSection is 5.20.5's exit-status section, with the paragraph before
// "Exit status:" as Q's amendment has it (help and --version go to
// standard output).
const exitSection = `Errors never go to the terminal; they go to the error file, which is only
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

// usageLines are 5.20.6's new usage lines.
var usageLines = []string{
	"       qclone --scan [flags] FOLDER [FOLDER...]",
	"       qclone --mask-study [flags] FOLDER [FOLDER...]",
	"       qclone --remove-revfs-xattrs [--apply] [flags] FOLDER [FOLDER...]",
}

// TestHelpText: --help prints the whole help on stdout, ending with 5.20.5's
// exit-status section exactly, with the usage lines and the two sections of
// 5.20.6 before it; exit 0, nothing on stderr, with no terminal.
func TestHelpText(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	for _, flag := range []string{"--help", "-h"} {
		r := runNoTTY(t, bin, tmp, flag)
		if r.code != 0 {
			t.Errorf("%s: exit status %d, want 0", flag, r.code)
		}
		if r.stderr != "" {
			t.Errorf("%s: stderr %q, want empty", flag, r.stderr)
		}
		if r.stdout != usage {
			t.Errorf("%s: stdout isn't the help text", flag)
		}
	}
	if !strings.HasSuffix(usage, "\n\n"+exitSection) {
		i := strings.Index(usage, "Errors never go to the terminal")
		got := "(missing)"
		if i >= 0 {
			got = usage[i:]
		}
		t.Errorf("the help's exit-status section isn't 5.20.5's, as amended; it reads:\n%s", got)
	}
	for _, code := range []string{"\n  17   refused: --buffer", "\n  18   refused: --remove-revfs-xattrs"} {
		if !strings.Contains(usage, code) {
			t.Errorf("the help doesn't list %q", strings.TrimSpace(code))
		}
	}
	head := usage[:strings.Index(usage, "\n\n")]
	for _, l := range usageLines {
		if !strings.Contains(head+"\n", l+"\n") {
			t.Errorf("the usage lines at the top lack %q", l)
		}
	}
	// 5.20.6's sections: the wording may change, the facts can't; each flag
	// is there, in its section, and both come before "Exit status:".
	scanning := strings.Index(usage, "\nScanning (writes nothing in the folders it reads):\n")
	removing := strings.Index(usage, "\nRemoving old hash records (the one mode that changes the folders it's given):\n")
	exitAt := strings.Index(usage, "\nExit status:\n")
	if scanning < 0 || removing < 0 || !(scanning < removing && removing < exitAt) {
		t.Fatalf("the Scanning and Removing old hash records sections aren't there, in order, before Exit status (at %d, %d, %d)", scanning, removing, exitAt)
	}
	for _, want := range []string{"--scan ", "--duplog FILE", "--files-only", "--cross-mounts", "--ignore-noatime", "--buffer SIZE", "--mask-study", "--create-fastcdc-mask-stats FILE", "queries/duplog/", "marked partial", "mounted noatime"} {
		if !strings.Contains(usage[scanning:removing], want) {
			t.Errorf("the Scanning section lacks %q", want)
		}
	}
	for _, want := range []string{"--remove-revfs-xattrs", "user.qrux.revfs.*", "--apply", "symlinks are never followed", "read-only is refused"} {
		if !strings.Contains(usage[removing:exitAt], want) {
			t.Errorf("the Removing old hash records section lacks %q", want)
		}
	}
	for _, gone := range []string{"--no-sign", "--sign-bench", "--mtime-probe"} {
		if strings.Contains(usage, gone) {
			t.Errorf("the help still lists %s, which is gone (6.4, 6.11)", gone)
		}
	}
}

// TestVersionStdout: --version prints "qclone ..." on stdout and exits 0,
// nothing on stderr, with no terminal (Homebrew's test and the release
// script read it there).
func TestVersionStdout(t *testing.T) {
	bin, _ := binaries(t)
	r := runNoTTY(t, bin, realTemp(t), "--version")
	if r.code != 0 || r.stderr != "" {
		t.Errorf("--version: exit %d, stderr %q; want 0, empty", r.code, r.stderr)
	}
	if !strings.HasPrefix(r.stdout, "qclone ") || strings.Count(r.stdout, "\n") != 1 || !strings.HasSuffix(r.stdout, "\n") {
		t.Errorf("--version printed %q, want one line \"qclone ...\"", r.stdout)
	}
	// --version wins over a mode and its arguments, and over a bad flag value.
	tmp := realTemp(t)
	r = runNoTTY(t, bin, tmp, "--version", "--scan", filepath.Join(tmp, "missing"))
	if r.code != 0 || !strings.HasPrefix(r.stdout, "qclone ") || r.stderr != "" {
		t.Errorf("--version --scan: exit %d, stdout %q, stderr %q", r.code, r.stdout, r.stderr)
	}
}
