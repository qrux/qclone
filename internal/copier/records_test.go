package copier

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"testing"

	"qclone/internal/plan"
	"qclone/internal/tag"
	"qclone/internal/xattr"
)

// recordNames are the eight attributes of a v6.2 hash record.
var recordNames = []string{"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"}

// writeRecord gives path a full v6.2 record, as v6.2 wrote them (the values
// only look like one: nothing reads them now).
func writeRecord(t *testing.T, path string) {
	t.Helper()
	for _, n := range recordNames {
		if err := xattr.Set(path, recordPrefix+n, []byte("00"+n)); err != nil {
			t.Fatal(err)
		}
	}
}

// noRecord: path carries no user.qrux.revfs.* attribute.
func noRecord(t *testing.T, path string) {
	t.Helper()
	names, _ := xattr.List(path)
	for _, n := range names {
		if strings.HasPrefix(n, recordPrefix) {
			t.Errorf("%s carries %s", filepath.Base(path), n)
		}
	}
}

// attrSnapshot is every entry's type, mode, size, times (but access),
// attribute names and values, and data under root, for comparing before and
// after.
func attrSnapshot(t *testing.T, root string) string {
	t.Helper()
	var lines []string
	filepath.Walk(root, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			t.Fatal(err)
		}
		st := fi.Sys().(*syscall.Stat_t)
		l := fmt.Sprintf("%s %v %d %d %v ctime=%v", p, fi.Mode(), fi.Size(), st.Ino, fi.ModTime().UnixNano(), ctime(st))
		names, _ := xattr.List(p)
		sort.Strings(names)
		for _, n := range names {
			v, _ := xattr.Get(p, n)
			l += fmt.Sprintf(" %s=%x", n, v)
		}
		if fi.Mode().IsRegular() {
			l += fmt.Sprintf(" sum=%x", sum(t, p))
		}
		lines = append(lines, l)
		return nil
	})
	return strings.Join(lines, "\n")
}

// A source carrying v6.2 records, a Finder tag and an unrelated attribute:
// the copy gets the tag and the attribute, never a record, and the source is
// left exactly as it was, records included (spec qclone-v7.3 6.1-6.3, 10.15).
func TestNoRecordsWrittenOrCopied(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a.bin", 3<<20 + 7, 0}, {"sub/b.txt", 100, 0}, {"empty", 0, 0}})
	for _, p := range []string{"a.bin", "sub/b.txt", "empty", "sub"} {
		writeRecord(t, filepath.Join(src, p))
	}
	red := tag.Encode([]string{"Red\n6"})
	if tag.Enabled {
		if err := xattr.Set(filepath.Join(src, "a.bin"), tag.Attr, red); err != nil {
			t.Fatal(err)
		}
	}
	xattr.Set(filepath.Join(src, "a.bin"), "user.qrux.test.other", []byte("kept"))
	before := attrSnapshot(t, src)
	o := opts(filepath.Join(base, "e.txt"))
	o.Chunk = 64 << 10
	_, s := run(t, []string{src + "/", dst}, o)
	if s.Errors != 0 || s.FilesDone != 3 {
		t.Fatalf("done %d, errors %d (%s)", s.FilesDone, s.Errors, s.LastError)
	}
	for _, p := range []string{"a.bin", "sub/b.txt", "empty", "sub", "."} {
		noRecord(t, filepath.Join(dst, p))
	}
	if v, _ := xattr.Get(filepath.Join(dst, "a.bin"), "user.qrux.test.other"); string(v) != "kept" {
		t.Errorf("the unrelated attribute wasn't copied: %q", v)
	}
	if tag.Enabled {
		if v, _ := xattr.Get(filepath.Join(dst, "a.bin"), tag.Attr); !bytes.Equal(v, red) {
			t.Errorf("the Finder tag wasn't copied: %x", v)
		}
	}
	if after := attrSnapshot(t, src); after != before {
		t.Errorf("the source changed:\nbefore\n%s\nafter\n%s", before, after)
	}
	sameTree(t, src, dst)
	if m, _ := filepath.Glob(filepath.Join(base, "*mismatch*")); len(m) > 0 {
		t.Errorf("a mismatch file was made: %v", m)
	}
	if m, _ := filepath.Glob("*-qclone-mismatch.txt"); len(m) > 0 {
		t.Errorf("a mismatch file was made here: %v", m)
	}
}

