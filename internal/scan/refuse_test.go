package scan

import (
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"

	"qclone/internal/exit"
	"qclone/internal/ui"
)

// refusal prepares a scan that must be refused with code, and checks that
// nothing was created anywhere: the tree, its parent folder and the outputs'
// folder are as they were.
func refusal(t *testing.T, fx *fixture, o Options, code int) *exit.Refusal {
	t.Helper()
	before, parent := snapshot(t, fx.root), listing(t, fx.base)
	s, err := Prepare(o)
	if err == nil {
		s.closeOutputs()
		t.Fatalf("not refused (want exit %d)", code)
	}
	var r *exit.Refusal
	if !errors.As(err, &r) {
		t.Fatalf("not a refusal: %v", err)
	}
	if r.Code != code {
		t.Errorf("exit %d, want %d: %v", r.Code, code, r.Lines)
	}
	if !strings.HasSuffix(r.Lines[len(r.Lines)-1], "(exit "+itoa(code)+")") {
		t.Errorf("the reason's line doesn't end with its code: %q", r.Lines)
	}
	if snapshot(t, fx.root) != before || listing(t, fx.base) != parent {
		t.Error("a refusal changed or created something")
	}
	for _, l := range r.Lines {
		if strings.Contains(l, fx.root) {
			t.Errorf("a stderr line names a path: %q", l)
		}
	}
	return r
}

func itoa(n int) string { return strings.TrimSpace(strings.Repeat(" ", 0) + fmtInt(n)) }

func fmtInt(n int) string {
	if n == 0 {
		return "0"
	}
	var b []byte
	for ; n > 0; n /= 10 {
		b = append([]byte{byte('0' + n%10)}, b...)
	}
	return string(b)
}

// Access times (10.6): a volume not mounted noatime or read-only is refused
// (10), with the remount command for its mount point, quoted, the macOS or
// the Linux form, and the mention of --ignore-noatime; reporting noatime or
// read-only it runs. No file is opened with O_NOATIME (the recorder checks).
func TestNoatimeRefused(t *testing.T) {
	fx := makeFixture(t, false)
	out := filepath.Join(fx.base, "out")
	os.MkdirAll(out, 0o755)
	for _, mp := range []string{"/Volumes/Photos", "/Volumes/Bob's Disk", "/Volumes/odd\x1bname"} {
		rec := newRecorder(t, fx.root)
		rec.vol = &Volume{Type: "apfs", MountPoint: mp}
		o := opts(rec, out, fx.root)
		r := refusal(t, fx, o, exit.NoAtime)
		all := strings.Join(r.Lines, "\n")
		form := "sudo mount -u -o noatime "
		if runtime.GOOS == "linux" {
			form = "sudo mount -o remount,noatime "
		}
		if !strings.Contains(all, form+ui.ShellQuote(mp)) {
			t.Errorf("no remount command for %q:\n%s", mp, all)
		}
		if !strings.Contains(all, "--ignore-noatime") || !strings.Contains(all, "root 1's volume") {
			t.Errorf("the block lacks --ignore-noatime or the root's number:\n%s", all)
		}
		if strings.ContainsRune(all, 0x1b) {
			t.Error("an escape character reached the lines")
		}
		if len(r.Paths) != 1 || !strings.Contains(r.Paths[0], ui.ShellQuote(fx.root)) {
			t.Errorf("the terminal-only lines: %q", r.Paths)
		}
	}
	if q := ui.ShellQuote("/Volumes/Bob's Disk"); q != `'/Volumes/Bob'\''s Disk'` {
		t.Errorf("a ' quoted as %s", q)
	}
	if q := ui.ShellQuote("/Volumes/odd\x1bname"); q != `$'/Volumes/odd\x1bname'` {
		t.Errorf("a control byte quoted as %s", q)
	}
	for _, v := range []Volume{{Type: "apfs", NoAtime: true}, {Type: "hfs", ReadOnly: true}} {
		rec := newRecorder(t, fx.root, fx.fifo)
		v := v
		rec.vol = &v
		o := opts(rec, t.TempDir(), fx.root)
		if _, res, term, err := run(t, o); err != nil || res.Code > 1 {
			t.Errorf("%+v: %v, exit %d\n%s", v, err, res.Code, term)
		}
	}
	// --ignore-noatime: it runs, and says access times may change.
	rec := newRecorder(t, fx.root, fx.fifo)
	rec.vol = &Volume{Type: "apfs", MountPoint: "/x"}
	o := opts(rec, t.TempDir(), fx.root)
	o.IgnoreNoatime = true
	_, _, term, err := run(t, o)
	if err != nil || !strings.Contains(term, "may be updated by the reads") {
		t.Errorf("--ignore-noatime: %v\n%s", err, term)
	}
}

