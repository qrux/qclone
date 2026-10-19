package main

// Exit codes (spec qclone-v7.3 5.20, 10.7, 10.15, 10.19): every code 5.20
// lists that can be produced from the command line on temporary folders,
// each refusal with its own code, its reason's line ending "(exit N)", the
// --help line after it and no usage text, nothing created, and with no
// terminal no path on stderr. 3 (the memory budget) and 18 (a read-only
// volume) need a simulated disk or a statfs seam, which only the scan's and
// cleanup's own tests reach.

import (
	"bufio"
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"syscall"
	"testing"
	"time"

	"qclone/internal/exit"
)

// fixture is the temporary folders the exit-code tests run on.
type fixture struct {
	tmp      string // everything is under it
	root     string // a small tree to scan
	inner    string // a folder inside root
	file     string // a plain file, outside root
	out      string // a folder for outputs, outside root
	existing string // a file that exists, in out
	link     string // a symlink in out, to a missing file
	linkRoot string // a symlink outside root, to root
	src      string // a copy source folder
	srcA     string // src's twin-named files: a/same and b/same
	srcB     string
}

func newFixture(t *testing.T) *fixture {
	t.Helper()
	tmp := realTemp(t)
	f := &fixture{
		tmp:      tmp,
		root:     filepath.Join(tmp, "root"),
		file:     filepath.Join(tmp, "plain.txt"),
		out:      filepath.Join(tmp, "out"),
		linkRoot: filepath.Join(tmp, "to-root"),
		src:      filepath.Join(tmp, "src"),
	}
	smallTree(t, f.root)
	f.inner = filepath.Join(f.root, "b")
	smallTree(t, f.src)
	f.srcA = filepath.Join(tmp, "pair", "a", "same")
	f.srcB = filepath.Join(tmp, "pair", "b", "same")
	for _, p := range []string{f.srcA, f.srcB} {
		os.MkdirAll(filepath.Dir(p), 0o755)
		if err := os.WriteFile(p, []byte(p), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.WriteFile(f.file, []byte("not a folder\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(f.out, 0o755); err != nil {
		t.Fatal(err)
	}
	f.existing = filepath.Join(f.out, "existing.jsonl")
	if err := os.WriteFile(f.existing, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	f.link = filepath.Join(f.out, "link.jsonl")
	if err := os.Symlink(filepath.Join(f.out, "nowhere"), f.link); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink(f.root, f.linkRoot); err != nil {
		t.Fatal(err)
	}
	return f
}

// scanArgs is a scan that would run but for what the case adds.
func (f *fixture) scanArgs(extra ...string) []string {
	return append([]string{"--scan", "--ignore-noatime", "--buffer", "4G"}, extra...)
}

// TestRefusalCodes runs each refusal with no terminal and checks its code,
// its lines and that it created nothing (5.1.8, 5.20, 10.7, 10.15, 10.21).
func TestRefusalCodes(t *testing.T) {
	bin, _ := binaries(t)
	f := newFixture(t)
	errs := filepath.Join(f.out, "errs.txt")
	dst := filepath.Join(f.tmp, "dst")
	cases := []struct {
		name string
		code int
		dir  string // the current folder ("": f.tmp)
		args []string
	}{
		// 2: bad usage.
		{"unknown flag", exit.Usage, "", []string{"--bogus", f.src, dst}},
		{"--max-readers 0", exit.Usage, "", []string{"--max-readers", "0", f.src, dst}},
		{"--order xyz", exit.Usage, "", []string{"--order", "xyz", f.src, dst}},
		{"--buffer 10", exit.Usage, "", []string{"--buffer", "10", f.src, dst}},
		{"--scratch not a folder", exit.Usage, "", []string{"--scratch", f.file, f.src, dst}},
		{"--readers not a number", exit.Usage, "", []string{"--readers", f.file, f.src, dst}},
		{"copy with one argument", exit.Usage, "", []string{f.src}},
		{"--scan with no folder", exit.Usage, "", f.scanArgs()},
		{"--survey with two folders", exit.Usage, "", []string{"--survey", f.root, f.src}},
		{"--survey with a bad --layout", exit.Usage, "", []string{"--survey", "--layout", f.file, f.root}},
		{"--no-sign", exit.Usage, "", []string{"--no-sign", f.src, dst}},
		{"--sign-bench", exit.Usage, "", []string{"--sign-bench"}},
		{"--mtime-probe", exit.Usage, "", []string{"--mtime-probe", f.root}},
		{"--cleanup", exit.Usage, "", []string{"--cleanup", f.src, dst}},
		{"--report", exit.Usage, "", []string{"--report", f.src, dst}},
		{"a flag with no value", exit.Usage, "", append(f.scanArgs(f.root), "--duplog")},
		{"--errors with an empty name", exit.Usage, "", f.scanArgs("--errors", "", f.root)},
		{"--medium-src neither ssd nor hdd", exit.Usage, "", f.scanArgs("--medium-src", f.file, f.root)},

		// 11: an output inside a scanned tree.
		{"--duplog inside the root", exit.Inside, "", f.scanArgs("--duplog", filepath.Join(f.inner, "d.jsonl"), "--errors", errs, f.root)},
		{"--duplog inside through a symlinked parent", exit.Inside, "", f.scanArgs("--duplog", filepath.Join(f.linkRoot, "d.jsonl"), "--errors", errs, f.root)},
		{"--errors inside the root", exit.Inside, "", f.scanArgs("--errors", filepath.Join(f.inner, "e.txt"), f.root)},
		{"default error file with the current folder inside the root", exit.Inside, f.inner, f.scanArgs(f.root)},
		{"removal's default error file inside the root", exit.Inside, f.inner, []string{"--remove-revfs-xattrs", f.root}},

		// 12: --duplog names something that exists.
		{"--duplog an existing file", exit.Exists, "", f.scanArgs("--duplog", f.existing, "--errors", errs, f.root)},
		{"--duplog an existing symlink", exit.Exists, "", f.scanArgs("--duplog", f.link, "--errors", errs, f.root)},

		{"--create-fastcdc-mask-stats an existing file", exit.Exists, "", []string{"--mask-study", "--ignore-noatime", "--buffer", "4G", "--create-fastcdc-mask-stats", f.existing, "--errors", errs, f.root}},

		// 13: an output that can't be created.
		{"--create-fastcdc-mask-stats in a missing folder", exit.Create, "", []string{"--mask-study", "--ignore-noatime", "--buffer", "4G", "--create-fastcdc-mask-stats", filepath.Join(f.tmp, "missing", "m.txt"), "--errors", errs, f.root}},
		{"--errors in a missing folder", exit.Create, "", f.scanArgs("--errors", filepath.Join(f.tmp, "missing", "e.txt"), f.root)},
		{"--duplog in a missing folder", exit.Create, "", f.scanArgs("--duplog", filepath.Join(f.tmp, "missing", "d.jsonl"), "--errors", errs, f.root)},

		// 14: one root inside another.
		{"--scan with nested roots", exit.Nested, "", f.scanArgs("--errors", errs, f.root, f.inner)},
		{"--remove-revfs-xattrs with nested roots", exit.Nested, "", []string{"--remove-revfs-xattrs", "--errors", errs, f.inner, f.root}},

		// 15: a root that isn't a folder.
		{"--scan of a file", exit.NotDir, "", f.scanArgs("--errors", errs, f.file)},
		{"--scan of a missing folder", exit.NotDir, "", f.scanArgs("--errors", errs, filepath.Join(f.tmp, "missing"))},
		{"--survey of a file", exit.NotDir, "", []string{"--survey", f.file}},
		{"--remove-revfs-xattrs of a file", exit.NotDir, "", []string{"--remove-revfs-xattrs", "--errors", errs, f.file}},

		// 16: flags that don't go together.
		{"--scan --rescue", exit.Flags, "", f.scanArgs("--rescue", f.root)},
		{"--scan --verify", exit.Flags, "", f.scanArgs("--verify", f.root)},
		{"--scan --layout", exit.Flags, "", f.scanArgs("--layout", "finder", f.root)},
		{"--scan --order", exit.Flags, "", f.scanArgs("--order", "dfs", f.root)},
		{"--scan --medium-dst", exit.Flags, "", f.scanArgs("--medium-dst", "ssd", f.root)},
		{"--scan --no-erc", exit.Flags, "", f.scanArgs("--no-erc", f.root)},
		{"--scan --scratch", exit.Flags, "", f.scanArgs("--scratch", f.out, f.root)},
		{"--scan --simulate", exit.Flags, "", f.scanArgs("--simulate", "degraded", f.root)},
		{"--scan --survey", exit.Flags, "", f.scanArgs("--survey", f.root)},
		{"--scan --remove-revfs-xattrs", exit.Flags, "", f.scanArgs("--remove-revfs-xattrs", f.root)},
		{"--scan --mask-study", exit.Flags, "", f.scanArgs("--mask-study", f.root)},
		{"--apply alone", exit.Flags, "", []string{"--apply", f.src, dst}},
		{"--files-only with --mask-study", exit.Flags, "", []string{"--mask-study", "--files-only", "--ignore-noatime", f.root}},
		{"--ignore-noatime with --remove-revfs-xattrs", exit.Flags, "", []string{"--remove-revfs-xattrs", "--ignore-noatime", f.root}},
		{"--duplog with --remove-revfs-xattrs", exit.Flags, "", []string{"--remove-revfs-xattrs", "--duplog", filepath.Join(f.out, "d.jsonl"), f.root}},
		{"--duplog when copying", exit.Flags, "", []string{"--duplog", filepath.Join(f.out, "d.jsonl"), f.src, dst}},

		// 17: no room for the SSD hold.
		{"--buffer 1G on an SSD root", exit.Hold, "", []string{"--scan", "--ignore-noatime", "--buffer", "1G", "--errors", errs, f.root}},

		// 19 to 22: copy mode's refusals.
		{"a missing source", exit.Source, "", []string{f.src, filepath.Join(f.tmp, "missing"), dst}},
		{"a file source ending in /", exit.Source, "", []string{f.file + "/", dst}},
		{"the destination is a file", exit.DstFile, "", []string{f.src, f.file}},
		{"the destination inside a source", exit.Into, "", []string{f.src, filepath.Join(f.src, "b", "dst")}},
		{"two sources with one name", exit.Collide, "", []string{f.srcA, f.srcB, dst}},
	}
	forbid := pathsOf(f.tmp)
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			dir := c.dir
			if dir == "" {
				dir = f.tmp
			}
			before := listing(t, f.tmp)
			r := runNoTTY(t, bin, dir, c.args...)
			checkRefusal(t, r, c.code, forbid...)
			if after := listing(t, f.tmp); !reflect.DeepEqual(before, after) {
				t.Errorf("the refusal changed the temporary folder:\nbefore %q\nafter  %q", before, after)
			}
		})
	}
}

// TestRefusalLetterCase: on a case-insensitive volume (macOS's default),
// --duplog inside the root spelled with other letter case is still inside
// it: exit 11 (10.7).
func TestRefusalLetterCase(t *testing.T) {
	bin, _ := binaries(t)
	f := newFixture(t)
	upper := filepath.Join(f.tmp, "ROOT")
	if _, err := os.Stat(upper); err != nil {
		t.Skip("the temporary folder's volume is case-sensitive")
	}
	before := listing(t, f.tmp)
	r := runNoTTY(t, bin, f.tmp, f.scanArgs("--duplog", filepath.Join(upper, "B", "d.jsonl"), "--errors", filepath.Join(f.out, "e.txt"), f.root)...)
	checkRefusal(t, r, exit.Inside, pathsOf(f.tmp)...)
	if after := listing(t, f.tmp); !reflect.DeepEqual(before, after) {
		t.Errorf("the refusal changed the temporary folder")
	}
}

// TestRefusalNoAtime: a scan of the temporary folder without
// --ignore-noatime is refused with exit 10, since it isn't on a noatime
// volume; the lines may name the volume's mount point, nothing inside it
// (5.3.4, 10.6).
func TestRefusalNoAtime(t *testing.T) {
	bin, _ := binaries(t)
	f := newFixture(t)
	if noatimeOrReadOnly(f.root) {
		t.Skip("the temporary folder's volume is mounted noatime or read-only")
	}
	before := listing(t, f.tmp)
	for _, mode := range []string{"--scan", "--mask-study"} {
		r := runNoTTY(t, bin, f.tmp, mode, "--errors", filepath.Join(f.out, "e.txt"), f.root)
		checkRefusal(t, r, exit.NoAtime, pathsOf(f.tmp)...)
		if !strings.Contains(r.stderr, "--ignore-noatime") || !strings.Contains(r.stderr, "noatime") {
			t.Errorf("%s: the refusal doesn't give the remount command and --ignore-noatime:\n%s", mode, r.stderr)
		}
	}
	if after := listing(t, f.tmp); !reflect.DeepEqual(before, after) {
		t.Errorf("the refusal changed the temporary folder")
	}
}

// TestExitErrors: a copy with an unreadable source file finishes with exit
// 1, the error file listing it, and nothing on stdout or stderr (5.20).
func TestExitErrors(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root reads a mode-0000 file")
	}
	bin, _ := binaries(t)
	tmp := realTemp(t)
	src := filepath.Join(tmp, "src")
	smallTree(t, src)
	bad := filepath.Join(src, "a", "one.jpg")
	if err := os.Chmod(bad, 0); err != nil {
		t.Fatal(err)
	}
	defer os.Chmod(bad, 0o644)
	errs := filepath.Join(tmp, "errs.txt")
	r := runNoTTY(t, bin, tmp, "--errors", errs, src, filepath.Join(tmp, "dst"))
	if r.code != exit.Errors {
		t.Errorf("exit status %d, want %d", r.code, exit.Errors)
	}
	if r.stdout != "" || r.stderr != "" {
		t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
	}
	b, err := os.ReadFile(errs)
	if err != nil {
		t.Fatalf("no error file: %v", err)
	}
	if !strings.Contains(string(b), "one.jpg") {
		t.Errorf("the error file doesn't list the unreadable file:\n%s", b)
	}
}

