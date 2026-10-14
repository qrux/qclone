package copier

import (
	"bytes"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"qclone/internal/revfs"
	"qclone/internal/sign"
	"qclone/internal/tag"
	"qclone/internal/xattr"
)

// checkRecord: path carries a record that describes it as it is, whose
// hashes are of its data with the record's salt, signed by s when s is set.
func checkRecord(t *testing.T, path string, s sign.Signer) *revfs.Record {
	t.Helper()
	r, err := revfs.Read(path)
	if err != nil || r == nil {
		t.Fatalf("%s: no record (%v)", filepath.Base(path), err)
	}
	fi, _ := os.Stat(path)
	if !r.Fresh(fi.Size(), fi.ModTime(), time.Nanosecond) {
		t.Errorf("%s: record is for size %d at %v, file is %d at %v", filepath.Base(path), r.Size, r.MTime, fi.Size(), fi.ModTime())
	}
	data, _ := os.ReadFile(path)
	h := revfs.NewHasher(r.Salt)
	h.Write(data)
	if want := h.Record(r.MTime); !want.SameHash(r) {
		t.Errorf("%s: hashes don't match the data", filepath.Base(path))
	}
	if s != nil {
		if !bytes.Equal(r.KeyID, s.KeyID()) || !sign.Verify(s.Public(), r.Message(), r.Sig) {
			t.Errorf("%s: not signed by the run's key", filepath.Base(path))
		}
	} else if r.Signed() {
		t.Errorf("%s: signed with no key", filepath.Base(path))
	}
	return r
}

func TestRecordsOnBothSides(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"big.bin", 3<<20 + 7, 0}, {"small.txt", 100, 0}, {"empty", 0, 0}, {"sub/x.dat", 70000, 0}})
	signer, _ := sign.Software()
	o := opts(filepath.Join(base, "e.txt"))
	o.Signer = signer
	o.Chunk = 64 << 10 // many chunks, finishing out of order
	_, s := run(t, []string{src + "/", dst}, o)
	if s.Errors != 0 || s.FilesDone != 4 {
		t.Fatalf("done %d, errors %d (%s)", s.FilesDone, s.Errors, s.LastError)
	}
	for _, p := range []string{"big.bin", "small.txt", "empty", "sub/x.dat"} {
		d := checkRecord(t, filepath.Join(dst, p), signer)
		sr := checkRecord(t, filepath.Join(src, p), signer)
		if !d.Equal(sr) {
			t.Errorf("%s: source and destination records differ", p)
		}
	}
	if s.Signed != 4 || s.SrcRecords != 4 {
		t.Errorf("signed %d, source records %d; want 4 and 4", s.Signed, s.SrcRecords)
	}
	sameTree(t, src, dst) // the source's modification times weren't touched

	// A rerun finds everything unchanged and writes nothing.
	before, _ := xattr.Get(filepath.Join(src, "big.bin"), revfs.Prefix+"salt")
	_, s = run(t, []string{src + "/", dst}, o)
	if s.FilesSkipped != 4 || s.FilesDone != 0 || s.Signed != 0 {
		t.Fatalf("rerun: skipped %d, copied %d, signed %d", s.FilesSkipped, s.FilesDone, s.Signed)
	}
	if after, _ := xattr.Get(filepath.Join(src, "big.bin"), revfs.Prefix+"salt"); !bytes.Equal(before, after) {
		t.Error("rerun changed the source's record")
	}

	// Copying again (the destination gone) reuses the source's salt, and its
	// signature, since the hashes are the same: no enclave work.
	os.RemoveAll(dst)
	_, s = run(t, []string{src + "/", dst}, o)
	if s.SigReused != 4 || s.Signed != 0 || s.SrcHad != 4 || s.Mismatches != 0 {
		t.Fatalf("recopy: reused %d, signed %d, source had %d, mismatches %d", s.SigReused, s.Signed, s.SrcHad, s.Mismatches)
	}
	checkRecord(t, filepath.Join(dst, "big.bin"), signer)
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

