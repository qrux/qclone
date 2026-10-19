//go:build darwin || linux

package cleanup_test

import (
	"bufio"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"

	"qclone/internal/cleanup"
	"qclone/internal/exit"
	"qclone/internal/scan"
)

// Without --apply nothing changes: the snapshot is the same in every field
// but access time, change time included, and the counts by kind and by name
// are the slow count's (spec qclone-v7.3 7.2, 7.8, 10.17).
func TestCountOnly(t *testing.T) {
	f := buildFixture(t, true)
	before, outside := takeSnapshot(t, f.root), takeSnapshot(t, f.outside)
	baseList := listing(t, f.base)
	want := refCounts(t, f.root)

	code, out := run(t, options(f, false, filepath.Join(f.base, "errs.txt")))
	if code != exit.OK {
		t.Errorf("exit %d, want 0", code)
	}
	sameSnapshot(t, "count only", before, takeSnapshot(t, f.root), false)
	sameSnapshot(t, "count only, outside", outside, takeSnapshot(t, f.outside), false)
	sameListing(t, "count only", baseList, listing(t, f.base))

	r := checkReport(t, "count only", out, f, want, want.attrs, want.withRecords, want.byName)
	if r.applied || r.failedLine {
		t.Errorf("a count-only report says it removed or failed:\n%s", out)
	}
	// The slow count is checked against what the fixture was built to hold.
	links, files := 0, 5
	if linkRecords {
		links = 1
	}
	if f.locked != "" {
		files++
	}
	if want.dirs != 2 || want.links != links || want.files != files || want.byName[otherNames] != 1 || want.byName["v"] != files+links+2 {
		t.Errorf("the slow count is off: %+v", want)
	}
}

// --apply takes off every record under the ROOT and nothing else: the uchg
// file keeps its records and its flag and is the run's one failed entry
// (exit 1), the link's outside target keeps its records, and every other
// field is as it was but change and access times. A second --apply removes
// nothing more, changes nothing at all, and exits 1 again for the uchg file
// alone (7.3, 7.7, 7.16, 10.17).
func TestApply(t *testing.T) {
	f := buildFixture(t, true)
	before, outside := takeSnapshot(t, f.root), takeSnapshot(t, f.outside)
	want := refCounts(t, f.root)
	lockedRel := ""
	lockedAttrs := 0
	wantCode := exit.OK
	if f.locked != "" {
		lockedRel = "locked.txt"
		lockedAttrs = len(recordNames)
		wantCode = exit.Errors
	}

	errs1 := filepath.Join(f.base, "errs-1.txt")
	code, out := run(t, options(f, true, errs1))
	if code != wantCode {
		t.Errorf("exit %d, want %d", code, wantCode)
	}
	after := takeSnapshot(t, f.root)
	for p, e := range after {
		for n := range e.xattrs {
			if strings.HasPrefix(n, cleanup.Prefix) && p != lockedRel {
				t.Errorf("%s still has %s after --apply", p, n)
			}
		}
	}
	sameSnapshot(t, "--apply", before.withoutRecords(lockedRel), after, true)
	sameSnapshot(t, "--apply, outside", outside, takeSnapshot(t, f.outside), false)

	byName := map[string]int{}
	for n, c := range want.byName {
		byName[n] = c
		if contains(recordNames, n) && f.locked != "" {
			byName[n]--
		}
	}
	touched := want.withRecords
	if f.locked != "" {
		touched--
	}
	r := checkReport(t, "--apply", out, f, want, want.attrs-lockedAttrs, touched, byName)
	if !r.applied {
		t.Errorf("the report doesn't say it removed:\n%s", out)
	}

	if f.locked == "" {
		if exists(errs1) {
			t.Errorf("a clean --apply made an error file")
		}
		return
	}
	if e := after[lockedRel]; e.flags&ufImmutable == 0 {
		t.Errorf("locked.txt lost uchg: flags %#x", e.flags)
	}
	if got := prefixed(t, f.locked); len(got) != len(recordNames) {
		t.Errorf("locked.txt has %d records left, want all %d", len(got), len(recordNames))
	}
	if !r.failedLine || r.failedEntries != 1 || r.failedAttrs != len(recordNames) {
		t.Errorf("want a failed line for 1 entry and %d attributes kept:\n%s", len(recordNames), out)
	}
	checkErrorFile(t, errs1, f.locked)

	// The second run: nothing to remove, nothing changed, ctime included.
	errs2 := filepath.Join(f.base, "errs-2.txt")
	code, out = run(t, options(f, true, errs2))
	if code != exit.Errors {
		t.Errorf("second --apply: exit %d, want 1", code)
	}
	sameSnapshot(t, "second --apply", after, takeSnapshot(t, f.root), false)
	// Only the uchg file still carries records; nothing is removed.
	again := counts{entries: want.entries, files: 1}
	r = checkReport(t, "second --apply", out, f, again, 0, 0, map[string]int{})
	if !r.failedLine || r.failedEntries != 1 || r.failedAttrs != len(recordNames) {
		t.Errorf("second --apply: want a failed line for 1 entry and %d attributes kept:\n%s", len(recordNames), out)
	}
	checkErrorFile(t, errs2, f.locked)
}

