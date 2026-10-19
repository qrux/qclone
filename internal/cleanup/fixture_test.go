//go:build darwin || linux

package cleanup_test

import (
	"bytes"
	"crypto/sha256"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"

	"qclone/internal/cleanup"
	"qclone/internal/tag"
	"qclone/internal/xattr"
)

// recordNames are the eight attributes of a v6.2 hash record.
var recordNames = []string{"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"}

// otherNames is the report's bucket for a prefixed name that isn't one of
// the eight.
const otherNames = "other names"

// writeRecord gives path the named record attributes (all eight if none are
// named), as v6.2 wrote them; the values only look like a record, since
// nothing reads them. It doesn't follow a symlink.
func writeRecord(t *testing.T, path string, names ...string) {
	t.Helper()
	if len(names) == 0 {
		names = recordNames
	}
	for _, n := range names {
		setAttr(t, path, cleanup.Prefix+n, "v62-"+n)
	}
}

func setAttr(t *testing.T, path, name, value string) {
	t.Helper()
	if err := xattr.Set(path, name, []byte(value)); err != nil {
		if errors.Is(err, xattr.ErrNotSupported) {
			t.Skip("the temporary folder's file system has no extended attributes")
		}
		t.Fatalf("setting %s on %s: %v", name, filepath.Base(path), err)
	}
}

func writeFile(t *testing.T, path string, data []byte) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, data, 0o644); err != nil {
		t.Fatal(err)
	}
}

// fixture is section 7's part of the spec's fixture (10.17), built in the
// test's own temporary folder:
//
//	base/fx/                           the ROOT, with a record (the ROOT itself is included)
//	  alpha.txt, bravo.bin             full records
//	  empty-file                       nothing
//	  folder-rec/                      a folder with a record
//	    charlie.txt                    full record
//	    deeper-folder/delta.txt        nothing
//	    hardlink-two                   a hard link to hardlink-one
//	  hardlink-one                     full record (shared with hardlink-two)
//	  link-rec -> alpha.txt            (macOS) a record on the link itself
//	  locked.txt                       (macOS, when asked) full record and uchg
//	  outside-link -> ../outside/target-outside.txt (the target has a record)
//	  partial.txt                      v and sha256, one other prefixed name,
//	                                   and three names that only look like ours
//	  tagged.txt                       (macOS) a red Finder tag; an unrelated user. attribute
//	base/outside/target-outside.txt    full record, outside the ROOT
type fixture struct {
	base, root, outside, target string
	locked                      string // "" when there's none
}

// names the report must never show (7.8: no path or name but the roots').
var fixtureNames = []string{"alpha.txt", "bravo.bin", "empty-file", "folder-rec", "charlie.txt", "deeper-folder",
	"delta.txt", "hardlink-one", "hardlink-two", "link-rec", "locked.txt", "outside-link", "partial.txt",
	"tagged.txt", "target-outside"}