// TestExitInternal: a build whose test hook panics part way exits 4 with
// stdout and stderr empty (no terminal), the trace in the error file, and,
// for a scan, the dup log left empty (5.18.8, 10.13, 10.16).
func TestExitInternal(t *testing.T) {
	_, bin := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	writeTree(t, root, map[string]int{"a/one": 3 << 20, "a/two": 2 << 20, "b/three": 1 << 20, "b/c/four": 4 << 20})
	check := func(t *testing.T, r result, errs string) {
		t.Helper()
		if r.code != exit.Internal {
			t.Errorf("exit status %d, want %d (stderr %q)", r.code, exit.Internal, r.stderr)
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
		}
		b, err := os.ReadFile(errs)
		if err != nil {
			t.Errorf("no error file: %v", err)
			return
		}
		if !strings.Contains(string(b), "panic") || !strings.Contains(string(b), "goroutine") {
			t.Errorf("the error file doesn't hold the panic's trace:\n%s", b)
		}
	}
	t.Run("scan", func(t *testing.T) {
		errs, dup := filepath.Join(tmp, "scan-errs.txt"), filepath.Join(tmp, "scan.jsonl")
		r := runNoTTY(t, bin, tmp, "--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors", errs, root)
		check(t, r, errs)
		if fi, err := os.Stat(dup); err != nil {
			t.Errorf("the dup log is gone: %v", err)
		} else if fi.Size() != 0 {
			t.Errorf("the dup log holds %d bytes after a panic, want it left empty", fi.Size())
		}
	})
	t.Run("copy", func(t *testing.T) {
		errs := filepath.Join(tmp, "copy-errs.txt")
		r := runNoTTY(t, bin, tmp, "--simulate", "degraded", "--errors", errs, root, filepath.Join(tmp, "dst"))
		if r.code == exit.OK {
			t.Errorf("a copy built with -X main.testHook=panic exited 0: runCopy never consults testHook " +
				"(only copyPanicHook, a func that -ldflags can't set), so main.testHook's \"a scan or a copy panic part way\" " +
				"doesn't hold for a copy (cmd/qclone/scan.go:17-19, main.go:410-411, 531-533)")
			return
		}
		check(t, r, errs)
	})
	t.Run("remove-revfs-xattrs", func(t *testing.T) {
		errs := filepath.Join(tmp, "remove-errs.txt")
		r := runNoTTY(t, bin, tmp, "--remove-revfs-xattrs", "--errors", errs, root)
		check(t, r, errs)
	})
}

