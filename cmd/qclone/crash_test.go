package main

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"
)

// A crash's traceback goes to the error file the user named, not only to
// stderr, which the full-screen display can hide (Q): SIGQUIT halfway
// through a scan and a copy leaves the goroutines' stacks in the --errors
// file. Without --errors nothing is made at the start.
func TestCrashTracebackToNamedErrorFile(t *testing.T) {
	plain, _ := binaries(t)
	base := realTemp(t)
	root := filepath.Join(base, "tree")
	sizes := map[string]int{}
	for i := 0; i < 40; i++ {
		sizes[fmt.Sprintf("d%d/f%02d.bin", i%4, i)] = 6 << 20
	}
	writeTree(t, root, sizes)
	for _, c := range []struct {
		name string
		args []string
	}{
		{"scan", []string{"--scan", "--ignore-noatime", "--errors", filepath.Join(base, "scan-errors.txt"), root}},
		{"copy", []string{"--simulate", "degraded", "--errors", filepath.Join(base, "copy-errors.txt"), root + "/", filepath.Join(base, "dst")}},
	} {
		cmd := newNoTTYCmd(plain, base, c.args...)
		if err := cmd.Start(); err != nil {
			t.Fatal(err)
		}
		time.Sleep(400 * time.Millisecond)
		cmd.Process.Signal(syscall.SIGQUIT)
		cmd.Wait()
		errPath := c.args[len(c.args)-2]
		if c.name == "copy" {
			errPath = c.args[3]
		}
		b, err := os.ReadFile(errPath)
		if err != nil {
			t.Fatalf("%s: no error file: %v", c.name, err)
		}
		if !strings.HasPrefix(string(b), "# qclone errors") || !strings.Contains(string(b), "SIGQUIT") || !strings.Contains(string(b), "goroutine ") {
			t.Errorf("%s: the error file holds no traceback:\n%.600s", c.name, b)
		}
	}
	// No --errors: nothing at the start, as before (made only at the first error).
	dir := t.TempDir()
	r := runNoTTY(t, plain, dir, "--scan", "--ignore-noatime", "--buffer", "4G", filepath.Join(root, "d0"))
	if r.code != 0 {
		t.Fatalf("exit %d", r.code)
	}
	if ents, _ := os.ReadDir(dir); len(ents) != 0 {
		t.Errorf("a clean scan without --errors left %d files", len(ents))
	}
}