// checkErrorFile: the error file holds lines for the one entry that failed
// and no other, each with the operation, the path, the attribute's name and
// the reason (7.7), and it's mode 0600.
func checkErrorFile(t *testing.T, path, failed string) {
	t.Helper()
	fi, err := os.Stat(path)
	if err != nil {
		t.Errorf("no error file: %v", err)
		return
	}
	if fi.Mode().Perm() != 0o600 {
		t.Errorf("the error file is mode %o, want 0600", fi.Mode().Perm())
	}
	fh, _ := os.Open(path)
	defer fh.Close()
	sc := bufio.NewScanner(fh)
	lines := 0
	for sc.Scan() {
		l := sc.Text()
		if strings.HasPrefix(l, "#") {
			continue
		}
		lines++
		if !strings.Contains(l, " remove ") || !strings.Contains(l, failed+":") || !strings.Contains(l, cleanup.Prefix) || !strings.Contains(l, "operation not permitted") {
			t.Errorf("an error line without the operation, the path, the name and the reason: %q", l)
		}
	}
	if lines == 0 {
		t.Errorf("the error file has no error line")
	}
}

// fakeFS is the real file systems with statfs faked (10.6): mount flags the
// test machine doesn't have. It also counts what the run calls, so a test
// can see the seam was used and that no file was ever opened (7.5: no file
// data is read).
type fakeFS struct {
	scan.OS
	vol                     scan.Volume
	mu                      sync.Mutex
	statfs, dirs, fileOpens int
}

func (f *fakeFS) Statfs(string) (scan.Volume, error) {
	f.mu.Lock()
	f.statfs++
	f.mu.Unlock()
	return f.vol, nil
}

func (f *fakeFS) OpenDir(p string) (*os.File, error) {
	f.mu.Lock()
	f.dirs++
	f.mu.Unlock()
	return f.OS.OpenDir(p)
}

func (f *fakeFS) OpenFile(p string, flags int) (*os.File, error) {
	f.mu.Lock()
	f.fileOpens++
	f.mu.Unlock()
	return f.OS.OpenFile(p, flags)
}