// A copy never starts qclone-sign, beside the binary or on PATH.
func TestNoSigningHelper(t *testing.T) {
	base := t.TempDir()
	bin := filepath.Join(base, "bin")
	os.MkdirAll(bin, 0o755)
	marker := filepath.Join(base, "started")
	fake := "#!/bin/sh\ntouch " + marker + "\n"
	for _, name := range []string{"qclone-sign", "smartctl"} {
		os.WriteFile(filepath.Join(bin, name), []byte(fake), 0o755)
	}
	t.Setenv("PATH", bin+string(os.PathListSeparator)+os.Getenv("PATH"))
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a.bin", 70000, 0}})
	_, s := run(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")))
	if s.Errors != 0 || s.FilesDone != 1 {
		t.Fatalf("done %d, errors %d", s.FilesDone, s.Errors)
	}
	if _, err := os.Stat(marker); err == nil {
		t.Fatal("a helper was started")
	}
}

// The skip rule is size and modification time within 1 s, as in v5, whatever
// either side carries: a destination file with the same size and time but
// other bytes is skipped; one of another size is copied (6.2).
func TestSkipBySizeAndTime(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"same.bin", 5000, 0}, {"other.bin", 5000, 0}})
	run(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")))
	same, other := filepath.Join(dst, "same.bin"), filepath.Join(dst, "other.bin")
	fi, _ := os.Stat(same)
	overwrite(t, same) // other bytes, same size, same time
	writeRecord(t, same)
	writeRecord(t, filepath.Join(src, "same.bin"))
	os.WriteFile(other, []byte("shorter"), 0o644)
	os.Chtimes(other, fi.ModTime(), fi.ModTime())
	want := sum(t, same)
	_, s := run(t, []string{src + "/", dst}, opts(filepath.Join(base, "e2.txt")))
	if s.FilesSkipped != 1 || s.FilesDone != 1 {
		t.Fatalf("skipped %d, copied %d; want 1 and 1", s.FilesSkipped, s.FilesDone)
	}
	if sum(t, same) != want {
		t.Error("same.bin was copied though its size and time matched")
	}
	if sum(t, other) != sum(t, filepath.Join(src, "other.bin")) {
		t.Error("other.bin, of another size, wasn't copied")
	}
}

// overwrite changes a file's bytes in place, keeping its size and time.
func overwrite(t *testing.T, path string) {
	fi, _ := os.Stat(path)
	data, _ := os.ReadFile(path)
	for i := range data {
		data[i] ^= 0xff
	}
	f, _ := os.OpenFile(path, os.O_WRONLY, 0)
	f.WriteAt(data, 0)
	f.Close()
	os.Chtimes(path, fi.ModTime(), fi.ModTime())
}

func TestXattrsCopied(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"sub/f.txt", 10, 0}})
	xattr.Set(filepath.Join(src, "sub/f.txt"), "user.qrux.test.file", []byte("on a file"))
	xattr.Set(filepath.Join(src, "sub"), "user.qrux.test.dir", []byte("on a directory"))
	_, s := run(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")))
	if s.Errors != 0 {
		t.Fatal(s.LastError)
	}
	if v, _ := xattr.Get(filepath.Join(dst, "sub/f.txt"), "user.qrux.test.file"); string(v) != "on a file" {
		t.Errorf("file attribute: %q", v)
	}
	if v, _ := xattr.Get(filepath.Join(dst, "sub"), "user.qrux.test.dir"); string(v) != "on a directory" {
		t.Errorf("directory attribute: %q", v)
	}
}

func yellow(path string) bool {
	tags, _ := tag.Read(path)
	return tag.HasYellow(tags)
}