// rehash gives path a record of its current data, keeping salt: what qfrag
// would do after the data changed.
func rehash(t *testing.T, path string, salt [32]byte) {
	data, _ := os.ReadFile(path)
	fi, _ := os.Stat(path)
	h := revfs.NewHasher(salt)
	h.Write(data)
	if err := revfs.Write(path, h.Record(fi.ModTime())); err != nil {
		t.Fatal(err)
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

// Size and time match, but both sides carry records with the same salt and
// different hashes: the file is copied (5.12).
func TestSkipRuleUsesHashes(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a.bin", 5000, 0}, {"b.bin", 5000, 0}})
	o := opts(filepath.Join(base, "e.txt"))
	run(t, []string{src + "/", dst}, o)
	a := filepath.Join(src, "a.bin")
	r, _ := revfs.Read(a)
	overwrite(t, a)
	rehash(t, a, r.Salt)
	_, s := run(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")))
	if s.HashDiffers != 1 || s.FilesDone != 1 || s.FilesSkipped != 1 {
		t.Fatalf("hash differs %d, copied %d, skipped %d; want 1, 1, 1", s.HashDiffers, s.FilesDone, s.FilesSkipped)
	}
	if sum(t, a) != sum(t, filepath.Join(dst, "a.bin")) {
		t.Fatal("a.bin not recopied")
	}
}

// A source whose data changed under its record's size and time is copied as
// read, listed in the mismatch file, and its record is left alone (5.14).
func TestSourceMismatch(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a.bin", 300000, 0}, {"ok.bin", 1000, 0}})
	run(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")))
	a := filepath.Join(src, "a.bin")
	was, _ := revfs.Read(a)
	overwrite(t, a) // bit rot: the record still names this size and time
	os.RemoveAll(dst)
	o := opts(filepath.Join(base, "e.txt"))
	mm := filepath.Join(base, "mismatch.txt")
	o.Mismatches = NewMismatchLog(mm, []string{"test"}, time.Now())
	_, s := run(t, []string{src + "/", dst}, o)
	o.Mismatches.Close()
	if s.Mismatches != 1 || s.FilesDone != 2 || s.Errors != 0 {
		t.Fatalf("mismatches %d, done %d, errors %d", s.Mismatches, s.FilesDone, s.Errors)
	}
	b, err := os.ReadFile(mm)
	if err != nil || !strings.Contains(string(b), "a.bin") || strings.Contains(string(b), "ok.bin") {
		t.Fatalf("mismatch file: %v\n%s", err, b)
	}
	if now, _ := revfs.Read(a); now == nil || !now.Equal(was) {
		t.Error("the source's record was changed")
	}
	if sum(t, a) != sum(t, filepath.Join(dst, "a.bin")) {
		t.Error("not copied as read")
	}
	checkRecord(t, filepath.Join(dst, "a.bin"), nil)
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

func TestVerify(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a.bin", 1 << 20, 0}, {"b.bin", 10, 0}})
	o := opts(filepath.Join(base, "e.txt"))
	o.Verify = true
	_, s := run(t, []string{src + "/", dst}, o)
	if s.Verified != 2 || s.Errors != 0 {
		t.Fatalf("verified %d, errors %d (%s)", s.Verified, s.Errors, s.LastError)
	}
	checkRecord(t, filepath.Join(dst, "a.bin"), nil)
}

// A source with a problem gets no records: --rescue, or a read error.
func TestNoWritesToASourceWithAProblem(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"a.bin", 1000, 0}, {"b.bin", 1000, 0}})
	o := opts(filepath.Join(base, "e.txt"))
	o.Rescue = true
	_, s := run(t, []string{src + "/", dst}, o)
	if s.SrcRecords != 0 || s.SrcHeld != 2 || s.SrcProblem == "" {
		t.Fatalf("source records %d, held %d, problem %q", s.SrcRecords, s.SrcHeld, s.SrcProblem)
	}
	if r, _ := revfs.Read(filepath.Join(src, "a.bin")); r != nil {
		t.Fatal("a record was written to a source with a problem")
	}
	checkRecord(t, filepath.Join(dst, "a.bin"), nil)
}

// A read-only source file refuses its record: a skip, not an error.
func TestReadOnlySourceIsASkip(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root writes anywhere")
	}
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	makeTree(t, src, []spec{{"ro.bin", 1000, 0o444}})
	_, s := run(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")))
	if s.Errors != 0 || s.FilesDone != 1 {
		t.Fatalf("errors %d (%s), done %d", s.Errors, s.LastError, s.FilesDone)
	}
	if s.SrcRefused+s.SrcRecords != 1 {
		t.Fatalf("refused %d, written %d", s.SrcRefused, s.SrcRecords)
	}
}