// A ROOT on a volume mounted read-only is refused with exit 18, with and
// without --apply, before anything is walked or created; the refusal's
// lines name the volume by its mount point, quoted, and no other path
// (7.6, 10.17).
func TestReadOnlyVolume(t *testing.T) {
	const mount = "/fake mount/Old's disk"
	for _, apply := range []bool{false, true} {
		for _, defaultErrs := range []bool{false, true} {
			t.Run(fmt.Sprintf("apply=%v,default-errors=%v", apply, defaultErrs), func(t *testing.T) {
				f := buildFixture(t, false)
				cwd := filepath.Join(f.base, "cwd")
				os.Mkdir(cwd, 0o755)
				t.Chdir(cwd)
				before, baseList := takeSnapshot(t, f.root), listing(t, f.base)
				opt := options(f, apply, filepath.Join(f.base, "errs.txt"))
				if defaultErrs {
					opt.Errors = ""
				}
				fsys := &fakeFS{vol: scan.Volume{Type: "apfs", ReadOnly: true, NoAtime: true, MountPoint: mount}}
				opt.FS = fsys
				r, err := cleanup.Prepare(opt)
				var ref *exit.Refusal
				if !errors.As(err, &ref) {
					t.Fatalf("apply %v: Prepare gave %v (run %v), want a refusal", apply, err, r != nil)
				}
				if ref.Code != exit.ReadOnly {
					t.Errorf("apply %v: code %d, want 18", apply, ref.Code)
				}
				lines := strings.Join(ref.Lines, "\n")
				wantLine := `qclone: root 1's volume '/fake mount/Old'\''s disk' is mounted read-only; nothing can be removed (exit 18)`
				if lines != wantLine {
					t.Errorf("apply %v: the refusal is\n  %s\nwant\n  %s", apply, lines, wantLine)
				}
				if rest := strings.Replace(lines, `'/fake mount/Old'\''s disk'`, "", 1); strings.Contains(rest, "/") {
					t.Errorf("apply %v: the refusal names a path other than the mount point: %s", apply, lines)
				}
				if len(ref.Paths) != 1 || ref.Paths[0] != "qclone: root 1 is "+quote(f.root) {
					t.Errorf("apply %v: the terminal-only lines are %q, want the root's path", apply, ref.Paths)
				}
				if fsys.dirs != 0 || fsys.fileOpens != 0 {
					t.Errorf("apply %v: the refusal walked (%d folders, %d files opened)", apply, fsys.dirs, fsys.fileOpens)
				}
				sameSnapshot(t, "read-only refusal", before, takeSnapshot(t, f.root), false)
				sameListing(t, "read-only refusal", baseList, listing(t, f.base))
			})
		}
	}
}

// With no noatime rule here (7.5), a volume reported neither noatime nor
// read-only runs as any other: no exit 10. The run goes through the seam and
// never opens a file.
func TestNotNoatimeRuns(t *testing.T) {
	for _, apply := range []bool{false, true} {
		f := buildFixture(t, false)
		want := refCounts(t, f.root)
		opt := options(f, apply, filepath.Join(f.base, "errs.txt"))
		fsys := &fakeFS{vol: scan.Volume{Type: "apfs", MountPoint: "/fake"}}
		opt.FS = fsys
		code, out := run(t, opt)
		if code != exit.OK {
			t.Errorf("apply %v: exit %d, want 0 (10 would be the scan's noatime rule)", apply, code)
		}
		checkReport(t, "not noatime", out, f, want, want.attrs, want.withRecords, want.byName)
		if fsys.statfs == 0 || fsys.dirs == 0 {
			t.Errorf("apply %v: the run didn't go through the seam (statfs %d, folders %d)", apply, fsys.statfs, fsys.dirs)
		}
		if fsys.fileOpens != 0 {
			t.Errorf("apply %v: %d files were opened; no file data is read (7.5)", apply, fsys.fileOpens)
		}
		if apply {
			for _, p := range want.order {
				if got := prefixed(t, filepath.Join(f.root, p)); len(got) > 0 {
					t.Errorf("%s still has %v", p, got)
				}
			}
		}
	}
}

