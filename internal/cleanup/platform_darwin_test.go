//go:build darwin

package cleanup_test

import (
	"os/exec"
	"syscall"
	"testing"
)

// On macOS a symlink can carry attributes of its own (XATTR_NOFOLLOW), a
// file can carry a Finder tag, and an owner can set uchg.
const (
	linkRecords  = true
	finderTags   = true
	immutableOK  = true
	ufImmutable  = 0x2 // UF_IMMUTABLE, what chflags uchg sets
	platformName = "macOS"
)

// statFields are the parts of a stat that differ by platform: modification,
// change, access and birth times, and st_flags.
func statFields(st *syscall.Stat_t) (mtime, ctime, atime, birth int64, flags uint32) {
	return st.Mtimespec.Nano(), st.Ctimespec.Nano(), st.Atimespec.Nano(), st.Birthtimespec.Nano(), st.Flags
}

// chflags runs chflags(1) on path; the spec's fixture sets uchg the way a
// person would.
func chflags(t *testing.T, flag, path string) {
	t.Helper()
	if out, err := exec.Command("/usr/bin/chflags", flag, path).CombinedOutput(); err != nil {
		t.Fatalf("chflags %s: %v: %s", flag, err, out)
	}
}

// lock sets uchg on path and clears it when the test ends, so the temporary
// folder can be removed.
func lock(t *testing.T, path string) {
	t.Helper()
	chflags(t, "uchg", path)
	t.Cleanup(func() {
		exec.Command("/usr/bin/chflags", "nouchg", path).Run()
	})
}
