package scan

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io/fs"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"qclone/internal/extent"
	"qclone/internal/sim"
	"qclone/internal/tag"
	"qclone/internal/tuner"
	"qclone/internal/xattr"
)

// gen is splitmix64 bytes from seed s, as the chunker's vectors use.
func gen(seed uint64, n int) []byte {
	out := make([]byte, n+8)
	x := seed
	for i := 0; i < n; i += 8 {
		x += 0x9E3779B97F4A7C15
		z := x
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9
		z = (z ^ (z >> 27)) * 0x94D049BB133111EB
		binary.LittleEndian.PutUint64(out[i:], z^(z>>31))
	}
	return out[:n]
}

func write(t *testing.T, p string, b []byte) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(p), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(p, b, 0o644); err != nil {
		t.Fatal(err)
	}
}

// clone makes dst a clone of src (APFS: cp -c; Linux: a reflink); ok is
// false where the file system can't.
func clone(t *testing.T, src, dst string) bool {
	t.Helper()
	var cmd *exec.Cmd
	switch runtime.GOOS {
	case "darwin":
		cmd = exec.Command("/bin/cp", "-c", src, dst)
	case "linux":
		cmd = exec.Command("cp", "--reflink=always", src, dst)
	default:
		return false
	}
	if err := cmd.Run(); err != nil {
		os.Remove(dst)
		return false
	}
	return true
}

var recordNames = []string{"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"}

func writeRecord(t *testing.T, p string) {
	t.Helper()
	for _, n := range recordNames {
		if err := xattr.Set(p, recordPrefix+n, []byte("record "+n)); err != nil {
			t.Fatalf("setting a record on %s: %v", filepath.Base(p), err)
		}
	}
}

// fixture is 10.2's tree, in base/tree, with what the tests check against.
type fixture struct {
	base, root, outside, watched string
	fifo                         string
	cloned                       bool // the full and the edited clone were made
	unreadable                   string
	names                        []string // file names that must never reach stderr
}

// makeFixture builds the fixture in a new temporary folder. With lock, every
// file and folder is then made immutable (macOS: uchg; Linux: a-w), so any
// write the scanner tried would also fail loudly; the test clears it.
func makeFixture(t *testing.T, lock bool) *fixture { return makeFixtureWith(t, lock, nil) }