// TestCopyPanicInProcess drives copy mode's own recover through
// copyPanicHook in this process: exit 4, the trace in the error file, and
// nothing written to the (absent) terminal.
func TestCopyPanicInProcess(t *testing.T) {
	tmp := realTemp(t)
	src := filepath.Join(tmp, "src")
	writeTree(t, src, map[string]int{"big": 8 << 20})
	savedTTY, savedHook := openTTY, copyPanicHook
	defer func() { openTTY, copyPanicHook = savedTTY, savedHook }()
	openTTY = func() *os.File { return nil }
	copyPanicHook = func() { panic("a test's panic") }
	errs := filepath.Join(tmp, "errs.txt")
	code := run([]string{"--simulate", "degraded", "--errors", errs, src, filepath.Join(tmp, "dst")})
	if code != exit.Internal {
		t.Fatalf("exit status %d, want %d (the copy may have finished before the first display tick)", code, exit.Internal)
	}
	b, err := os.ReadFile(errs)
	if err != nil || !strings.Contains(string(b), "a test's panic") {
		t.Errorf("the error file doesn't hold the panic (%v):\n%s", err, b)
	}
}

// bigTree is enough data that a scan takes a moment, so a SIGINT can land
// part way.
func bigTree(t *testing.T, root string) {
	t.Helper()
	sizes := map[string]int{}
	for i := 0; i < 96; i++ {
		sizes[filepath.Join(string(rune('a'+i%8)), "f"+itoa3(i))] = 2 << 20
	}
	writeTree(t, root, sizes)
}