// The other refusals (7.6, 10.7): each comes from Prepare as an
// *exit.Refusal with its own code, and nothing is created or changed.
func TestRefusals(t *testing.T) {
	cases := []struct {
		name string
		code int
		opt  func(f *fixture) cleanup.Options
	}{
		{"errors in the root", exit.Inside, func(f *fixture) cleanup.Options {
			return options(f, true, filepath.Join(f.root, "errs.txt"))
		}},
		{"errors deeper in the root", exit.Inside, func(f *fixture) cleanup.Options {
			return options(f, true, filepath.Join(f.root, "folder-rec", "deeper-folder", "errs.txt"))
		}},
		{"errors through a symlinked parent outside", exit.Inside, func(f *fixture) cleanup.Options {
			link := filepath.Join(f.outside, "into-root")
			if err := os.Symlink(filepath.Join(f.root, "folder-rec"), link); err != nil {
				t.Fatal(err)
			}
			return options(f, true, filepath.Join(link, "errs.txt"))
		}},
		{"errors relative, with the current folder in the root", exit.Inside, func(f *fixture) cleanup.Options {
			t.Chdir(filepath.Join(f.root, "folder-rec"))
			return options(f, true, "errs.txt")
		}},
		{"default errors, with the current folder in the root", exit.Inside, func(f *fixture) cleanup.Options {
			t.Chdir(filepath.Join(f.root, "folder-rec"))
			return options(f, true, "")
		}},
		{"default errors, count only, with the current folder the root", exit.Inside, func(f *fixture) cleanup.Options {
			t.Chdir(f.root)
			return options(f, false, "")
		}},
		{"two roots, the second inside the first", exit.Nested, func(f *fixture) cleanup.Options {
			o := options(f, true, filepath.Join(f.base, "errs.txt"))
			o.Roots = []string{f.root, filepath.Join(f.root, "folder-rec")}
			return o
		}},
		{"two roots, the first inside the second", exit.Nested, func(f *fixture) cleanup.Options {
			o := options(f, false, filepath.Join(f.base, "errs.txt"))
			o.Roots = []string{filepath.Join(f.root, "folder-rec", "deeper-folder"), f.root}
			return o
		}},
		{"a root that's a file", exit.NotDir, func(f *fixture) cleanup.Options {
			o := options(f, true, filepath.Join(f.base, "errs.txt"))
			o.Roots = []string{filepath.Join(f.root, "alpha.txt")}
			return o
		}},
		{"a root that's a link to a file", exit.NotDir, func(f *fixture) cleanup.Options {
			o := options(f, true, filepath.Join(f.base, "errs.txt"))
			o.Roots = []string{filepath.Join(f.root, "outside-link")}
			return o
		}},
	}
	if platformName == "macOS" {
		cases = append(cases, struct {
			name string
			code int
			opt  func(f *fixture) cleanup.Options
		}{"errors in the root spelled in other letter case", exit.Inside, func(f *fixture) cleanup.Options {
			up := filepath.Join(filepath.Dir(f.root), "FX")
			if _, err := os.Stat(up); err != nil {
				t.Skip("the temporary folder's volume is case-sensitive")
			}
			return options(f, true, filepath.Join(up, "errs.txt"))
		}})
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			f := buildFixture(t, false)
			before := takeSnapshot(t, f.root)
			opt := c.opt(f) // may add a link outside, so that snapshot and the listing come after
			outside := takeSnapshot(t, f.outside)
			baseList := listing(t, f.base)
			var term strings.Builder
			opt.Term = &term
			r, err := cleanup.Prepare(opt)
			var ref *exit.Refusal
			if !errors.As(err, &ref) {
				t.Fatalf("Prepare gave %v (a run: %v), want a refusal with exit %d", err, r != nil, c.code)
			}
			if ref.Code != c.code {
				t.Errorf("code %d, want %d: %s", ref.Code, c.code, ref.Error())
			}
			if last := ref.Lines[len(ref.Lines)-1]; !strings.HasSuffix(last, fmt.Sprintf("(exit %d)", c.code)) {
				t.Errorf("the reason's line doesn't end with its code: %q", last)
			}
			if strings.Contains(ref.Error(), "/") {
				t.Errorf("the refusal's lines name a path: %s", ref.Error())
			}
			if term.Len() != 0 {
				t.Errorf("Prepare wrote on the terminal: %q", term.String())
			}
			sameSnapshot(t, c.name, before, takeSnapshot(t, f.root), false)
			sameSnapshot(t, c.name+", outside", outside, takeSnapshot(t, f.outside), false)
			sameListing(t, c.name, baseList, listing(t, f.base))
		})
	}
}

// captureStd runs fn with os.Stdout and os.Stderr pointed at pipes, and
// returns what reached each.
func captureStd(t *testing.T, fn func()) (stdout, stderr string) {
	t.Helper()
	ro, wo, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	re, we, err := os.Pipe()
	if err != nil {
		t.Fatal(err)
	}
	var outB, errB []byte
	var wg sync.WaitGroup
	wg.Add(2)
	go func() { outB, _ = io.ReadAll(ro); wg.Done() }()
	go func() { errB, _ = io.ReadAll(re); wg.Done() }()
	oldOut, oldErr := os.Stdout, os.Stderr
	os.Stdout, os.Stderr = wo, we
	func() {
		defer func() { os.Stdout, os.Stderr = oldOut, oldErr }()
		fn()
	}()
	wo.Close()
	we.Close()
	wg.Wait()
	ro.Close()
	re.Close()
	return string(outB), string(errB)
}

