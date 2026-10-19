package main

// Helpers for the tests that run the built qclone binary (spec qclone-v7.3
// 10.7, 10.13, 10.15, 10.16, 10.19, 10.21): building it once per test run,
// running it with no terminal or with a pseudo-terminal, small trees to
// work on, and the checks every refusal must pass.

import (
	"bytes"
	"fmt"
	"math/rand"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"qclone/internal/exit"
)

// binDir holds the binaries the tests build; TestMain removes it.
var binDir string

func TestMain(m *testing.M) {
	code := m.Run()
	if binDir != "" {
		os.RemoveAll(binDir)
	}
	os.Exit(code)
}

var (
	buildOnce          sync.Once
	plainBin, panicBin string
	buildErr           error
)

// binaries builds qclone twice, once plain and once with the test hook
// that panics part way (-X main.testHook=panic), and returns their paths.
// They're built once per test binary run, in parallel.
func binaries(t *testing.T) (plain, panicky string) {
	t.Helper()
	buildOnce.Do(func() {
		dir, err := os.MkdirTemp("", "qclone-bin-")
		if err != nil {
			buildErr = err
			return
		}
		binDir = dir
		out, err := exec.Command("go", "env", "GOMOD").Output()
		if err != nil {
			buildErr = fmt.Errorf("go env GOMOD: %v", err)
			return
		}
		src := filepath.Join(filepath.Dir(strings.TrimSpace(string(out))), "cmd", "qclone")
		build := func(out string, extra ...string) error {
			args := append([]string{"build", "-buildvcs=false", "-o", out}, extra...)
			args = append(args, "./")
			cmd := exec.Command("go", args...)
			cmd.Dir = src
			if b, err := cmd.CombinedOutput(); err != nil {
				return fmt.Errorf("go %s: %v\n%s", strings.Join(args, " "), err, b)
			}
			return nil
		}
		plainBin = filepath.Join(dir, "qclone")
		panicBin = filepath.Join(dir, "qclone-panic")
		errs := make(chan error, 2)
		go func() { errs <- build(plainBin) }()
		go func() { errs <- build(panicBin, "-ldflags", "-X main.testHook=panic") }()
		for i := 0; i < 2; i++ {
			if err := <-errs; err != nil && buildErr == nil {
				buildErr = err
			}
		}
	})
	if buildErr != nil {
		t.Fatalf("building qclone: %v", buildErr)
	}
	return plainBin, panicBin
}

// result is one run of the binary.
type result struct {
	code           int
	stdout, stderr string
	tty            string // what it wrote on the pseudo-terminal, \r removed
}

// childEnv is the environment for a run: TERM set, so a terminal run looks
// like a real one, and NO_COLOR unset.
func childEnv() []string {
	var env []string
	for _, kv := range os.Environ() {
		if strings.HasPrefix(kv, "TERM=") || strings.HasPrefix(kv, "NO_COLOR=") {
			continue
		}
		env = append(env, kv)
	}
	return append(env, "TERM=xterm-256color")
}

// runNoTTY runs bin in a new session with no controlling terminal, so
// /dev/tty can't be opened, in dir, with stdin from /dev/null and stdout and
// stderr captured.
func runNoTTY(t *testing.T, bin, dir string, args ...string) result {
	t.Helper()
	cmd := newNoTTYCmd(bin, dir, args...)
	var so, se bytes.Buffer
	cmd.Stdout, cmd.Stderr = &so, &se
	timer := time.AfterFunc(60*time.Second, func() { cmd.Process.Kill() })
	err := cmd.Run()
	if !timer.Stop() {
		t.Fatalf("qclone %q: timed out", args)
	}
	if err != nil {
		if _, ok := err.(*exec.ExitError); !ok {
			t.Fatalf("qclone %q: %v", args, err)
		}
	}
	return result{code: cmd.ProcessState.ExitCode(), stdout: so.String(), stderr: se.String()}
}

// newNoTTYCmd is bin in a new session with no controlling terminal, in
// dir, stdin from /dev/null.
func newNoTTYCmd(bin, dir string, args ...string) *exec.Cmd {
	cmd := exec.Command(bin, args...)
	cmd.Dir = dir
	cmd.Env = childEnv()
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	return cmd
}

