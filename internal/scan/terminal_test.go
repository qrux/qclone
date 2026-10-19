package scan

import (
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"testing"

	"qclone/internal/ui"
)

// csi matches the display's own escape sequences.
var csi = regexp.MustCompile(`\x1b\[[0-9;]*[A-Za-z]`)

// The terminal (10.13): a root whose path holds an escape character and a '
// is shown quoted by 5.17.8, and nothing but the display's own sequences
// reaches the terminal; the records lines name the real folders, one
// command for one root and for three, and leave out a root on a read-only
// volume, with its line.
func TestTerminalQuotingAndRecords(t *testing.T) {
	base := t.TempDir()
	odd := filepath.Join(base, "it's \x1b[31mred")
	plain1 := filepath.Join(base, "plain one")
	plain2 := filepath.Join(base, "plain two")
	for i, r := range []string{odd, plain1, plain2} {
		write(t, filepath.Join(r, "f.bin"), gen(uint64(500+i), 1000))
		writeRecord(t, filepath.Join(r, "f.bin"))
	}
	// One root.
	_, _, term, err := run(t, opts(newRecorder(t, base), t.TempDir(), odd))
	if err != nil {
		t.Fatal(err)
	}
	if strings.ContainsRune(csi.ReplaceAllString(term, ""), 0x1b) {
		t.Errorf("an escape character reached the terminal outside the display's sequences:\n%q", term)
	}
	q := ui.ShellQuote(odd)
	if !strings.HasPrefix(q, "$'") || !strings.Contains(term, "root 1 "+q) {
		t.Errorf("the root isn't shown as %s:\n%s", q, term)
	}
	if !strings.Contains(term, "records: 1 file carry user.qrux.revfs.* attributes") || !strings.Contains(term, "to remove them:  qclone --remove-revfs-xattrs --apply "+q+"\n") {
		t.Errorf("the records lines for one root:\n%s", term)
	}
	// Three roots: one command, the roots with records in argument order.
	_, _, term, err = run(t, opts(newRecorder(t, base), t.TempDir(), plain1, odd, plain2))
	if err != nil {
		t.Fatal(err)
	}
	want := "to remove them:  qclone --remove-revfs-xattrs --apply " + ui.ShellQuote(plain1) + " " + q + " " + ui.ShellQuote(plain2) + "\n"
	if !strings.Contains(term, want) || !strings.Contains(term, "records: root 1: 1 file; root 2: 1 file; root 3: 1 file") {
		t.Errorf("the records lines for three roots:\n%s", term)
	}
	// Root 2 on a read-only volume: left out of the command, with its line.
	rec := newRecorder(t, base)
	rec.volumes[odd] = Volume{Type: "apfs", ReadOnly: true, MountPoint: "/Volumes/RO"}
	_, _, term, err = run(t, opts(rec, t.TempDir(), plain1, odd, plain2))
	if err != nil {
		t.Fatal(err)
	}
	want = "to remove them:  qclone --remove-revfs-xattrs --apply " + ui.ShellQuote(plain1) + " " + ui.ShellQuote(plain2) + "\n"
	if !strings.Contains(term, want) || !strings.Contains(term, "root 2's volume is mounted read-only; remount it read-write to remove them") {
		t.Errorf("a read-only root's records:\n%s", term)
	}
	// None: "records: none".
	clean := filepath.Join(base, "clean")
	write(t, filepath.Join(clean, "g.bin"), gen(510, 100))
	_, _, term, _ = run(t, opts(newRecorder(t, base), t.TempDir(), clean))
	if !strings.Contains(term, "records: none") || strings.Contains(term, "to remove them") {
		t.Errorf("no records:\n%s", term)
	}
}

// No helpers (10.8): with a fake qclone-sign and a fake smartctl first on
// PATH, a scan and a study complete and neither is started.
func TestNoHelpers(t *testing.T) {
	base := t.TempDir()
	bin := filepath.Join(base, "bin")
	marker := filepath.Join(base, "started")
	for _, n := range []string{"qclone-sign", "smartctl"} {
		write(t, filepath.Join(bin, n), []byte("#!/bin/sh\ntouch "+marker+"\n"))
		os.Chmod(filepath.Join(bin, n), 0o755)
	}
	t.Setenv("PATH", bin+string(os.PathListSeparator)+os.Getenv("PATH"))
	root := filepath.Join(base, "tree")
	spinTree(t, root, 6)
	for _, m := range []Mode{Full, Study, FilesOnly} {
		for _, medium := range []string{"ssd", "hdd"} {
			o := opts(newRecorder(t, root), t.TempDir(), root)
			o.Mode, o.MediumSrc = m, medium
			if _, res, term, err := run(t, o); err != nil || res.Code != 0 {
				t.Fatalf("mode %d %s: %v, exit %d\n%s", m, medium, err, res.Code, term)
			}
		}
	}
	if _, err := os.Stat(marker); err == nil {
		t.Fatal("a helper was started")
	}
}
