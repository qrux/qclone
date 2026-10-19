package main

// Channels with a terminal (spec qclone-v7.3 10.13, 10.16, 10.21): the child
// gets a pseudo-terminal as its controlling terminal, so qclone's /dev/tty
// opens, while stdout and stderr are pipes the test reads. What qclone shows
// must reach the terminal and nothing else; stdout and stderr stay empty.

import (
	"bytes"
	"context"
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"qclone/internal/exit"
	"qclone/internal/ui"
)

// runPTY runs bin in dir in a new session whose controlling terminal is a
// fresh pseudo-terminal (its stdin), with stdout and stderr captured as
// pipes, or with stdout the terminal too when stdoutTTY is set. It reads the
// terminal until the child has exited and every copy of the slave is
// closed.
func runPTY(t *testing.T, bin, dir string, stdoutTTY bool, args ...string) result {
	t.Helper()
	master, slave, err := openPTY()
	if err != nil {
		t.Skipf("no pseudo-terminal: %v", err)
	}
	defer master.Close()
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	cmd := exec.CommandContext(ctx, bin, args...)
	cmd.Dir = dir
	cmd.Env = childEnv()
	var so, se bytes.Buffer
	cmd.Stdin = slave
	cmd.Stdout, cmd.Stderr = &so, &se
	if stdoutTTY {
		cmd.Stdout = slave
	}
	cmd.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Setctty: true, Ctty: 0}

	var mu sync.Mutex
	var term bytes.Buffer
	read := make(chan struct{})
	go func() {
		defer close(read)
		buf := make([]byte, 32<<10)
		for {
			n, err := master.Read(buf)
			mu.Lock()
			term.Write(buf[:n])
			mu.Unlock()
			if err != nil {
				return // EIO once the last slave is closed, or EOF
			}
		}
	}()
	if err := cmd.Start(); err != nil {
		slave.Close()
		t.Fatalf("starting qclone %q: %v", args, err)
	}
	slave.Close() // the child's copies are the only ones now
	err = cmd.Wait()
	if ctx.Err() != nil {
		t.Fatalf("qclone %q: timed out", args)
	}
	if err != nil {
		var ee *exec.ExitError
		if !errors.As(err, &ee) {
			t.Fatalf("qclone %q: %v", args, err)
		}
	}
	select {
	case <-read:
	case <-time.After(5 * time.Second):
		t.Errorf("the terminal didn't close after qclone exited")
	}
	mu.Lock()
	tty := strings.ReplaceAll(term.String(), "\r", "")
	mu.Unlock()
	return result{code: cmd.ProcessState.ExitCode(), stdout: so.String(), stderr: se.String(), tty: tty}
}

// csi matches a control sequence: ESC [ parameters intermediates final.
var csi = regexp.MustCompile("\x1b\\[[0-?]*[ -/]*[@-~]")

// stripCSI removes the display's own escape sequences.
func stripCSI(s string) string { return csi.ReplaceAllString(s, "") }

// escRoot makes a root folder whose name holds an escape character and a ',
// with a small tree in it (10.13).
func escRoot(t *testing.T, tmp string) string {
	t.Helper()
	root := filepath.Join(tmp, "odd \x1b]0;pwned\x07 it's here")
	smallTree(t, root)
	return root
}

// checkTerminalSafe requires that the terminal output holds no escape
// character but the display's own sequences.
func checkTerminalSafe(t *testing.T, tty string) {
	t.Helper()
	if rest := stripCSI(tty); strings.ContainsRune(rest, 0x1b) {
		i := strings.IndexRune(rest, 0x1b)
		lo, hi := max(0, i-40), min(len(rest), i+40)
		t.Errorf("the terminal got an escape character that isn't a display sequence, near %q", rest[lo:hi])
	}
	if strings.ContainsRune(tty, 0x07) {
		t.Errorf("the terminal got a BEL (0x07): a control byte from a path reached it raw")
	}
}

// TestTerminalScanQuotesRoot: a scan of a root whose path holds an escape
// character and a ' shows the root on the terminal in the $'...' form and
// lets no raw control byte through; stdout and stderr stay empty (10.13,
// 5.17.8).
func TestTerminalScanQuotesRoot(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := escRoot(t, tmp)
	r := runPTY(t, bin, tmp, false, "--scan", "--ignore-noatime", "--buffer", "4G",
		"--duplog", filepath.Join(tmp, "dup.jsonl"), "--errors", filepath.Join(tmp, "errs.txt"), root)
	if r.code != exit.OK {
		t.Errorf("exit status %d, want 0; terminal:\n%s", r.code, stripCSI(r.tty))
	}
	if r.stdout != "" || r.stderr != "" {
		t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
	}
	q := ui.ShellQuote(root)
	if !strings.HasPrefix(q, "$'") {
		t.Fatalf("ShellQuote(%q) = %q, want the $'...' form", root, q)
	}
	if !strings.Contains(stripCSI(r.tty), q) {
		t.Errorf("the terminal doesn't show the root as %s:\n%s", q, stripCSI(r.tty))
	}
	checkTerminalSafe(t, r.tty)
}