// Nothing goes to stdout or stderr (7.8): with a terminal, everything is on
// it; with none, nothing is shown anywhere, and a clean run leaves no file
// behind. A refusal is returned, not printed.
func TestChannels(t *testing.T) {
	for _, withTerm := range []bool{true, false} {
		for _, apply := range []bool{false, true} {
			t.Run(fmt.Sprintf("terminal=%v,apply=%v", withTerm, apply), func(t *testing.T) {
				f := buildFixture(t, false)
				cwd := filepath.Join(f.base, "cwd")
				os.Mkdir(cwd, 0o755)
				t.Chdir(cwd)
				var term strings.Builder
				code := -1
				stdout, stderr := captureStd(t, func() {
					opt := options(f, apply, "") // the default error file, in cwd
					if withTerm {
						opt.Term = &term
					}
					r, err := cleanup.Prepare(opt)
					if err != nil {
						return
					}
					code = r.Do()
					// And a refusal, through the same calls.
					bad := options(f, apply, filepath.Join(f.root, "errs.txt"))
					if withTerm {
						bad.Term = &term
					}
					cleanup.Prepare(bad)
				})
				if code != exit.OK {
					t.Errorf("exit %d, want 0", code)
				}
				if stdout != "" || stderr != "" {
					t.Errorf("the package wrote on stdout %q and stderr %q", stdout, stderr)
				}
				if withTerm && !strings.Contains(term.String(), "remove-revfs-xattrs: ") {
					t.Errorf("nothing on the terminal: %q", term.String())
				}
				if got := listing(t, cwd); len(got) != 1 {
					t.Errorf("a clean run left files in the current folder: %q", got[1:])
				}
			})
		}
	}
}

// Ctrl-C halfway (7.16): the run stops after the entry in hand with exit
// 130; the entries done keep their removals, the rest keep their records,
// and a rerun finishes the job.
func TestInterrupt(t *testing.T) {
	f := buildFixture(t, false)
	want := refCounts(t, f.root)
	const k = 5
	if len(want.order) <= k+2 {
		t.Fatalf("the fixture is too small to stop halfway: %d entries", len(want.order))
	}
	var r *cleanup.Run
	opt := options(f, true, filepath.Join(f.base, "errs-1.txt"))
	opt.AfterEntries = k
	opt.Pause = func() { r.Stop() }
	var term strings.Builder
	opt.Term = &term
	r, err := cleanup.Prepare(opt)
	if err != nil {
		t.Fatal(err)
	}
	if code := r.Do(); code != exit.Stopped {
		t.Errorf("exit %d, want 130", code)
	}
	if !strings.Contains(term.String(), "stopped (Ctrl-C)") {
		t.Errorf("the report doesn't say it stopped:\n%s", term.String())
	}
	// Hard-linked files are one inode: what's done to one path is done to
	// the other, so the slow count's order (first path only) says what to
	// expect for each inode.
	removed, left := 0, 0
	for i, p := range want.order {
		got := len(prefixed(t, filepath.Join(f.root, p)))
		switch {
		case i < k && got != 0:
			t.Errorf("%s (entry %d, before the stop) still has %d records", p, i+1, got)
		case i >= k && got != want.records[p]:
			t.Errorf("%s (entry %d, after the stop) has %d records, want its %d", p, i+1, got, want.records[p])
		case i < k:
			removed += want.records[p]
		default:
			left += want.records[p]
		}
	}
	if removed == 0 || left == 0 {
		t.Fatalf("not a halfway stop: %d removed, %d left", removed, left)
	}
	if m := reRemoved.FindStringSubmatch(term.String()); m == nil || num(t, m[1]) != removed {
		t.Errorf("the stopped report should say %d removed:\n%s", removed, term.String())
	}

	code, out := run(t, options(f, true, filepath.Join(f.base, "errs-2.txt")))
	if code != exit.OK {
		t.Errorf("rerun: exit %d, want 0", code)
	}
	if m := reRemoved.FindStringSubmatch(out); m == nil || num(t, m[1]) != left {
		t.Errorf("the rerun should say %d removed:\n%s", left, out)
	}
	for _, p := range want.order {
		if got := prefixed(t, filepath.Join(f.root, p)); len(got) > 0 {
			t.Errorf("after the rerun %s still has %v", p, got)
		}
	}
	if exists(filepath.Join(f.base, "errs-1.txt")) || exists(filepath.Join(f.base, "errs-2.txt")) {
		t.Errorf("a run without errors made an error file")
	}
}

