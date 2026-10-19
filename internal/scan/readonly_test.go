package scan

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"

	"qclone/internal/exit"
	"qclone/internal/sim"
)

// readOnlyRun is one run of 10.1: the fixture is snapshotted, scanned, and
// snapshotted again, and must be identical in every field but access time;
// the fixture's parent folder's listing is unchanged; and the run made no
// file but the outputs it may.
func readOnlyRun(t *testing.T, name string, mod func(o *Options, fx *fixture), wantCode int, allowed ...string) (*fixture, *recorder, string) {
	t.Helper()
	return readOnlyRunWith(t, name, nil, mod, wantCode, allowed...)
}

func readOnlyRunWith(t *testing.T, name string, extra func(string), mod func(o *Options, fx *fixture), wantCode int, allowed ...string) (*fixture, *recorder, string) {
	t.Helper()
	fx := makeFixtureWith(t, true, extra)
	out := filepath.Join(fx.base, "out")
	os.MkdirAll(out, 0o755)
	before := snapshot(t, fx.root)
	parent := listing(t, fx.base)
	rec := newRecorder(t, fx.root, fx.fifo, filepath.Join(fx.watched, "target.bin"), filepath.Join(fx.watched, "dir"), fx.outside)
	o := opts(rec, out, fx.root)
	o.DupLog = filepath.Join(out, "dup.jsonl")
	if mod != nil {
		mod(&o, fx)
	}
	_, res, term, err := run(t, o)
	if err != nil {
		t.Fatalf("%s: refused: %v", name, err)
	}
	if res.Code != wantCode {
		t.Errorf("%s: exit %d, want %d\n%s", name, res.Code, wantCode, term)
	}
	if after := snapshot(t, fx.root); after != before {
		t.Errorf("%s: the tree changed:\n%s", name, diffLines(before, after))
	}
	if now := listing(t, fx.base); now != parent {
		t.Errorf("%s: the fixture's parent folder changed:\n%s\nnow\n%s", name, parent, now)
	}
	ok := map[string]bool{}
	for _, a := range allowed {
		ok[a] = true
	}
	ents, _ := os.ReadDir(out)
	for _, e := range ents {
		if !ok[e.Name()] {
			t.Errorf("%s: the scan made %s", name, e.Name())
		}
	}
	return fx, rec, term
}

func diffLines(a, b string) string {
	al, bl := strings.Split(a, "\n"), strings.Split(b, "\n")
	set := map[string]bool{}
	for _, l := range al {
		set[l] = true
	}
	var d []string
	for _, l := range bl {
		if !set[l] {
			d = append(d, "+ "+l)
		}
	}
	set = map[string]bool{}
	for _, l := range bl {
		set[l] = true
	}
	for _, l := range al {
		if !set[l] {
			d = append(d, "- "+l)
		}
	}
	return strings.Join(d, "\n")
}

// The read-only test (10.1, 10.5): a full scan with --duplog and --errors
// outside, through a recorder that fails on any write flag in the fixture,
// any open of the FIFO, a symlink's target or the watched sibling folder.
func TestReadOnlyFull(t *testing.T) {
	fx, rec, _ := readOnlyRun(t, "full", nil, exit.Errors, "dup.jsonl", "errors.txt")
	if n := rec.opens(fx.fifo); n > 0 {
		t.Errorf("the FIFO was opened %d times", n)
	}
	for _, c := range rec.calls {
		if strings.HasPrefix(c, "open ") && strings.Contains(c, fx.watched) {
			t.Errorf("a symlink was followed: %s", c)
		}
	}
	log, _ := os.ReadFile(filepath.Join(fx.base, "out", "errors.txt"))
	errs := 0
	for _, l := range strings.Split(string(log), "\n") {
		if strings.Contains(l, "secret.bin") && !strings.Contains(l, "note:") {
			errs++
		}
	}
	if errs != 1 {
		t.Errorf("the unreadable file should be one error:\n%s", log)
	}
}

func TestReadOnlyFilesOnly(t *testing.T) {
	// The unreadable file has a size no other file has, so files-only never
	// opens it: no error (5.12.2).
	readOnlyRun(t, "files-only", func(o *Options, _ *fixture) { o.Mode = FilesOnly }, exit.OK, "dup.jsonl", "errors.txt")
}

func TestReadOnlyStudy(t *testing.T) {
	_, _, term := readOnlyRun(t, "study", func(o *Options, fx *fixture) {
		o.Mode, o.DupLog = Study, ""
		o.MaskStats = filepath.Join(fx.base, "out", "mask.txt")
	}, exit.Errors, "mask.txt", "errors.txt")
	if !strings.Contains(term, "--- qclone mask study 2 ---") {
		t.Errorf("no study block on the terminal:\n%s", term)
	}
}

// Interrupted halfway (a hook stops the scan, as the first Ctrl-C does):
// exit 130, a partial dup log, and the tree unchanged.
func TestReadOnlyInterrupted(t *testing.T) {
	var s *Scan
	fx, _, _ := readOnlyRun(t, "interrupted", func(o *Options, fx *fixture) {
		o.Hooks = &Hooks{AfterFiles: 8, Pause: func() { s.Stop("interrupt") }}
		hookScan = &s
	}, exit.Stopped, "dup.jsonl", "errors.txt")
	hookScan = nil
	h := header(t, filepath.Join(fx.base, "out", "dup.jsonl"))
	if h["complete"] != false || h["stopped_by"] != "interrupt" {
		t.Errorf("the dup log's header: %v", h)
	}
}

// At a tiny budget (1 MiB), on the simulated spinning disk, the scan stops
// (exit 3), with a partial dup log. The fixture gets a few thousand more
// small files, so its file table alone is past 1 MiB.
func TestReadOnlyMemory(t *testing.T) {
	many := func(root string) {
		for i := 0; i < 6000; i++ {
			write(t, filepath.Join(root, "many", fmt.Sprintf("%d", i/500), fmt.Sprintf("f%04d", i)), []byte(fmt.Sprint(i)))
		}
	}
	fx, _, _ := readOnlyRunWith(t, "memory", many, func(o *Options, fx *fixture) {
		o.Buffer = 1 << 20
		o.Sim = map[int]sim.Drive{0: sim.NewHDD(fastSpinning())}
	}, exit.Memory, "dup.jsonl", "errors.txt")
	h := header(t, filepath.Join(fx.base, "out", "dup.jsonl"))
	if h["complete"] != false || h["stopped_by"] != "memory" {
		t.Errorf("the dup log's header: %v", h)
	}
}

// hookScan lets a hook reach the scan being prepared.
var hookScan **Scan