func buildFixture(t *testing.T, withLocked bool) *fixture {
	t.Helper()
	base := t.TempDir()
	f := &fixture{base: base, root: filepath.Join(base, "fx"), outside: filepath.Join(base, "outside")}
	f.target = filepath.Join(f.outside, "target-outside.txt")
	r := f.root
	writeFile(t, f.target, []byte("outside\n"))
	writeRecord(t, f.target)

	writeFile(t, filepath.Join(r, "alpha.txt"), []byte("alpha\n"))
	writeFile(t, filepath.Join(r, "bravo.bin"), bytes.Repeat([]byte("bravo-0123456789"), 4096))
	writeFile(t, filepath.Join(r, "empty-file"), nil)
	writeFile(t, filepath.Join(r, "folder-rec", "charlie.txt"), []byte("charlie\n"))
	writeFile(t, filepath.Join(r, "folder-rec", "deeper-folder", "delta.txt"), []byte("delta\n"))
	writeFile(t, filepath.Join(r, "hardlink-one"), []byte("hard link\n"))
	writeFile(t, filepath.Join(r, "partial.txt"), []byte("partial\n"))
	writeFile(t, filepath.Join(r, "tagged.txt"), []byte("tagged\n"))
	for _, p := range []string{"", "alpha.txt", "bravo.bin", "folder-rec", "folder-rec/charlie.txt", "hardlink-one"} {
		writeRecord(t, filepath.Join(r, p))
	}
	if err := os.Link(filepath.Join(r, "hardlink-one"), filepath.Join(r, "folder-rec", "hardlink-two")); err != nil {
		t.Fatal(err)
	}
	if err := os.Symlink("alpha.txt", filepath.Join(r, "link-rec")); err != nil {
		t.Fatal(err)
	}
	if linkRecords {
		writeRecord(t, filepath.Join(r, "link-rec")) // the link's own: xattr.Set doesn't follow
	}
	if err := os.Symlink(filepath.Join("..", "outside", "target-outside.txt"), filepath.Join(r, "outside-link")); err != nil {
		t.Fatal(err)
	}
	p := filepath.Join(r, "partial.txt")
	writeRecord(t, p, "v", "sha256")
	setAttr(t, p, cleanup.Prefix+"extra-name", "x") // ours, but not one of the eight
	setAttr(t, p, "user.qrux.revfsx", "not ours")   // no dot after revfs
	setAttr(t, p, "user.qrux.revfs", "not ours")    // the prefix needs its final dot
	setAttr(t, p, "user.QRUX.revfs.v", "not ours")  // the match is case-sensitive
	setAttr(t, filepath.Join(r, "tagged.txt"), "user.other.note", "keep me")
	if finderTags {
		setAttr(t, filepath.Join(r, "tagged.txt"), tag.Attr, string(tag.Encode([]string{"Red\n6"})))
	}
	if withLocked && immutableOK {
		f.locked = filepath.Join(r, "locked.txt")
		writeFile(t, f.locked, []byte("locked\n"))
		writeRecord(t, f.locked)
		lock(t, f.locked)
	}
	return f
}

// entry is what the snapshot (10.3) keeps of one entry, by lstat without
// following links. Access time is recorded but never compared.
type entry struct {
	typ                        string
	mode                       uint32
	uid, gid                   uint32
	size                       int64
	ino, nlink                 uint64
	mtime, ctime, atime, birth int64
	flags                      uint32
	target                     string            // a symlink's
	names                      []string          // a folder's, sorted
	xattrs                     map[string]string // every attribute, name to value
	sum                        string            // a regular file's SHA-256
}

// line is the entry's fields for comparing; ctime is left out when
// ignoreCtime (removing an attribute changes it, 7.3).
func (e entry) line(ignoreCtime bool) string {
	ct := strconv.FormatInt(e.ctime, 10)
	if ignoreCtime {
		ct = "-"
	}
	var xs []string
	for n, v := range e.xattrs {
		xs = append(xs, fmt.Sprintf("%s=%x", n, v))
	}
	sort.Strings(xs)
	return fmt.Sprintf("%s mode=%o uid=%d gid=%d size=%d ino=%d nlink=%d mtime=%d ctime=%s birth=%d flags=%#x target=%q names=%q xattrs=%v sum=%s",
		e.typ, e.mode, e.uid, e.gid, e.size, e.ino, e.nlink, e.mtime, ct, e.birth, e.flags, e.target, e.names, xs, e.sum)
}

type snapshot map[string]entry // by path relative to the snapshot's top

