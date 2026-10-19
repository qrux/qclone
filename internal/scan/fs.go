package scan

import (
	"errors"
	"io/fs"
	"os"
	"syscall"

	"qclone/internal/xattrnames"
)

// FS is every call the scan makes to the file systems it reads (spec
// qclone-v7.3 5.2.6): it opens, stats, lists and reads through one of these,
// so a test can wrap it with a recorder (10.5) and fake mount flags and file
// system types (10.6). There is no call here that writes.
type FS interface {
	Lstat(path string) (fs.FileInfo, error)
	// Stat follows a symlink: only for a ROOT, which may be a link to the
	// folder the user meant.
	Stat(path string) (fs.FileInfo, error)
	// OpenDir: O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC.
	OpenDir(path string) (*os.File, error)
	// OpenFile opens a regular file to read with flags, which are always
	// readFlags; they're passed so a recorder can check them.
	OpenFile(path string, flags int) (*os.File, error)
	// ListXattr lists an entry's attribute names (never a value), on a
	// symlink the link's own.
	ListXattr(path string) ([]string, error)
	// Statfs describes the volume holding path.
	Statfs(path string) (Volume, error)
}

// The open flags (5.2.6). O_NONBLOCK: a FIFO swapped in after the walk can't
// hang the scan. No O_NOATIME on Linux: access times are kept by the mount
// option alone (5.3.2).
const (
	readFlags = os.O_RDONLY | syscall.O_NOFOLLOW | syscall.O_NONBLOCK | syscall.O_CLOEXEC
	dirFlags  = os.O_RDONLY | syscall.O_DIRECTORY | syscall.O_NOFOLLOW | syscall.O_CLOEXEC
)

// Volume is what statfs says about a file system.
type Volume struct {
	Type       string // plan.FSType's name: apfs, hfs, btrfs, ...
	NoAtime    bool   // mounted noatime (MNT_NOATIME, ST_NOATIME)
	ReadOnly   bool   // mounted read-only (MNT_RDONLY, ST_RDONLY)
	MountPoint string // where it's mounted (5.3.4)
	CanClone   bool   // files can share blocks: APFS; Btrfs or XFS on Linux (5.10.6)
}

// OS is the real file systems.
type OS struct{}

func (OS) Lstat(path string) (fs.FileInfo, error) { return os.Lstat(path) }
func (OS) Stat(path string) (fs.FileInfo, error)  { return os.Stat(path) }
func (OS) OpenDir(path string) (*os.File, error)  { return os.OpenFile(path, dirFlags, 0) }
func (OS) OpenFile(path string, flags int) (*os.File, error) {
	if flags != readFlags {
		return nil, errNotRead
	}
	return os.OpenFile(path, readFlags, 0)
}

// errNotRead: the seam opens files to read, with readFlags, and nothing else.
var errNotRead = errors.New("the scan opens files only to read them")

func (OS) ListXattr(path string) ([]string, error) { return xattrnames.List(path) }
func (OS) Statfs(path string) (Volume, error)      { return statfs(path) }

// meta is what the scan keeps of an entry's stat.
type meta struct {
	dev, ino     uint64
	nlink        uint32
	size         int64
	mtime, ctime int64 // nanoseconds
	flags        uint32
}

func metaOf(fi fs.FileInfo) meta {
	st, ok := fi.Sys().(*syscall.Stat_t)
	if !ok {
		return meta{size: fi.Size(), mtime: fi.ModTime().UnixNano(), nlink: 1}
	}
	return statMeta(st)
}

// isNotSupported: the file system has no extended attributes (ENOTSUP):
// the entry has none, and that isn't an error (5.14.2).
func isNotSupported(err error) bool {
	return errors.Is(err, xattrnames.ErrNotSupported) || errors.Is(err, syscall.ENOTSUP) || errors.Is(err, syscall.EOPNOTSUPP)
}
