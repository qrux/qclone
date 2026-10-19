// Package plan turns qclone's arguments into copy roots and walks them.
//
// Sources follow the rsync/cp convention:
//
//	qclone /path/to/source  /dst   ->  /dst/source/...   (the directory itself)
//	qclone /path/to/source/ /dst   ->  /dst/...          (its contents)
//
// A trailing "/." or a source of "." also means contents. A file source lands
// in the destination under its own name. A symlink source without a trailing
// slash is copied as a link; with one, it is followed.
package plan

import (
	"context"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
)

// Kind is what a root is.
type Kind int

const (
	Dir Kind = iota
	File
	Symlink
)

// Root is one source argument, resolved.
type Root struct {
	Arg      string // as typed
	Src      string // cleaned
	Dst      string // the path in the destination that stands for Src
	Contents bool   // trailing slash: Dst is the destination itself
	Kind     Kind
	Label    string // prefix for display paths: the source's name, or "" for contents
}

// The kinds of refusal Resolve returns, inside an *Error, so the caller can
// give each its exit status (spec qclone-v7.3 5.20) with errors.Is.
var (
	ErrUsage   = errors.New("bad arguments")                                           // exit 2: a missing or empty argument
	ErrSource  = errors.New("a source doesn't exist, or isn't a file, folder or link") // exit 19
	ErrNotDir  = errors.New("the destination exists and isn't a folder")               // exit 20
	ErrNested  = errors.New("copying into itself")                                     // exit 21
	ErrCollide = errors.New("two sources would be copied to the same place")           // exit 22
)

// Error is a refusal from Resolve. Its message names the arguments by their
// position (source 2, the destination), never by path, so it can go to
// stderr; Named are the arguments it names, for the terminal only.
type Error struct {
	Kind  error  // one of the Err values above
	Msg   string // "source 2 doesn't exist"
	Named []Arg
}

// Arg is one argument a refusal names: "source 2" and its path as typed.
type Arg struct{ What, Path string }

func (e *Error) Error() string { return e.Msg }
func (e *Error) Unwrap() error { return e.Kind }

func refuse(kind error, named []Arg, format string, a ...interface{}) *Error {
	return &Error{Kind: kind, Msg: fmt.Sprintf(format, a...), Named: named}
}

func srcArg(n int, path string) []Arg { return []Arg{{fmt.Sprintf("source %d", n), path}} }

// why is an error's reason without its path, when it has one.
func why(err error) string {
	var pe *fs.PathError
	if errors.As(err, &pe) {
		return pe.Err.Error()
	}
	return err.Error()
}

// Plan is the whole job.
type Plan struct {
	Roots   []Root
	Dst     string
	Overlap bool // two roots write into the same part of the destination
}

// Resolve checks the arguments: SRC... DST.
func Resolve(args []string) (*Plan, error) {
	if len(args) < 2 {
		return nil, refuse(ErrUsage, nil, "need at least one source and a destination")
	}
	dst := filepath.Clean(args[len(args)-1])
	if fi, err := os.Stat(dst); err == nil && !fi.IsDir() {
		return nil, refuse(ErrNotDir, []Arg{{"the destination", dst}}, "the destination exists and isn't a folder")
	} else if err != nil && !errors.Is(err, fs.ErrNotExist) {
		return nil, refuse(ErrNotDir, []Arg{{"the destination", dst}}, "the destination can't be looked at: %s", why(err))
	}
	p := &Plan{Dst: dst}
	for i, arg := range args[:len(args)-1] {
		r, err := resolveOne(arg, dst, i+1)
		if err != nil {
			return nil, err
		}
		p.Roots = append(p.Roots, r)
	}
	if err := checkInside(p); err != nil {
		return nil, err
	}
	for i := range p.Roots {
		for j := i + 1; j < len(p.Roots); j++ {
			a, b := p.Roots[i], p.Roots[j]
			// Folded: on a case-insensitive disk Docs and docs are one folder.
			fa, fb := strings.ToLower(a.Dst), strings.ToLower(b.Dst)
			if within(fa, fb) || within(fb, fa) {
				if a.Kind != Dir && b.Kind != Dir && a.Dst == b.Dst {
					return nil, refuse(ErrCollide, append(srcArg(i+1, a.Arg), srcArg(j+1, b.Arg)...), "sources %d and %d would both be copied to the same place", i+1, j+1)
				}
				p.Overlap = true
			}
		}
	}
	return p, nil
}

