package plan

import (
	"context"
	"errors"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
)

// DirFS is how WalkFS lists and stats: the scan's seam onto the file system
// (spec qclone-v7.3 5.5.1), so a test can record every call.
type DirFS interface {
	Lstat(path string) (fs.FileInfo, error)
	// OpenDir opens a directory O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
	// O_CLOEXEC: never through a symlink, never for writing.
	OpenDir(path string) (*os.File, error)
}

// ErrChanged: a directory isn't the one the walk's lstat saw (it was swapped,
// or replaced by a link, between the two).
var ErrChanged = errors.New("it changed while the walk was reading it")

// WalkFS is plan.Walk's sibling for the scan and --remove-revfs-xattrs:
// depth first, parents before children, each directory's entries compared
// byte by byte (SortBytes), files and directories interleaved, so its order,
// and everything derived from it, is deterministic. It opens each directory
// through fsys and checks with fstat that it's the directory lstat saw, and
// it never follows a symlink: root's own info is rootInfo (the caller stats
// root, following it if it's a link to a directory, since that's what the
// user typed), and nothing under it is followed. visit returns false to skip
// a directory's contents. A directory that can't be listed is visited a
// second time, with the error, and the walk goes on.
func WalkFS(ctx context.Context, fsys DirFS, root string, rootInfo fs.FileInfo, visit func(path string, info fs.FileInfo, err error) bool) error {
	return walkFS(ctx, fsys, root, rootInfo, true, visit)
}

func walkFS(ctx context.Context, fsys DirFS, path string, info fs.FileInfo, top bool, visit func(string, fs.FileInfo, error) bool) error {
	if ctx.Err() != nil {
		return ctx.Err()
	}
	if !visit(path, info, nil) || !info.IsDir() {
		return nil
	}
	open := path
	if top {
		open = filepath.Join(path, ".") + string(filepath.Separator) + "." // the root may be a link to a directory: open what it names
	}
	d, err := fsys.OpenDir(open)
	var names []string
	if err == nil {
		var fi fs.FileInfo
		if fi, err = d.Stat(); err == nil && (!fi.IsDir() || !os.SameFile(fi, info)) {
			err = ErrChanged
		}
		if err == nil {
			names, err = d.Readdirnames(-1)
		}
		d.Close()
	}
	if err != nil {
		visit(path, info, err)
		return nil
	}
	sort.Strings(names) // byte by byte
	for _, name := range names {
		child := filepath.Join(path, name)
		fi, err := fsys.Lstat(child)
		if err != nil {
			visit(child, nil, err)
			continue
		}
		if err := walkFS(ctx, fsys, child, fi, false, visit); err != nil {
			return err
		}
	}
	return nil
}