// TestTerminalRefusal: a refusal with a terminal puts its lines there,
// followed by the named roots' paths, quoted, then the --help line, and
// writes nothing to stderr or stdout (5.1.8, 10.7).
func TestTerminalRefusal(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := escRoot(t, tmp)
	q := ui.ShellQuote(root)
	if noatimeOrReadOnly(root) {
		t.Skip("the temporary folder's volume is mounted noatime or read-only: no noatime refusal to see")
	}
	check := func(t *testing.T, r result, code int, named string) {
		t.Helper()
		if r.code != code {
			t.Errorf("exit status %d, want %d; terminal:\n%s", r.code, code, r.tty)
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
		}
		ls := lines(stripCSI(r.tty))
		if len(ls) < 3 {
			t.Fatalf("the terminal has %d lines, want the reason, the path and the --help line:\n%s", len(ls), r.tty)
		}
		if ls[len(ls)-1] != exit.HelpLine {
			t.Errorf("the last line is %q, want %q", ls[len(ls)-1], exit.HelpLine)
		}
		if want := "(exit " + strconv.Itoa(code) + ")"; !strings.HasSuffix(ls[len(ls)-3], want) {
			t.Errorf("the reason's line %q doesn't end with %q", ls[len(ls)-3], want)
		}
		if ls[len(ls)-2] != named {
			t.Errorf("the line before the --help line is %q, want %q", ls[len(ls)-2], named)
		}
		if strings.Contains(r.tty, "usage:") {
			t.Errorf("usage text follows a refusal:\n%s", r.tty)
		}
		checkTerminalSafe(t, r.tty)
	}
	t.Run("noatime", func(t *testing.T) {
		r := runPTY(t, bin, tmp, false, "--scan", root)
		check(t, r, exit.NoAtime, "qclone: root 1 is "+q)
		if !strings.Contains(r.tty, "--ignore-noatime") {
			t.Errorf("the noatime refusal doesn't mention --ignore-noatime:\n%s", r.tty)
		}
	})
	t.Run("copy source missing", func(t *testing.T) {
		missing := filepath.Join(root, "not here")
		r := runPTY(t, bin, tmp, false, missing, filepath.Join(tmp, "dst"))
		check(t, r, exit.Source, "qclone: source 1 is "+ui.ShellQuote(missing))
	})
}

// TestTerminalCopy: copy mode's display and summary go to the terminal,
// with stdout a pipe or a terminal itself, and never to stdout (6.9, 10.16).
func TestTerminalCopy(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	src := filepath.Join(tmp, "src")
	writeTree(t, src, map[string]int{"a/big": 4 << 20, "a/b/c": 1 << 20, "d": 300 << 10})

	t.Run("display", func(t *testing.T) {
		r := runPTY(t, bin, tmp, false, "--simulate", "degraded", "--errors", filepath.Join(tmp, "e1.txt"), src, filepath.Join(tmp, "dst1"))
		if r.code != exit.OK {
			t.Errorf("exit status %d, want 0; terminal:\n%s", r.code, stripCSI(r.tty))
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
		}
		if !strings.Contains(r.tty, "\x1b[?1049h") {
			t.Errorf("the full-screen display didn't draw on the terminal:\n%q", r.tty)
		}
		if !strings.Contains(r.tty, "qclone: done") {
			t.Errorf("the summary isn't on the terminal:\n%s", stripCSI(r.tty))
		}
	})
	t.Run("plain", func(t *testing.T) {
		r := runPTY(t, bin, tmp, false, "--plain", "--simulate", "degraded", "--errors", filepath.Join(tmp, "e2.txt"), src, filepath.Join(tmp, "dst2"))
		if r.code != exit.OK {
			t.Errorf("exit status %d, want 0; terminal:\n%s", r.code, stripCSI(r.tty))
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
		}
		if strings.Contains(r.tty, "\x1b[?1049h") {
			t.Errorf("--plain drew the full-screen display")
		}
		if !strings.Contains(r.tty, "qclone: done") {
			t.Errorf("--plain's lines aren't on the terminal:\n%s", r.tty)
		}
	})
	t.Run("stdout a terminal too", func(t *testing.T) {
		r := runPTY(t, bin, tmp, true, "--simulate", "degraded", "--errors", filepath.Join(tmp, "e3.txt"), src, filepath.Join(tmp, "dst3"))
		if r.code != exit.OK {
			t.Errorf("exit status %d, want 0; terminal:\n%s", r.code, stripCSI(r.tty))
		}
		if r.stderr != "" {
			t.Errorf("stderr %q, want empty", r.stderr)
		}
		if !strings.Contains(r.tty, "\x1b[?1049h") || !strings.Contains(r.tty, "qclone: done") {
			t.Errorf("the display and summary aren't on the terminal:\n%s", stripCSI(r.tty))
		}
		if _, err := os.Stat(filepath.Join(tmp, "dst3", "src", "a", "big")); err != nil {
			t.Errorf("the copy didn't happen: %v", err)
		}
	})
}