func itoa3(i int) string {
	return string([]byte{byte('0' + i/100%10), byte('0' + i/10%10), byte('0' + i%10)})
}

// TestExitStopped: SIGINT shortly after a scan starts stops it with exit
// 130, stdout and stderr empty, and the dup log written marked partial
// (5.18.5, 10.13). A scan that finished first exits 0 with a complete log.
func TestExitStopped(t *testing.T) {
	bin, _ := binaries(t)
	tmp := realTemp(t)
	root := filepath.Join(tmp, "root")
	bigTree(t, root)
	stopped := 0
	for try := 0; try < 3 && stopped == 0; try++ {
		dup := filepath.Join(tmp, "dup"+itoa3(try)+".jsonl")
		errs := filepath.Join(tmp, "errs"+itoa3(try)+".txt")
		r, signaled := runSignaled(t, bin, tmp, dup, "--scan", "--ignore-noatime", "--buffer", "4G", "--duplog", dup, "--errors", errs, root)
		if !signaled {
			t.Logf("try %d: the dup log never appeared before the scan ended", try)
		}
		if r.stdout != "" || r.stderr != "" {
			t.Errorf("stdout %q and stderr %q, want both empty", r.stdout, r.stderr)
		}
		h := dupHeader(t, dup)
		switch r.code {
		case exit.Stopped:
			stopped++
			if h["complete"] != false || h["stopped_by"] != "interrupt" {
				t.Errorf("exit 130, but the dup log's header says complete %v, stopped_by %v; want false, \"interrupt\"", h["complete"], h["stopped_by"])
			}
			if _, ok := h["note"]; !ok {
				t.Errorf("a partial dup log's header has no note")
			}
		case exit.OK:
			t.Logf("try %d: the scan finished before the signal", try)
			if h["complete"] != true {
				t.Errorf("exit 0, but the dup log's header says complete %v", h["complete"])
			}
		default:
			t.Fatalf("exit status %d, want 130 (or 0 if it finished first)", r.code)
		}
	}
	if stopped == 0 {
		t.Logf("every try finished before SIGINT landed; 130 not seen")
	}
}