// takeSnapshot records every entry under top (top included), without
// following any link.
func takeSnapshot(t *testing.T, top string) snapshot {
	t.Helper()
	s := snapshot{}
	err := filepath.WalkDir(top, func(p string, _ fs.DirEntry, err error) error {
		if err != nil {
			return err
		}
		fi, err := os.Lstat(p)
		if err != nil {
			return err
		}
		st := fi.Sys().(*syscall.Stat_t)
		var e entry
		e.mtime, e.ctime, e.atime, e.birth, e.flags = statFields(st)
		e.mode, e.uid, e.gid, e.size, e.ino, e.nlink = uint32(st.Mode), st.Uid, st.Gid, st.Size, uint64(st.Ino), uint64(st.Nlink)
		switch m := fi.Mode(); {
		case m.IsDir():
			e.typ = "dir"
			d, err := os.Open(p)
			if err != nil {
				return err
			}
			e.names, err = d.Readdirnames(-1)
			d.Close()
			if err != nil {
				return err
			}
			sort.Strings(e.names)
		case m.IsRegular():
			e.typ = "file"
			fh, err := os.Open(p)
			if err != nil {
				return err
			}
			h := sha256.New()
			_, err = io.Copy(h, fh)
			fh.Close()
			if err != nil {
				return err
			}
			e.sum = fmt.Sprintf("%x", h.Sum(nil))
		case m&fs.ModeSymlink != 0:
			e.typ = "link"
			if e.target, err = os.Readlink(p); err != nil {
				return err
			}
		default:
			e.typ = "other"
		}
		e.xattrs = map[string]string{}
		names, err := xattr.List(p)
		if err != nil && !errors.Is(err, xattr.ErrNotSupported) {
			return err
		}
		for _, n := range names {
			v, err := xattr.Get(p, n)
			if err != nil {
				return fmt.Errorf("%s: %s: %v", p, n, err)
			}
			e.xattrs[n] = string(v)
		}
		rel, _ := filepath.Rel(top, p)
		s[rel] = e
		return nil
	})
	if err != nil {
		t.Fatalf("snapshot: %v", err)
	}
	return s
}

// withoutRecords is s with every user.qrux.revfs.* attribute taken off,
// except on the entries keep names: what --apply should leave.
func (s snapshot) withoutRecords(keep ...string) snapshot {
	out := snapshot{}
	for p, e := range s {
		x := map[string]string{}
		for n, v := range e.xattrs {
			if !strings.HasPrefix(n, cleanup.Prefix) || contains(keep, p) {
				x[n] = v
			}
		}
		e.xattrs = x
		out[p] = e
	}
	return out
}

func contains(list []string, s string) bool {
	for _, x := range list {
		if x == s {
			return true
		}
	}
	return false
}

// sameSnapshot fails for every entry that's missing, new, or different in
// any field but access time (and change time, when ignoreCtime).
func sameSnapshot(t *testing.T, what string, want, got snapshot, ignoreCtime bool) {
	t.Helper()
	var paths []string
	for p := range want {
		paths = append(paths, p)
	}
	for p := range got {
		if _, ok := want[p]; !ok {
			paths = append(paths, p)
		}
	}
	sort.Strings(paths)
	for _, p := range paths {
		w, inW := want[p]
		g, inG := got[p]
		switch {
		case !inG:
			t.Errorf("%s: %s is gone", what, p)
		case !inW:
			t.Errorf("%s: %s is new", what, p)
		case w.line(ignoreCtime) != g.line(ignoreCtime):
			t.Errorf("%s: %s changed:\n  was %s\n  now %s", what, p, w.line(ignoreCtime), g.line(ignoreCtime))
		}
	}
}

// listing is every name under dir, recursively, without following links:
// for "nothing was created".
func listing(t *testing.T, dir string) []string {
	t.Helper()
	var out []string
	filepath.WalkDir(dir, func(p string, _ fs.DirEntry, err error) error {
		if err != nil {
			t.Fatal(err)
		}
		out = append(out, p)
		return nil
	})
	return out
}

func sameListing(t *testing.T, what string, before, after []string) {
	t.Helper()
	if strings.Join(before, "\n") != strings.Join(after, "\n") {
		t.Errorf("%s: the listing changed:\n  before %q\n  after  %q", what, before, after)
	}
}

