//go:build linux

package cleanup_test

import (
	"errors"
	"os"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
	"time"

	"qclone/internal/cleanup"
	"qclone/internal/xattr"
)

// On Linux a user. attribute can't be put on a symlink, there's no Finder,
// and setting the immutable flag takes root, so those parts of the fixture
// are macOS only.
const (
	linkRecords  = false
	finderTags   = false
	immutableOK  = false
	ufImmutable  = 0
	platformName = "Linux"
)

func statFields(st *syscall.Stat_t) (mtime, ctime, atime, birth int64, flags uint32) {
	return st.Mtim.Nano(), st.Ctim.Nano(), st.Atim.Nano(), 0, 0
}

func lock(t *testing.T, path string) { t.Fatal("no uchg on Linux") }

// On Linux internal/xattr uses the l calls, so it acts on a symlink itself:
// listing a link to a file with records gets none of the target's, and a
// removal through the link leaves the target's alone (spec qclone-v7.3 7.4,
// 10.17).
func TestLinuxXattrOnSymlinkActsOnLink(t *testing.T) {
	base := t.TempDir()
	target := filepath.Join(base, "target-outside.txt")
	if err := os.WriteFile(target, []byte("target\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	writeRecord(t, target)
	link := filepath.Join(base, "the-link")
	if err := os.Symlink(target, link); err != nil {
		t.Fatal(err)
	}
	names, err := xattr.List(link)
	if err != nil && !errors.Is(err, xattr.ErrNotSupported) {
		t.Fatalf("listing the link: %v", err)
	}
	for _, n := range names {
		if strings.HasPrefix(n, cleanup.Prefix) {
			t.Errorf("listing the link got the target's %s: the list call follows the link", n)
		}
	}
	xattr.Remove(link, cleanup.Prefix+"v") // fails (EPERM) or does nothing; it must not reach the target
	if v, err := xattr.Get(target, cleanup.Prefix+"v"); err != nil || len(v) == 0 {
		t.Errorf("a removal through the link took the target's record: %v", err)
	}

	// And a run over a folder holding only the link leaves the target as it was.
	root := filepath.Join(base, "fx")
	os.Mkdir(root, 0o755)
	os.Symlink(target, filepath.Join(root, "outside-link"))
	r, err := cleanup.Prepare(cleanup.Options{Roots: []string{root}, Apply: true, Errors: filepath.Join(base, "errs.txt"), Started: time.Now()})
	if err != nil {
		t.Fatal(err)
	}
	if code := r.Do(); code != 0 {
		t.Errorf("exit %d, want 0", code)
	}
	for _, n := range recordNames {
		if _, err := xattr.Get(target, cleanup.Prefix+n); err != nil {
			t.Errorf("the target lost %s: %v", n, err)
		}
	}
}