// With --cross-mounts, a second file system under the root that isn't
// noatime isn't entered, and is counted (5.3.3).
func TestCrossMountNotNoatime(t *testing.T) {
	fx := makeFixture(t, false)
	rec := newRecorder(t, fx.root, fx.fifo)
	sub := filepath.Join(fx.root, "a")
	rec.devs[sub] = 0x7777
	rec.volumes[sub] = Volume{Type: "exfat", MountPoint: sub}
	for _, cross := range []bool{false, true} {
		out := t.TempDir()
		o := opts(rec, out, fx.root)
		o.CrossMounts = cross
		s, _, _, err := run(t, o)
		if err != nil {
			t.Fatal(err)
		}
		if n := s.c.mountsNotEntered.Load() + s.c.mountsNoAtime.Load(); n != 1 {
			t.Errorf("cross %v: %d mount points not entered, want 1", cross, n)
		}
		for _, c := range rec.calls {
			if strings.HasPrefix(c, "opendir "+sub) {
				t.Errorf("cross %v: entered the mount: %s", cross, c)
			}
		}
		if cross && s.c.mountsNoAtime.Load() != 1 {
			t.Error("the mount wasn't counted as not noatime")
		}
	}
}

// Refusals (10.7), each with its own code and nothing created anywhere.
func TestRefusals(t *testing.T) {
	fx := makeFixture(t, false)
	out := filepath.Join(fx.base, "out")
	os.MkdirAll(out, 0o755)
	rec := newRecorder(t, fx.root)
	base := func() Options { o := opts(rec, out, fx.root); return o }
	// --duplog inside the tree; through a symlinked parent outside; spelled
	// with other letter case (macOS, which ignores case): 11.
	o := base()
	o.DupLog = filepath.Join(fx.root, "a", "dup.jsonl")
	refusal(t, fx, o, exit.Inside)
	link := filepath.Join(fx.base, "alias")
	os.Symlink(filepath.Join(fx.root, "a"), link)
	o = base()
	o.DupLog = filepath.Join(link, "dup.jsonl")
	refusal(t, fx, o, exit.Inside)
	if runtime.GOOS == "darwin" {
		o = base()
		o.DupLog = filepath.Join(strings.Replace(fx.root, "tree", "TREE", 1), "dup.jsonl")
		refusal(t, fx, o, exit.Inside)
	}
	// An existing file; an existing symlink: 12.
	o = base()
	o.DupLog = filepath.Join(out, "exists")
	os.WriteFile(o.DupLog, nil, 0o600)
	refusal(t, fx, o, exit.Exists)
	o = base()
	o.DupLog = filepath.Join(out, "a-link")
	os.Symlink("/nonexistent-target", o.DupLog)
	refusal(t, fx, o, exit.Exists)
	// A missing folder: 13.
	o = base()
	o.DupLog = filepath.Join(out, "missing", "dup.jsonl")
	refusal(t, fx, o, exit.Create)
	// --errors inside; the default error file with the current folder inside: 11.
	o = base()
	o.Errors = filepath.Join(fx.root, "errors.txt")
	refusal(t, fx, o, exit.Inside)
	o = base()
	o.Errors = ""
	t.Chdir(filepath.Join(fx.root, "a"))
	refusal(t, fx, o, exit.Inside)
	t.Chdir(fx.base)
	// Two roots, one inside the other: 14. A root that's a file: 15.
	o = base()
	o.Roots = []string{fx.root, filepath.Join(fx.root, "a")}
	refusal(t, fx, o, exit.Nested)
	o = base()
	o.Roots = []string{filepath.Join(fx.root, "small.cfg")}
	refusal(t, fx, o, exit.NotDir)
	o = base()
	o.Roots = []string{filepath.Join(fx.root, "nothing")}
	refusal(t, fx, o, exit.NotDir)
	// An SSD root with a 1 GiB budget: 17.
	o = base()
	o.Buffer = 1 << 30
	r := refusal(t, fx, o, exit.Hold)
	if !strings.Contains(r.Lines[0], "give 1.25G or more") {
		t.Errorf("17's line: %q", r.Lines)
	}
	if ents, _ := os.ReadDir(out); len(ents) != 2 { // exists and a-link, made by this test
		var ns []string
		for _, e := range ents {
			ns = append(ns, e.Name())
		}
		t.Errorf("the outputs' folder holds %q", ns)
	}
}

// The hold's size, and the open-files cap (5.7.3, 10.9).
func TestHoldAndOpenCap(t *testing.T) {
	for b, want := range map[int64]int64{2 << 30: 1 << 30, 8 << 30: 2 << 30, 32 << 30: 4 << 30, 1300 << 20: 1 << 30} {
		if got := holdFor(b); got != want {
			t.Errorf("budget %d: hold %d, want %d", b, got, want)
		}
	}
	for _, c := range []struct {
		hold, chunk int64
		want        int
	}{{1 << 30, 256 << 10, 1024}, {1 << 30, 1 << 20, 256}, {4 << 30, 256 << 10, 1024}} {
		if n := min(int64(1024), c.hold/(headDepth*c.chunk)); int(n) != c.want {
			t.Errorf("hold %d, chunk %d: cap %d, want %d", c.hold, c.chunk, n, c.want)
		}
	}
}