// makeFixtureWith is makeFixture with extra files added before it's locked.
func makeFixtureWith(t *testing.T, lock bool, extra func(root string)) *fixture {
	t.Helper()
	base := t.TempDir()
	fx := &fixture{base: base, root: filepath.Join(base, "tree"), outside: filepath.Join(base, "outside"), watched: filepath.Join(base, "watched")}
	r := fx.root
	j := func(s ...string) string { return filepath.Join(append([]string{r}, s...)...) }
	one := gen(1, 200_000)
	// Nested folders three deep; identical files: two, three and five copies.
	for i, p := range []string{"a/two1.bin", "b/c/two2.bin"} {
		_ = i
		write(t, j(p), one)
	}
	three := gen(2, 70_000)
	for _, p := range []string{"a/b/c/three1.dat", "a/three2.dat", "three3.dat"} {
		write(t, j(p), three)
	}
	five := gen(3, 1_000)
	for i := 0; i < 5; i++ {
		write(t, j(fmt.Sprintf("five/f%d.txt", i)), five)
	}
	// Files differing in one byte.
	d1 := gen(4, 50_000)
	d2 := append([]byte(nil), d1...)
	d2[25_000] ^= 1
	write(t, j("diff/one.bin"), d1)
	write(t, j("diff/two.bin"), d2)
	// A 3 MiB file with a 1 MiB stretch repeated inside it and in another
	// file: chunk-level duplication whole files miss.
	stretch := gen(5, 1<<20)
	big := append(append(append([]byte(nil), stretch...), gen(6, 1<<20)...), stretch...)
	write(t, j("chunky/big.bin"), big)
	write(t, j("chunky/other.bin"), append(gen(7, 300_000), stretch...))
	// Empty files, and one under 16 KiB.
	write(t, j("empty1"), nil)
	write(t, j("a/empty2"), nil)
	write(t, j("small.cfg"), gen(8, 9_000))
	// A hard link pair, and a hard-linked file that also has a separate
	// identical copy (copies 3, inodes 2).
	write(t, j("links/a.bin"), gen(9, 40_000))
	os.Link(j("links/a.bin"), j("links/b.bin"))
	hl := gen(10, 30_000)
	write(t, j("links/c.bin"), hl)
	os.Link(j("links/c.bin"), j("links/d.bin"))
	write(t, j("links/e.bin"), hl)
	// Symlinks: to a file and a folder outside, whose targets are in a
	// sibling folder the recorder watches; a loop; a dangling one.
	write(t, filepath.Join(fx.watched, "target.bin"), gen(11, 5_000))
	os.MkdirAll(filepath.Join(fx.watched, "dir"), 0o755)
	write(t, filepath.Join(fx.watched, "dir", "inner.bin"), gen(12, 5_000))
	os.Symlink(filepath.Join(fx.watched, "target.bin"), j("sym/tofile"))
	os.MkdirAll(j("sym"), 0o755)
	os.Symlink(filepath.Join(fx.watched, "target.bin"), j("sym/tofile"))
	os.Symlink(filepath.Join(fx.watched, "dir"), j("sym/todir"))
	os.Symlink("loop2", j("sym/loop1"))
	os.Symlink("loop1", j("sym/loop2"))
	os.Symlink("nothing-here", j("sym/dangling"))
	// Clones: a full clone pair; an edited clone of a 1 MiB file whose first
	// 4 KiB were then rewritten; a plain copy of the same 1 MiB file.
	mb := gen(13, 1<<20)
	write(t, j("clones/orig.bin"), mb)
	write(t, j("clones/full-src.bin"), gen(14, 300_000))
	fx.cloned = clone(t, j("clones/full-src.bin"), j("clones/full-clone.bin")) && clone(t, j("clones/orig.bin"), j("clones/edited.bin"))
	if fx.cloned {
		f, err := os.OpenFile(j("clones/edited.bin"), os.O_WRONLY, 0)
		if err != nil {
			t.Fatal(err)
		}
		f.WriteAt(gen(15, 4096), 0)
		f.Close()
	}
	write(t, j("clones/plain-copy.bin"), mb)
	// A FIFO: never opened.
	fx.fifo = j("pipe")
	if err := syscall.Mkfifo(fx.fifo, 0o644); err != nil {
		t.Fatal(err)
	}
	// Records as v6.2 wrote them: two files of different content with the
	// same record, a folder, and on macOS a symlink's own.
	write(t, j("rec/r1.bin"), gen(16, 20_000))
	write(t, j("rec/r2.bin"), gen(17, 20_000))
	writeRecord(t, j("rec/r1.bin"))
	writeRecord(t, j("rec/r2.bin"))
	writeRecord(t, j("rec"))
	if runtime.GOOS == "darwin" {
		os.Symlink("r1.bin", j("rec/link"))
		writeRecord(t, j("rec/link"))
	}
	// A Finder tag of another color (macOS), and an unrelated user. attribute.
	write(t, j("tags/red.bin"), gen(18, 1_000))
	if tag.Enabled {
		xattr.Set(j("tags/red.bin"), tag.Attr, tag.Encode([]string{"Red\n6"}))
	}
	xattr.Set(j("tags/red.bin"), "user.qrux.test.other", []byte("left alone"))
	// A sparse file with a hole.
	sp, _ := os.Create(j("sparse.img"))
	sp.WriteAt([]byte("start"), 0)
	sp.WriteAt([]byte("end"), 8<<20)
	sp.Close()
	// A read-only folder, and an unreadable file (one error, no attempt to
	// change its mode).
	write(t, j("ro/inside.bin"), gen(19, 2_000))
	os.Chmod(j("ro"), 0o555)
	t.Cleanup(func() { os.Chmod(j("ro"), 0o755) })
	fx.unreadable = j("secret.bin")
	write(t, fx.unreadable, gen(20, 3_000))
	os.Chmod(fx.unreadable, 0)
	// Names: a space, a newline, a tab, an escape, < and &, NFC and NFD,
	// .CR2, .tar.gz, a dotfile, a 20-character "extension".
	odd := []string{"with space.txt", "new\nline.txt", "tab\there.txt", "esc\x1b[31m.txt", "lt<amp&.txt", "café.txt", "café.txt", "IMG_4400.CR2", "archive.tar.gz", ".bashrc", "name.abcdefghijklmnopqrst"}
	for i, n := range odd {
		write(t, j("names", n), gen(uint64(30+i), 100+i))
		fx.names = append(fx.names, n)
	}
	if runtime.GOOS == "linux" {
		write(t, j("names", "bad\xfe\xff.bin"), gen(50, 77))
	}
	write(t, filepath.Join(fx.outside, "keep"), []byte("x"))
	if extra != nil {
		extra(r)
	}
	if lock {
		lockTree(t, r)
	}
	return fx
}