// runSignaled runs bin with no terminal, waits until file exists (the scan
// has made its outputs and set up its signal handling just after), and
// sends SIGINT.
func runSignaled(t *testing.T, bin, dir, file string, args ...string) (result, bool) {
	t.Helper()
	cmd := newNoTTYCmd(bin, dir, args...)
	var so, se strings.Builder
	cmd.Stdout, cmd.Stderr = &so, &se
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	done := make(chan struct{})
	go func() { cmd.Wait(); close(done) }()
	signaled := false
	deadline := time.After(30 * time.Second)
wait:
	for {
		select {
		case <-done:
			break wait
		case <-deadline:
			cmd.Process.Kill()
			<-done
			t.Fatal("the scan didn't end")
		case <-time.After(2 * time.Millisecond):
			if _, err := os.Stat(file); err == nil && !signaled {
				time.Sleep(15 * time.Millisecond)
				cmd.Process.Signal(syscall.SIGINT)
				signaled = true
			}
		}
	}
	return result{code: cmd.ProcessState.ExitCode(), stdout: so.String(), stderr: se.String()}, signaled
}

// dupHeader is the dup log's first record.
func dupHeader(t *testing.T, path string) map[string]interface{} {
	t.Helper()
	f, err := os.Open(path)
	if err != nil {
		t.Fatalf("no dup log: %v", err)
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 1<<20), 1<<26)
	if !sc.Scan() {
		t.Fatalf("the dup log is empty")
	}
	var h map[string]interface{}
	if err := json.Unmarshal(sc.Bytes(), &h); err != nil {
		t.Fatalf("the dup log's first line isn't JSON: %v", err)
	}
	if h["t"] != "header" {
		t.Fatalf("the dup log's first record is %v, not the header", h["t"])
	}
	return h
}