// counts are what a run should report, worked out here the slow, obvious
// way: every entry under root in byte order, a hard-linked file once per
// inode, its names listed without following a link.
type counts struct {
	entries, files, dirs, links int // entries walked; entries with records, by kind
	attrs, withRecords          int
	byName                      map[string]int
	order                       []string // the entries in walk order, relative to root
	records                     map[string]int
}

func refCounts(t *testing.T, root string) counts {
	t.Helper()
	c := counts{byName: map[string]int{}, records: map[string]int{}}
	seen := map[[2]uint64]bool{}
	filepath.WalkDir(root, func(p string, _ fs.DirEntry, err error) error {
		if err != nil {
			t.Fatal(err)
		}
		fi, err := os.Lstat(p)
		if err != nil {
			t.Fatal(err)
		}
		st := fi.Sys().(*syscall.Stat_t)
		kind := ""
		switch m := fi.Mode(); {
		case m.IsDir():
			kind = "dir"
		case m.IsRegular():
			kind = "file"
			k := [2]uint64{uint64(st.Dev), uint64(st.Ino)}
			if seen[k] {
				return nil
			}
			seen[k] = true
		case m&fs.ModeSymlink != 0:
			kind = "link"
		default:
			return nil
		}
		rel, _ := filepath.Rel(root, p)
		c.entries++
		c.order = append(c.order, rel)
		names, _ := xattr.List(p)
		n := 0
		for _, name := range names {
			if !strings.HasPrefix(name, cleanup.Prefix) {
				continue
			}
			n++
			short := strings.TrimPrefix(name, cleanup.Prefix)
			if contains(recordNames, short) {
				c.byName[short]++
			} else {
				c.byName[otherNames]++
			}
		}
		c.records[rel] = n
		if n > 0 {
			c.attrs += n
			c.withRecords++
			switch kind {
			case "file":
				c.files++
			case "dir":
				c.dirs++
			case "link":
				c.links++
			}
		}
		return nil
	})
	return c
}

// report is what a run printed on the terminal at the end (7.8).
type report struct {
	applied                     bool
	rootLine                    string
	entries, files, dirs, links int
	attrs, touched              int
	byName                      map[string]int
	failedEntries, failedAttrs  int
	failedLine                  bool
}

var (
	reRoot    = regexp.MustCompile(`(?m)^  root 1 (.+): ([\d,]+) entries walked; records on ([\d,]+) files, ([\d,]+) folders, ([\d,]+) links$`)
	reRemoved = regexp.MustCompile(`(?m)^remove-revfs-xattrs: removed ([\d,]+) user\.qrux\.revfs\.\* attributes from ([\d,]+) entries$`)
	reWould   = regexp.MustCompile(`(?m)^  would remove ([\d,]+) attributes from ([\d,]+) entries$`)
	reByName  = regexp.MustCompile(`(?m)^  by name: (.*)\n           (.*)$`)
	reName    = regexp.MustCompile(`(v|salt|sha256|blake3|keyid|sig|size|mtime|other names) ([\d,]+)`)
	reFailed  = regexp.MustCompile(`(?m)^  failed: ([\d,]+) entr(?:y|ies), ([\d,]+) attributes? kept \(see .+\)$`)
)

func num(t *testing.T, s string) int {
	t.Helper()
	n, err := strconv.Atoi(strings.ReplaceAll(s, ",", ""))
	if err != nil {
		t.Fatalf("not a count: %q", s)
	}
	return n
}