// No helpers (10.8): with a fake qclone-sign and a fake smartctl first on
// PATH, a count and an --apply both finish and neither was started.
func TestNoHelpers(t *testing.T) {
	f := buildFixture(t, false)
	bin := filepath.Join(f.base, "bin")
	marker := filepath.Join(f.base, "helper-was-run")
	os.Mkdir(bin, 0o755)
	for _, name := range []string{"qclone-sign", "smartctl"} {
		script := "#!/bin/sh\necho \"$0 $*\" >> '" + marker + "'\n"
		if err := os.WriteFile(filepath.Join(bin, name), []byte(script), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	t.Setenv("PATH", bin+string(os.PathListSeparator)+os.Getenv("PATH"))
	for _, apply := range []bool{false, true} {
		if code, out := run(t, options(f, apply, filepath.Join(f.base, "errs.txt"))); code != exit.OK {
			t.Errorf("apply %v: exit %d, want 0:\n%s", apply, code, out)
		}
	}
	if b, err := os.ReadFile(marker); err == nil {
		t.Errorf("a helper was started: %s", b)
	}
}

// A ROOT may be a symlink to the folder meant (Prepare follows it with Stat,
// as the scan does, scan.FS.Stat): the folder's own records are removed like
// any other entry's, and the link isn't "changed".
func TestRootThroughSymlink(t *testing.T) {
	f := buildFixture(t, false)
	link := filepath.Join(f.outside, "root-link")
	if err := os.Symlink(f.root, link); err != nil {
		t.Fatal(err)
	}
	errs := filepath.Join(f.base, "errs.txt")
	opt := options(f, true, errs)
	opt.Roots = []string{link}
	code, out := run(t, opt)
	if code != exit.OK {
		b, _ := os.ReadFile(errs)
		t.Errorf("a ROOT given as a link to a folder: exit %d, want 0; error file:\n%s", code, b)
	}
	if got := prefixed(t, f.root); len(got) > 0 {
		t.Errorf("the ROOT folder's own records weren't removed through the link: %v\n%s", got, out)
	}
	for _, p := range []string{"alpha.txt", "folder-rec"} {
		if got := prefixed(t, filepath.Join(f.root, p)); len(got) > 0 {
			t.Errorf("%s still has %v", p, got)
		}
	}
}

// What the refusal above guards against: with --errors spelled through a
// symlinked folder outside that leads into the ROOT, the first error (the
// uchg file's) must not make the error file inside the tree (7.6: "so even
// this mode creates nothing in the tree").
func TestErrorFileThroughSymlinkStaysOut(t *testing.T) {
	f := buildFixture(t, true)
	if f.locked == "" {
		t.Skip("needs the uchg file to make an error (macOS)")
	}
	link := filepath.Join(f.outside, "into-root")
	if err := os.Symlink(filepath.Join(f.root, "folder-rec"), link); err != nil {
		t.Fatal(err)
	}
	opt := options(f, true, filepath.Join(link, "errs.txt"))
	r, err := cleanup.Prepare(opt)
	if err != nil {
		return // refused, as it should be
	}
	r.Do()
	if inside := filepath.Join(f.root, "folder-rec", "errs.txt"); exists(inside) {
		t.Errorf("the error file was made inside the ROOT, at folder-rec/errs.txt, through --errors' symlinked parent")
	}
}