// TestTerminalSurvey: --survey's lines go to the terminal, nothing to
// stdout (6.10, 10.21).
func TestTerminalSurvey(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	smallTree(t, root)
	r := runPTY(t, bin, tmp, false, "--survey", root)
	if r.code != exit.OK {
		t.Errorf("exit status %d, want 0; terminal:\n%s", r.code, r.tty)
	}
	if r.stdout != "" || r.stderr != "" {
		t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
	}
	if !strings.Contains(r.tty, "survey: file system") {
		t.Errorf("the survey's first line isn't on the terminal:\n%s", r.tty)
	}
	if strings.Contains(r.tty, root) {
		t.Errorf("the survey named its folder; it shows numbers only")
	}
}

// TestTerminalScanStdoutTTY: with stdout a terminal too, the scan's
// display still goes through /dev/tty and the run goes as it does with
// stdout a pipe (10.13).
func TestTerminalScanStdoutTTY(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	smallTree(t, root)
	r := runPTY(t, bin, tmp, true, "--scan", "--ignore-noatime", "--buffer", "4G", root)
	if r.code != exit.OK {
		t.Errorf("exit status %d, want 0; terminal:\n%s", r.code, stripCSI(r.tty))
	}
	if r.stderr != "" {
		t.Errorf("stderr %q, want empty", r.stderr)
	}
	if !strings.Contains(stripCSI(r.tty), ui.ShellQuote(root)) {
		t.Errorf("the summary, with the root's path, isn't on the terminal:\n%s", stripCSI(r.tty))
	}
}

// TestTerminalHelpVersion: with a terminal, --help and --version still go
// to stdout (Q's amendment), exit 0, with nothing on stderr.
func TestTerminalHelpVersion(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	r := runPTY(t, bin, tmp, false, "--version")
	if r.code != 0 || !strings.HasPrefix(r.stdout, "qclone ") || r.stderr != "" {
		t.Errorf("--version: exit %d, stdout %q, stderr %q; want 0, \"qclone ...\", empty", r.code, r.stdout, r.stderr)
	}
	r = runPTY(t, bin, tmp, false, "--help")
	if r.code != 0 || !strings.Contains(r.stdout, "Exit status:") || r.stderr != "" {
		t.Errorf("--help: exit %d, stderr %q, stdout holds the help: %v", r.code, r.stderr, strings.Contains(r.stdout, "Exit status:"))
	}
	if strings.Contains(r.tty, "Exit status:") {
		t.Logf("note: --help's text also reached the terminal")
	}
}

// TestTerminalInternalError: a scan that panics (the test hook) says so on
// the terminal, in 5.18.8's line, and writes nothing to stdout or stderr.
func TestTerminalInternalError(t *testing.T) {
	_, bin := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	smallTree(t, root)
	errs := filepath.Join(tmp, "errs.txt")
	r := runPTY(t, bin, tmp, false, "--scan", "--ignore-noatime", "--buffer", "4G", "--errors", errs, root)
	if r.code != exit.Internal {
		t.Errorf("exit status %d, want %d", r.code, exit.Internal)
	}
	if r.stdout != "" || r.stderr != "" {
		t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
	}
	if want := "qclone: stopped by an internal error; details in the error file (exit 4)"; !strings.Contains(stripCSI(r.tty), want) {
		t.Errorf("the terminal doesn't say %q:\n%s", want, stripCSI(r.tty))
	}
	if strings.Contains(r.tty, "goroutine ") {
		t.Errorf("the panic's trace reached the terminal")
	}
}