func TestYellowTags(t *testing.T) {
	if !tag.Enabled {
		t.Skip("no Finder tags here")
	}
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a/ok.txt", 100, 0}, {"a/b/bad.bin", 64 << 10, 0}, {"c/ok.txt", 100, 0}, {"mine/y.txt", 10, 0}})
	tag.Add(filepath.Join(src, "mine/y.txt")) // the source's own yellow
	tag.Add(filepath.Join(src, "mine"))
	bad := ranges{{8192, 4096}}
	e := runWith(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")), func(show string, off int64, n int) error {
		if strings.HasSuffix(show, "bad.bin") {
			return badDrive(bad)(show, off, n)
		}
		return nil
	})
	s := e.Snapshot()
	if s.FilesDone != 3 || s.FilesFailed != 1 {
		t.Fatalf("done %d, failed %d", s.FilesDone, s.FilesFailed)
	}
	for p, want := range map[string]bool{
		"a/ok.txt": false, "c/ok.txt": false, "c": false,
		"a": true, "a/b": true, ".": true, // something in them isn't copied
		"mine": true, "mine/y.txt": true, // their own
	} {
		if got := yellow(filepath.Join(dst, p)); got != want {
			t.Errorf("%s: yellow %v, want %v", p, got, want)
		}
	}
	// With --rescue the file is installed with zeros: it stays yellow, and so
	// do its folders. A later run that reads it whole takes the tags off.
	o := opts(filepath.Join(base, "e2.txt"))
	o.Rescue = true
	runWith(t, []string{src + "/", dst}, o, func(show string, off int64, n int) error {
		if strings.HasSuffix(show, "bad.bin") {
			return badDrive(bad)(show, off, n)
		}
		return nil
	})
	if !yellow(filepath.Join(dst, "a/b/bad.bin")) || !yellow(filepath.Join(dst, "a/b")) {
		t.Error("a rescued file and its folder should stay yellow")
	}
	runWith(t, []string{src + "/", dst}, opts(filepath.Join(base, "e3.txt")), nil)
	for _, p := range []string{"a/b/bad.bin", "a/b", "a", "."} {
		if yellow(filepath.Join(dst, p)) {
			t.Errorf("%s still yellow once whole", p)
		}
	}
}

// --verify: every file is read back and checked; one whose part changed
// after it was written isn't installed, and the error file says why. No hash
// shows up in an attribute, the error file or the display (6.5).
func TestVerify(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a.bin", 1 << 20, 0}, {"b.bin", 10, 0}, {"c.bin", 300000, 0}})
	o := opts(filepath.Join(base, "e.txt"))
	o.Verify = true
	o.Chunk = 64 << 10
	_, s := run(t, []string{src + "/", dst}, o)
	if s.Verified != 3 || s.Errors != 0 {
		t.Fatalf("verified %d, errors %d (%s)", s.Verified, s.Errors, s.LastError)
	}
	sameTree(t, src, dst)

	dst2 := filepath.Join(base, "d2")
	errPath := filepath.Join(base, "e2.txt")
	o = opts(errPath)
	o.Verify = true
	p, e := newEngine(t, []string{src + "/", dst2}, o)
	e.beforeVerify = func(show string, part *os.File) {
		if strings.HasSuffix(show, "c.bin") {
			b := make([]byte, 1)
			part.ReadAt(b, 1234)
			b[0] ^= 1
			part.WriteAt(b, 1234)
		}
	}
	runEngine(t, p, e, o)
	s = e.Snapshot()
	if s.FilesDone != 2 || s.FilesFailed != 1 {
		t.Fatalf("done %d, failed %d", s.FilesDone, s.FilesFailed)
	}
	if _, err := os.Stat(filepath.Join(dst2, "c.bin")); err == nil {
		t.Fatal("a part that changed after it was written was installed")
	}
	log, _ := os.ReadFile(errPath)
	if !strings.Contains(string(log), "--verify") || !strings.Contains(string(log), "c.bin") {
		t.Fatalf("the error file doesn't say why:\n%s", log)
	}
	if hexRun(string(log)) {
		t.Errorf("the error file holds something like a hash:\n%s", log)
	}
	for _, p := range []string{"a.bin", "b.bin"} {
		names, _ := xattr.List(filepath.Join(dst2, p))
		for _, n := range names {
			v, _ := xattr.Get(filepath.Join(dst2, p), n)
			if hexRun(string(v)) || len(v) == 32 {
				t.Errorf("%s: attribute %s looks like a hash", p, n)
			}
		}
	}
}

// hexRun: s holds 32 or more hex digits in a row.
func hexRun(s string) bool {
	n := 0
	for _, c := range s {
		if strings.ContainsRune("0123456789abcdefABCDEF", c) {
			if n++; n >= 32 {
				return true
			}
		} else {
			n = 0
		}
	}
	return false
}




func newEngine(t *testing.T, args []string, o Options) (*plan.Plan, *Engine) {
	t.Helper()
	p, err := plan.Resolve(args)
	if err != nil {
		t.Fatal(err)
	}
	return p, New(p, o)
}

func runEngine(t *testing.T, p *plan.Plan, e *Engine, o Options) {
	t.Helper()
	if err := e.Run(context.Background()); err != nil {
		t.Fatal(err)
	}
	o.Errors.Close()
}