// lockTree makes everything under root immutable, and undoes it at cleanup.
func lockTree(t *testing.T, root string) {
	t.Helper()
	switch runtime.GOOS {
	case "darwin":
		if out, err := exec.Command("chflags", "-R", "uchg", root).CombinedOutput(); err != nil {
			t.Fatalf("chflags: %v %s", err, out)
		}
		t.Cleanup(func() { exec.Command("chflags", "-R", "nouchg", root).Run() })
	default:
		exec.Command("chmod", "-R", "a-w", root).Run()
		t.Cleanup(func() { exec.Command("chmod", "-R", "u+w", root).Run() })
	}
	t.Cleanup(func() { os.Chmod(filepath.Join(root, "secret.bin"), 0o644) })
}

// snapshot records, for every entry under root, without following links,
// everything 10.3 lists but access times: type, mode, owner, group, size,
// inode, links, modification, change and birth times, flags, a link's
// target, each folder's names, every attribute's name and value, the ACL,
// each file's extents and SHA-256.
func snapshot(t *testing.T, root string) string {
	t.Helper()
	var lines []string
	filepath.Walk(root, func(p string, fi os.FileInfo, err error) error {
		if err != nil {
			lines = append(lines, fmt.Sprintf("%q error %v", p, err))
			return nil
		}
		st := fi.Sys().(*syscall.Stat_t)
		l := fmt.Sprintf("%q %v uid=%d gid=%d size=%d ino=%d nlink=%d mtime=%d %s", p, fi.Mode(), st.Uid, st.Gid, fi.Size(), st.Ino, st.Nlink, fi.ModTime().UnixNano(), statExtra(st))
		if fi.Mode()&fs.ModeSymlink != 0 {
			target, _ := os.Readlink(p)
			l += " -> " + target
		}
		if fi.IsDir() {
			ents, _ := os.ReadDir(p)
			var ns []string
			for _, e := range ents {
				ns = append(ns, e.Name())
			}
			sort.Strings(ns)
			l += fmt.Sprintf(" names=%q", ns)
		}
		names, _ := xattr.List(p)
		sort.Strings(names)
		for _, n := range names {
			v, _ := xattr.Get(p, n)
			l += fmt.Sprintf(" xattr %s=%x", n, v)
		}
		if fi.Mode().IsRegular() && fi.Mode().Perm()&0o400 != 0 {
			if f, err := os.Open(p); err == nil {
				es, _ := extent.Of(f, fi.Size())
				h := sha256.New()
				buf := make([]byte, 1<<20)
				for off := int64(0); ; {
					n, err := f.ReadAt(buf, off)
					h.Write(buf[:n])
					off += int64(n)
					if err != nil {
						break
					}
				}
				f.Close()
				l += fmt.Sprintf(" extents=%v sha=%x", es, h.Sum(nil))
			}
		}
		lines = append(lines, l)
		return nil
	})
	if runtime.GOOS == "darwin" {
		// The ACLs, as text: one listing of the whole tree.
		if out, err := exec.Command("/bin/ls", "-lRea", root).Output(); err == nil {
			lines = append(lines, "acl listing:", string(out))
		}
	}
	return strings.Join(lines, "\n")
}

// listing is a folder's names, for checking the scan made nothing beside
// the fixture.
func listing(t *testing.T, dir string) string {
	t.Helper()
	ents, err := os.ReadDir(dir)
	if err != nil {
		t.Fatal(err)
	}
	var ns []string
	for _, e := range ents {
		ns = append(ns, e.Name())
	}
	return strings.Join(ns, "\n")
}

// recorder is the FS seam with every call recorded (10.5), and the mount
// flags and file system types of chosen folders faked (10.6).
type recorder struct {
	OS
	t       *testing.T
	mu      sync.Mutex
	calls   []string
	opened  []string
	forbid  []string // paths no call may open (the FIFO, targets outside, the watched folder)
	inside  string   // the fixture: no write flag may be used inside it
	volumes map[string]Volume
	vol     *Volume // every other path's volume (nil: the real one, but noatime)
	devs    map[string]uint64
	maps    int // extent lookups (counted by the scan's own lookups; see clone_test)
}

func newRecorder(t *testing.T, inside string, forbid ...string) *recorder {
	return &recorder{t: t, inside: inside, forbid: forbid, volumes: map[string]Volume{}, devs: map[string]uint64{}}
}

func (r *recorder) note(op, path string) {
	r.mu.Lock()
	r.calls = append(r.calls, op+" "+path)
	r.mu.Unlock()
}

func (r *recorder) check(op, path string, flags int) {
	for _, f := range r.forbid {
		if path == f || strings.HasPrefix(path, f+"/") {
			r.t.Errorf("%s opened %q, which nothing may open", op, path)
		}
	}
	if flags&(os.O_WRONLY|os.O_RDWR|os.O_CREATE|os.O_TRUNC|os.O_APPEND) != 0 && strings.HasPrefix(path, r.inside) {
		r.t.Errorf("%s with a write flag (%#x) inside the fixture: %q", op, flags, path)
	}
	if noatimeFlag != 0 && flags&noatimeFlag != 0 {
		r.t.Errorf("%s with O_NOATIME: %q", op, path)
	}
}

