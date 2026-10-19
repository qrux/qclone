package main

// Channels with no terminal (spec qclone-v7.3 8.9, 10.13, 10.16, 10.17,
// 10.21): the binary runs in a new session with no controlling terminal, so
// /dev/tty can't be opened. A run that isn't refused prints nothing at all,
// on stdout or stderr, and still writes the files it was asked for.

import (
	"bufio"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"qclone/internal/exit"
)

// TestNoTerminalScan: a successful scan prints nothing, exits 0 and writes
// its dup log; the error file isn't made, since there were no errors.
func TestNoTerminalScan(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	smallTree(t, root)
	dup, errs := filepath.Join(tmp, "dup.jsonl"), filepath.Join(tmp, "errs.txt")
	for _, extra := range [][]string{nil, {"--files-only"}} {
		os.Remove(dup)
		args := append([]string{"--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors", errs}, extra...)
		r := runNoTTY(t, bin, tmp, append(args, root)...)
		if r.code != exit.OK {
			t.Errorf("%q: exit status %d, want 0", extra, r.code)
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("%q: stdout %q and stderr %q, want both empty", extra, r.stdout, r.stderr)
		}
		h := dupHeader(t, dup)
		if h["complete"] != true {
			t.Errorf("%q: the dup log's header says complete %v", extra, h["complete"])
		}
		if n := countLines(t, dup); n < 3 {
			t.Errorf("%q: the dup log has %d lines; want the header, the duplicate's entry and the footer", extra, n)
		}
		noErrorLines(t, errs, fmt.Sprintf("%q", extra))
	}
}

func countLines(t *testing.T, path string) int {
	t.Helper()
	f, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 1<<20), 1<<26)
	n := 0
	for sc.Scan() {
		var v map[string]interface{}
		if err := json.Unmarshal(sc.Bytes(), &v); err != nil {
			t.Errorf("line %d of the dup log isn't JSON: %v", n+1, err)
		}
		n++
	}
	return n
}

// TestNoTerminalCopy: a successful copy prints nothing and exits 0, plain,
// with --plain and with a simulated degraded source (6.9, 10.16).
func TestNoTerminalCopy(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	src := filepath.Join(tmp, "src")
	smallTree(t, src)
	for i, extra := range [][]string{nil, {"--plain"}, {"--simulate", "degraded"}} {
		dst := filepath.Join(tmp, "dst"+itoa3(i))
		args := append([]string{"--errors", filepath.Join(tmp, "errs.txt")}, extra...)
		r := runNoTTY(t, bin, tmp, append(args, src, dst)...)
		if r.code != exit.OK {
			t.Errorf("%q: exit status %d, want 0", extra, r.code)
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("%q: stdout %q and stderr %q, want both empty", extra, r.stdout, r.stderr)
		}
		if _, err := os.Stat(filepath.Join(dst, "src", "b", "c", "three")); err != nil {
			t.Errorf("%q: the copy didn't happen: %v", extra, err)
		}
	}
	noErrorLines(t, filepath.Join(tmp, "errs.txt"), "copies")
}

// noErrorLines: a named error file (made at the start now, so a crash's
// traceback can go there) holds nothing but its header and footer after a
// run with no errors.
func noErrorLines(t *testing.T, path, what string) {
	t.Helper()
	b, err := os.ReadFile(path)
	if err != nil {
		return // not made at all is fine too
	}
	for _, l := range strings.Split(strings.TrimSpace(string(b)), "\n") {
		if !strings.HasPrefix(l, "#") {
			t.Errorf("%s: the error file holds %q after a run with no errors", what, l)
		}
	}
}

// TestNoTerminalSurvey: --survey prints nothing and exits 0 (6.10, 10.21).
func TestNoTerminalSurvey(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	smallTree(t, root)
	r := runNoTTY(t, bin, tmp, "--survey", root)
	if r.code != exit.OK {
		t.Errorf("exit status %d, want 0", r.code)
	}
	if r.stdout != "" || r.stderr != "" {
		t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
	}
}

// TestNoTerminalRemove: --remove-revfs-xattrs, counting and with --apply,
// on a folder with no records prints nothing and exits 0 (10.17).
func TestNoTerminalRemove(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	smallTree(t, root)
	before := listing(t, tmp)
	var made []string
	for i, extra := range [][]string{nil, {"--apply"}} {
		name := fmt.Sprintf("errs%d.txt", i)
		made = append(made, name)
		args := append([]string{"--remove-revfs-xattrs", "--errors", filepath.Join(tmp, name)}, extra...)
		r := runNoTTY(t, bin, tmp, append(args, root)...)
		if r.code != exit.OK {
			t.Errorf("%q: exit status %d, want 0", extra, r.code)
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("%q: stdout %q and stderr %q, want both empty", extra, r.stdout, r.stderr)
		}
	}
	for _, name := range made { // the named error files, made at the start
		noErrorLines(t, filepath.Join(tmp, name), "--remove-revfs-xattrs")
		os.Remove(filepath.Join(tmp, name))
	}
	if after := listing(t, tmp); strings.Join(before, "\n") != strings.Join(after, "\n") {
		t.Errorf("--remove-revfs-xattrs made or removed files:\nbefore %q\nafter  %q", before, after)
	}
}

// TestNoTerminalRefusalNamesNoPath: refusals that name roots and sources
// put only the short lines on stderr, with no path in them; a root's name
// that holds a control byte doesn't reach stderr either (5.1.8, 10.7).
func TestNoTerminalRefusalNamesNoPath(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "odd \x1b[31m name's")
	smallTree(t, root)
	file := filepath.Join(root, "a", "two.txt")
	forbid := append(pathsOf(tmp), "odd", "two.txt", "\x1b")
	for _, c := range []struct {
		code int
		args []string
	}{
		{exit.NotDir, []string{"--scan", "--ignore-noatime", file}},
		{exit.Nested, []string{"--scan", "--ignore-noatime", root, filepath.Join(root, "b")}},
		{exit.Inside, []string{"--scan", "--ignore-noatime", "--duplog", filepath.Join(root, "d.jsonl"), root}},
		{exit.Source, []string{filepath.Join(root, "missing"), filepath.Join(tmp, "dst")}},
		{exit.Into, []string{root, filepath.Join(root, "dst")}},
		{exit.NotDir, []string{"--survey", file}},
		{exit.Usage, []string{"--scratch", file, root, filepath.Join(tmp, "dst")}},
	} {
		r := runNoTTY(t, bin, tmp, c.args...)
		checkRefusal(t, r, c.code, forbid...)
	}
}