func parseReport(t *testing.T, out string) report {
	t.Helper()
	var r report
	m := reRoot.FindStringSubmatch(out)
	if m == nil {
		t.Fatalf("no root line in the report:\n%s", out)
	}
	r.rootLine = m[1]
	r.entries, r.files, r.dirs, r.links = num(t, m[2]), num(t, m[3]), num(t, m[4]), num(t, m[5])
	if m := reRemoved.FindStringSubmatch(out); m != nil {
		r.applied = true
		r.attrs, r.touched = num(t, m[1]), num(t, m[2])
	} else if m := reWould.FindStringSubmatch(out); m != nil && strings.Contains(out, "remove-revfs-xattrs: counted only, nothing removed (add --apply to remove)\n") {
		r.attrs, r.touched = num(t, m[1]), num(t, m[2])
	} else {
		t.Fatalf("neither a removed line nor a would-remove line in the report:\n%s", out)
	}
	m = reByName.FindStringSubmatch(out)
	if m == nil {
		t.Fatalf("no by name lines in the report:\n%s", out)
	}
	r.byName = map[string]int{}
	for _, p := range reName.FindAllStringSubmatch(m[1]+"  "+m[2], -1) {
		r.byName[p[1]] = num(t, p[2])
	}
	if len(r.byName) != 9 {
		t.Errorf("by name shows %d names, want the eight and other names: %q", len(r.byName), m[0])
	}
	if m := reFailed.FindStringSubmatch(out); m != nil {
		r.failedLine = true
		r.failedEntries, r.failedAttrs = num(t, m[1]), num(t, m[2])
	}
	return r
}

// checkReport compares a report with the slow count. removed is the
// attributes the run took off (or found, counting), on touched entries.
func checkReport(t *testing.T, what string, out string, f *fixture, want counts, attrs, touched int, byName map[string]int) report {
	t.Helper()
	r := parseReport(t, out)
	if r.rootLine != quote(f.root) {
		t.Errorf("%s: the root line names %s, want %s", what, r.rootLine, quote(f.root))
	}
	if n := strings.Count(out, quote(f.root)); n != 1 {
		t.Errorf("%s: the root's path appears %d times, want once", what, n)
	}
	for _, name := range fixtureNames {
		if strings.Contains(out, name) {
			t.Errorf("%s: the report names %q; it may name only the roots (7.8)", what, name)
		}
	}
	if r.entries != want.entries || r.files != want.files || r.dirs != want.dirs || r.links != want.links {
		t.Errorf("%s: walked %d, records on %d files, %d folders, %d links; want %d, %d, %d, %d",
			what, r.entries, r.files, r.dirs, r.links, want.entries, want.files, want.dirs, want.links)
	}
	if r.attrs != attrs || r.touched != touched {
		t.Errorf("%s: %d attributes on %d entries, want %d on %d", what, r.attrs, r.touched, attrs, touched)
	}
	for _, n := range append(append([]string(nil), recordNames...), otherNames) {
		if r.byName[n] != byName[n] {
			t.Errorf("%s: by name %s %d, want %d", what, n, r.byName[n], byName[n])
		}
	}
	return r
}

// quote is ui.ShellQuote for the plain paths these tests use.
func quote(p string) string { return "'" + strings.ReplaceAll(p, "'", `'\''`) + "'" }

func options(f *fixture, apply bool, errs string) cleanup.Options {
	args := []string{"--remove-revfs-xattrs"}
	if apply {
		args = append(args, "--apply")
	}
	return cleanup.Options{Roots: []string{f.root}, Apply: apply, Errors: errs, Args: append(args, "ROOT"), Started: time.Now()}
}

// run prepares and does one run with the terminal output in a buffer.
func run(t *testing.T, opt cleanup.Options) (int, string) {
	t.Helper()
	var term bytes.Buffer
	opt.Term = &term
	r, err := cleanup.Prepare(opt)
	if err != nil {
		t.Fatalf("Prepare: %v", err)
	}
	code := r.Do()
	return code, term.String()
}

// prefixed is the user.qrux.revfs.* names on path, not following a link.
func prefixed(t *testing.T, path string) []string {
	t.Helper()
	names, err := xattr.List(path)
	if err != nil && !errors.Is(err, xattr.ErrNotSupported) {
		t.Fatalf("listing %s: %v", filepath.Base(path), err)
	}
	var out []string
	for _, n := range names {
		if strings.HasPrefix(n, cleanup.Prefix) {
			out = append(out, n)
		}
	}
	return out
}

func exists(p string) bool {
	_, err := os.Lstat(p)
	return err == nil
}