func (r *recorder) Lstat(p string) (fs.FileInfo, error) {
	r.note("lstat", p)
	fi, err := r.OS.Lstat(p)
	if err == nil {
		r.mu.Lock()
		dev, ok := r.devs[p]
		r.mu.Unlock()
		if ok {
			return devInfo{fi, dev}, nil
		}
	}
	return fi, err
}

func (r *recorder) Stat(p string) (fs.FileInfo, error) {
	r.note("stat", p)
	return r.OS.Stat(p)
}

func (r *recorder) OpenDir(p string) (*os.File, error) {
	r.check("opendir", strings.TrimSuffix(p, "/."), dirFlags)
	r.note("opendir", p)
	return r.OS.OpenDir(p)
}

func (r *recorder) OpenFile(p string, flags int) (*os.File, error) {
	r.check("open", p, flags)
	r.note("open", p)
	r.mu.Lock()
	r.opened = append(r.opened, p)
	r.mu.Unlock()
	return r.OS.OpenFile(p, flags)
}

func (r *recorder) ListXattr(p string) ([]string, error) {
	r.note("listxattr", p)
	return r.OS.ListXattr(p)
}

func (r *recorder) Statfs(p string) (Volume, error) {
	r.note("statfs", p)
	r.mu.Lock()
	defer r.mu.Unlock()
	for k, v := range r.volumes {
		if p == k || strings.HasPrefix(p, k+"/") {
			return v, nil
		}
	}
	v, err := r.OS.Statfs(p)
	if err != nil {
		return v, err
	}
	if r.vol != nil {
		return *r.vol, nil
	}
	v.NoAtime = true // the test machine's temporary folder isn't noatime
	return v, nil
}

func (r *recorder) opens(p string) int {
	r.mu.Lock()
	defer r.mu.Unlock()
	n := 0
	for _, o := range r.opened {
		if o == p {
			n++
		}
	}
	return n
}

// devInfo is a FileInfo whose device is faked: a folder that looks like
// another file system's mount point.
type devInfo struct {
	fs.FileInfo
	dev uint64
}

func (d devInfo) Sys() interface{} {
	st := *d.FileInfo.Sys().(*syscall.Stat_t)
	setDev(&st, d.dev)
	return &st
}

// opts is a scan of roots through rec, with its outputs in out.
func opts(rec FS, out string, roots ...string) Options {
	cfg := tuner.DefaultConfig()
	cfg.MaxReaders = 8
	return Options{
		Roots: roots, Mode: Full, Errors: filepath.Join(out, "errors.txt"), Args: []string{"--scan"},
		Started: time.Now(), Version: "qclone test", Readers: 4, SlowLane: 4, Queue: 16, Tuner: cfg,
		Buffer: 4 << 30, FS: rec,
	}
}

// run prepares and runs a scan, with the terminal a buffer.
func run(t *testing.T, o Options) (*Scan, Result, string, error) {
	t.Helper()
	var term bytes.Buffer
	o.Term = &syncBuf{b: &term}
	s, err := Prepare(o)
	if err != nil {
		return nil, Result{}, "", err
	}
	if hookScan != nil {
		*hookScan = s
	}
	res := s.Run(context.Background())
	return s, res, term.String(), nil
}

// syncBuf is a bytes.Buffer the display and the summary can share.
type syncBuf struct {
	mu sync.Mutex
	b  *bytes.Buffer
}

func (s *syncBuf) Write(p []byte) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.b.Write(p)
}

// logLines reads a dup log's records.
func logLines(t *testing.T, path string) []map[string]interface{} {
	t.Helper()
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var out []map[string]interface{}
	for _, l := range strings.Split(strings.TrimSuffix(string(b), "\n"), "\n") {
		if l == "" {
			continue
		}
		var m map[string]interface{}
		if err := json.Unmarshal([]byte(l), &m); err != nil {
			t.Fatalf("a line that isn't JSON: %v\n%s", err, l)
		}
		out = append(out, m)
	}
	return out
}

func header(t *testing.T, path string) map[string]interface{} {
	t.Helper()
	ls := logLines(t, path)
	if len(ls) == 0 {
		t.Fatal("an empty dup log")
	}
	return ls[0]
}

// fastSpinning is a simulated spinning disk, small and fast, for tests.
func fastSpinning() sim.HDDProfile {
	p := sim.Spinning()
	p.Size, p.Scale = 8<<30, 0.01
	return p
}