func contentsArg(arg string) bool {
	if strings.HasSuffix(arg, "/") || strings.HasSuffix(arg, "/.") {
		return true
	}
	b := filepath.Base(arg)
	return b == "." || b == ".."
}

// resolveOne resolves source n (1-based) of the arguments.
func resolveOne(arg, dst string, n int) (Root, error) {
	if arg == "" {
		return Root{}, refuse(ErrUsage, nil, "source %d is empty", n)
	}
	src := filepath.Clean(arg)
	r := Root{Arg: arg, Src: src}
	missing := func(err error) error {
		if errors.Is(err, fs.ErrNotExist) {
			return refuse(ErrSource, srcArg(n, arg), "source %d doesn't exist", n)
		}
		return refuse(ErrSource, srcArg(n, arg), "source %d can't be looked at: %s", n, why(err))
	}
	if contentsArg(arg) {
		fi, err := os.Stat(src)
		if err != nil {
			return r, missing(err)
		}
		if !fi.IsDir() {
			return r, refuse(ErrSource, srcArg(n, arg), "source %d ends in / but isn't a folder", n)
		}
		r.Contents, r.Kind, r.Dst = true, Dir, dst
		return r, nil
	}
	fi, err := os.Lstat(src)
	if err != nil {
		return r, missing(err)
	}
	switch m := fi.Mode(); {
	case m.IsDir():
		r.Kind = Dir
	case m.IsRegular():
		r.Kind = File
	case m&fs.ModeSymlink != 0:
		r.Kind = Symlink
	default:
		return r, refuse(ErrSource, srcArg(n, arg), "source %d isn't a file, folder or link", n)
	}
	r.Label = filepath.Base(src)
	r.Dst = filepath.Join(dst, r.Label)
	return r, nil
}

// checkInside refuses any root whose source and destination overlap: the
// destination inside the source (the copy would copy itself, forever), or the
// source inside its destination (the copy would overwrite what it is reading).
// It compares by file identity, not by name, so letter case, Unicode forms,
// firmlinks and symlinks can't get past it.
func checkInside(p *Plan) error {
	for i, r := range p.Roots {
		n := i + 1
		src, err := os.Stat(r.Src)
		if err != nil {
			return refuse(ErrSource, srcArg(n, r.Arg), "source %d can't be looked at: %s", n, why(err))
		}
		if Under(r.Dst, src) {
			if r.Kind == Dir {
				return refuse(ErrNested, srcArg(n, r.Arg), "the destination is inside source %d", n)
			}
			return refuse(ErrNested, srcArg(n, r.Arg), "source %d would be copied onto itself", n)
		}
		if r.Kind != Dir {
			continue
		}
		if dst, err := os.Stat(r.Dst); err == nil && Under(r.Src, dst) {
			return refuse(ErrNested, srcArg(n, r.Arg), "source %d is inside the destination", n)
		}
	}
	return nil
}

// Under reports whether path, or any directory above it, is the file target.
// It compares real directories (os.SameFile on each ancestor), not names, so
// letter case on a case-insensitive volume, Unicode normalization forms,
// firmlinks and symlinks in the path can't slip past it.
//
// Both the path as written and the path with every symlink in it resolved
// are walked up, so a link to a folder inside target, reached from outside,
// is inside too. A path that doesn't exist yet is resolved as far as it
// exists.
func Under(path string, target os.FileInfo) bool {
	abs, err := filepath.Abs(path)
	if err != nil {
		return false
	}
	if under(abs, target) {
		return true
	}
	if real := resolved(abs); real != abs {
		return under(real, target)
	}
	return false
}

// resolved is abs with the symlinks in its longest existing part resolved,
// and the rest as written.
func resolved(abs string) string {
	rest := ""
	for cur := abs; ; {
		if r, err := filepath.EvalSymlinks(cur); err == nil {
			return filepath.Join(r, rest)
		}
		parent := filepath.Dir(cur)
		if parent == cur {
			return abs
		}
		rest = filepath.Join(filepath.Base(cur), rest)
		cur = parent
	}
}