// realTemp is a fresh temporary folder, symlinks resolved (on macOS /var is
// a link to /private/var), so paths the test compares are the ones qclone
// sees.
func realTemp(t *testing.T) string {
	t.Helper()
	d, err := filepath.EvalSymlinks(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	return d
}

// writeTree writes files of pseudo-random bytes under root, sized as given,
// with one duplicate of the first so a scan has something to count.
func writeTree(t *testing.T, root string, sizes map[string]int) {
	t.Helper()
	rng := rand.New(rand.NewSource(int64(len(sizes))))
	names := make([]string, 0, len(sizes))
	for n := range sizes {
		names = append(names, n)
	}
	sort.Strings(names)
	for _, n := range names {
		p := filepath.Join(root, n)
		if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
			t.Fatal(err)
		}
		b := make([]byte, sizes[n])
		rng.Read(b)
		if err := os.WriteFile(p, b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	if len(names) > 0 {
		b, err := os.ReadFile(filepath.Join(root, names[0]))
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(root, "copy-of-first"), b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
}

// smallTree is a few files in two folders.
func smallTree(t *testing.T, root string) {
	t.Helper()
	writeTree(t, root, map[string]int{
		"a/one.jpg":   40 << 10,
		"a/two.txt":   3000,
		"b/c/three":   200 << 10,
		"b/four.mov":  90 << 10,
		"b/empty.dat": 0,
	})
}

// listing is every path under dir, relative, sorted: what a refusal must
// leave unchanged (it creates nothing).
func listing(t *testing.T, dir string) []string {
	t.Helper()
	var out []string
	filepath.Walk(dir, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			return nil
		}
		rel, _ := filepath.Rel(dir, p)
		out = append(out, rel)
		return nil
	})
	sort.Strings(out)
	return out
}

// lines splits output into lines, dropping a last empty one.
func lines(s string) []string {
	s = strings.TrimSuffix(s, "\n")
	if s == "" {
		return nil
	}
	return strings.Split(s, "\n")
}

// checkRefusal checks a refusal made with no terminal (5.1.8, 5.20.4): the
// status, nothing on stdout, and on stderr the short lines, the reason's
// ending in "(exit N)", then the --help line, and nothing after: no usage
// text, and none of the paths in forbid.
func checkRefusal(t *testing.T, r result, code int, forbid ...string) {
	t.Helper()
	if r.code != code {
		t.Errorf("exit status %d, want %d; stderr:\n%s", r.code, code, r.stderr)
	}
	if r.stdout != "" {
		t.Errorf("stdout isn't empty:\n%s", r.stdout)
	}
	ls := lines(r.stderr)
	if len(ls) < 2 {
		t.Errorf("stderr has %d lines, want the reason and the --help line:\n%s", len(ls), r.stderr)
		return
	}
	if last := ls[len(ls)-1]; last != exit.HelpLine {
		t.Errorf("stderr's last line is %q, want %q", last, exit.HelpLine)
	}
	if want := fmt.Sprintf("(exit %d)", code); !strings.HasSuffix(ls[len(ls)-2], want) {
		t.Errorf("the reason's line %q doesn't end with %q", ls[len(ls)-2], want)
	}
	if strings.Contains(r.stderr, "usage:") || strings.Contains(r.stderr, "Exit status:") {
		t.Errorf("usage text follows a refusal:\n%s", r.stderr)
	}
	for _, p := range forbid {
		if p != "" && strings.Contains(r.stderr, p) {
			t.Errorf("stderr names a path (%q):\n%s", p, r.stderr)
		}
	}
}

// pathsOf is a temp folder's path in both spellings, for forbid lists: as
// t.TempDir gave it, and resolved.
func pathsOf(p string) []string {
	out := []string{p}
	if r, err := filepath.EvalSymlinks(p); err == nil && r != p {
		out = append(out, r)
	}
	if strings.HasPrefix(p, "/private/") {
		out = append(out, strings.TrimPrefix(p, "/private"))
	}
	return out
}