func under(abs string, target os.FileInfo) bool {
	for cur := abs; ; {
		if fi, err := os.Stat(cur); err == nil && os.SameFile(fi, target) {
			return true
		}
		parent := filepath.Dir(cur)
		if parent == cur {
			return false
		}
		cur = parent
	}
}

// within reports whether path is dir or under it.
func within(path, dir string) bool {
	if path == dir {
		return true
	}
	if dir == "/" {
		return strings.HasPrefix(path, "/")
	}
	return strings.HasPrefix(path, dir+"/")
}

// Entry is one thing found under a root.
type Entry struct {
	Root int
	Src  string
	Dst  string
	Show string // path as shown in the display: relative to the destination
	Rel  string // path relative to the root ("" for the root itself)
	Info fs.FileInfo
	Err  error // the walk could not read this path
}

// Order is the order files are copied in.
type Order int

const (
	// OrderHash copies in order of a hash of each path, within a window of the
	// next 1,024 files found: files from different folders, and so usually from
	// different times and different parts of the drive, are in flight together.
	OrderHash Order = iota
	// OrderDFS is depth first, names sorted within each folder.
	OrderDFS
	// OrderDirent is depth first, in the order the file system lists each
	// folder (on APFS that is already a hash of the names; on exFAT, roughly
	// creation order).
	OrderDirent
)

// ParseOrder reads --order.
func ParseOrder(s string) (Order, error) {
	switch s {
	case "hash":
		return OrderHash, nil
	case "dfs":
		return OrderDFS, nil
	case "dirent":
		return OrderDirent, nil
	}
	return 0, fmt.Errorf("--order must be hash, dfs or dirent, not %q", s)
}

func (o Order) String() string { return [...]string{"hash", "dfs", "dirent"}[o] }

// Walk visits every root in order, parents before children, each folder's
// entries in the order sort gives (sort.go). A directory that can't be read
// is reported with Err set and skipped; the walk goes on. When visit returns
// false for a directory, its contents are skipped.
func Walk(ctx context.Context, p *Plan, sorted Sort, visit func(Entry) bool) error {
	for i, r := range p.Roots {
		if ctx.Err() != nil {
			return ctx.Err()
		}
		if r.Kind != Dir {
			fi, err := os.Lstat(r.Src)
			visit(Entry{Root: i, Src: r.Src, Dst: r.Dst, Show: r.Label, Info: fi, Err: err})
			continue
		}
		top := r.Src
		if r.Contents {
			// A trailing slash follows a link to a directory.
			if t, err := filepath.EvalSymlinks(r.Src); err == nil {
				top = t
			}
		}
		i, r := i, r
		err := walkTree(ctx, top, sorted, func(path string, info fs.FileInfo, err error) bool {
			rel, _ := filepath.Rel(top, path)
			if rel == "." {
				rel = ""
			}
			return visit(Entry{Root: i, Src: path, Dst: filepath.Join(r.Dst, rel), Show: filepath.Join(r.Label, rel), Rel: rel, Info: info, Err: err})
		})
		if err != nil {
			return err
		}
	}
	return nil
}

func walkTree(ctx context.Context, top string, sorted Sort, fn func(string, fs.FileInfo, error) bool) error {
	info, err := os.Lstat(top)
	if err != nil {
		fn(top, nil, err)
		return nil
	}
	return walkFrom(ctx, top, info, sorted, fn)
}

// walkFrom visits path, then (for a directory fn kept) everything under it.
// A directory that can't be listed is visited a second time, with the error.
func walkFrom(ctx context.Context, path string, info fs.FileInfo, sorted Sort, fn func(string, fs.FileInfo, error) bool) error {
	if ctx.Err() != nil {
		return ctx.Err()
	}
	if !fn(path, info, nil) || !info.IsDir() {
		return nil
	}
	f, err := os.Open(path)
	var ents []fs.DirEntry
	if err == nil {
		ents, err = f.ReadDir(-1)
		f.Close()
	}
	if err != nil {
		fn(path, info, err)
		return nil
	}
	ents = sorted.entries(ents)
	for _, e := range ents {
		child := filepath.Join(path, e.Name())
		fi, err := e.Info()
		if err != nil {
			fn(child, nil, err)
			continue
		}
		if err := walkFrom(ctx, child, fi, sorted, fn); err != nil {
			return err
		}
	}
	return nil
}
