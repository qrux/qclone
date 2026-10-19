package scan

import (
	"context"
	"fmt"
	"hash/fnv"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"

	"qclone/internal/extent"
	"qclone/internal/plan"
	"qclone/internal/sim"
)

// recordPrefix starts the names of v6.2's hash records, which the scan
// counts by name and never reads or touches (5.14).
const recordPrefix = "user.qrux.revfs."

// walkFrame is one folder on the walk's way down.
type walkFrame struct {
	path string
	dir  int32
	dev  uint64
}

// walkGroup walks a disk group's ROOTs, one after another in argument order,
// calling found for each new file, and after each ROOT's walk, done (nil:
// nothing), which reads that ROOT before the next is walked: ROOTs on one
// disk are read one after another (5.6.1).
func (s *Scan) walkGroup(ctx context.Context, g *group, found func(*fileRec), done func(*root)) {
	defer g.walked.Store(true)
	for i, r := range g.roots {
		if ctx.Err() != nil {
			return
		}
		s.walkRoot(ctx, r, found)
		if i == len(g.roots)-1 && ctx.Err() == nil {
			// The last ROOT is walked: everything is found, though it may
			// not all be read yet.
			g.walked.Store(true)
			g.walkComplete.Store(true)
		}
		if done != nil && ctx.Err() == nil {
			done(r)
		}
	}
	if ctx.Err() == nil {
		g.walkComplete.Store(true)
	}
}

func (s *Scan) addDir(parent int32, name string) int32 {
	s.pathsMu.Lock()
	defer s.pathsMu.Unlock()
	s.dirs = append(s.dirs, dirRec{parent: parent, name: name})
	s.namesBytes.Add(int64(len(name)))
	return int32(len(s.dirs) - 1)
}

// pathOf rebuilds path i.
func (s *Scan) pathOf(i int32) string {
	s.pathsMu.Lock()
	p := s.paths[i]
	s.pathsMu.Unlock()
	return s.dirPath(p.dir, p.name)
}

func (s *Scan) dirPath(dir int32, name string) string {
	var parts []string
	if name != "" {
		parts = append(parts, name)
	}
	s.pathsMu.Lock()
	for d := dir; d >= 0; d = s.dirs[d].parent {
		parts = append(parts, s.dirs[d].name)
	}
	s.pathsMu.Unlock()
	for i, j := 0, len(parts)-1; i < j; i, j = i+1, j-1 {
		parts[i], parts[j] = parts[j], parts[i]
	}
	return filepath.Join(parts...)
}

func (s *Scan) extID(e string) int32 {
	id, ok := s.exts[e]
	if !ok {
		id = int32(len(s.extNames))
		s.exts[e] = id
		s.extNames = append(s.extNames, e)
	}
	return id
}

// addPath records one name of f; full keeps its folder and name (the dup
// log's, and the path a file is opened by).
func (s *Scan) addPath(f *fileRec, dir int32, name string, full bool) int32 {
	s.pathsMu.Lock()
	defer s.pathsMu.Unlock()
	p := pathRec{file: f, ext: s.extID(extOf(name)), dir: -1}
	if full {
		p.dir, p.name = dir, name
		s.namesBytes.Add(int64(len(name)))
	}
	s.paths = append(s.paths, p)
	return int32(len(s.paths) - 1)
}

// hasRecord: names holds a v6.2 record's attribute.
func hasRecord(names []string) bool {
	for _, n := range names {
		if strings.HasPrefix(n, recordPrefix) {
			return true
		}
	}
	return false
}

// records counts an entry carrying a record, by kind and under its ROOT.
func (s *Scan) records(r *root, path string, kind *countKind, crossed bool) bool {
	names, err := s.fsys.ListXattr(path)
	if err != nil {
		if !isNotSupported(err) {
			s.c.xattrNotes.Add(1)
			s.errs.Note("xattr", path, fmt.Sprintf("its attribute names couldn't be listed (%s); it isn't counted for records", why(err)))
		}
		return false
	}
	if !hasRecord(names) {
		return false
	}
	switch *kind {
	case kindFile:
		s.c.recordFiles.Add(1)
		r.recFiles.Add(1)
	case kindDir:
		s.c.recordDirs.Add(1)
		r.recDirs.Add(1)
	case kindLink:
		s.c.recordLinks.Add(1)
		r.recLinks.Add(1)
	}
	r.records.Add(1)
	if crossed {
		r.crossed.Store(true)
	}
	return true
}

type countKind int

const (
	kindFile countKind = iota
	kindDir
	kindLink
)

// walkRoot walks one ROOT (5.5).
func (s *Scan) walkRoot(ctx context.Context, r *root, found func(*fileRec)) {
	info, err := s.fsys.Stat(r.arg)
	if err != nil {
		s.errs.Log("list", r.abs, err)
		return
	}
	var stack []walkFrame
	cloneOf := map[uint64]bool{r.dev: r.vol.CanClone}
	var pos uint64
	g := r.group
	plan.WalkFS(ctx, walkSeam{s.fsys}, r.abs, info, func(path string, fi fs.FileInfo, err error) bool {
		parent := filepath.Dir(path)
		for len(stack) > 0 && stack[len(stack)-1].path != parent {
			stack = stack[:len(stack)-1]
		}
		if err != nil {
			if fi != nil && fi.IsDir() {
				s.errs.Log("list", path, fmt.Errorf("the folder can't be read: %s", why(err)))
			} else {
				s.errs.Log("stat", path, fmt.Errorf("can't be looked at: %s", why(err)))
			}
			return false
		}
		m := metaOf(fi)
		top := len(stack) == 0
		parentDev := r.dev
		dir := int32(-1)
		if !top {
			parentDev, dir = stack[len(stack)-1].dev, stack[len(stack)-1].dir
		}
		crossed := m.dev != r.dev
		mode := fi.Mode()
		name := filepath.Base(path)
		switch {
		case mode.IsDir():
			if !top && m.dev != parentDev {
				if !s.enterMount(path, m.dev, cloneOf) {
					return false
				}
			}
			s.c.dirs.Add(1)
			k := kindDir
			names := path
			if top { // the ROOT may be a link to the folder meant: the folder's names
				if real, err := filepath.EvalSymlinks(path); err == nil {
					names = real
				}
			}
			s.records(r, names, &k, crossed)
			var idx int32
			if top {
				idx = s.addDir(-1, r.abs)
			} else {
				idx = s.addDir(dir, name)
			}
			stack = append(stack, walkFrame{path: path, dir: idx, dev: m.dev})
			return true
		case mode&fs.ModeSymlink != 0:
			s.c.links.Add(1)
			k := kindLink
			s.records(r, path, &k, crossed)
			return false
		case mode.IsRegular():
		default:
			switch {
			case mode&fs.ModeNamedPipe != 0:
				s.c.fifos.Add(1)
			case mode&fs.ModeSocket != 0:
				s.c.sockets.Add(1)
			case mode&fs.ModeDevice != 0:
				s.c.devices.Add(1)
			default:
				s.c.others.Add(1)
			}
			return false
		}
		s.c.regularPaths.Add(1)
		pos++
		if m.nlink > 1 {
			key := [2]uint64{m.dev, m.ino}
			s.filesMu.Lock()
			f := s.byInode[key]
			s.filesMu.Unlock()
			if f != nil { // another name of a file already found: it joins it
				i := s.addPath(f, dir, name, s.duplog != nil)
				f.npaths++
				if path < s.minPathOf(f) {
					f.min = i
					if s.duplog == nil { // the first path in byte order is kept, for the rows
						s.pathsMu.Lock()
						s.paths[i].dir, s.paths[i].name = dir, name
						s.pathsMu.Unlock()
					}
				}
				return false
			}
		}
		if dataless(m) {
			s.c.dataless.Add(1)
			k := kindFile
			s.records(r, path, &k, crossed)
			return false // reading it would download it (5.2.7)
		}
		f := &fileRec{key: uint64(r.n)<<48 | pos, root: r, group: g, m: m, clone: cloneOf[m.dev], npaths: 1}
		f.open = s.addPath(f, dir, name, true)
		f.min = f.open
		k := kindFile
		f.record = s.records(r, path, &k, crossed)
		h := fnv.New64a()
		io.WriteString(h, path)
		f.hashKey = h.Sum64()
		f.id = s.ft.add(f)
		s.filesMu.Lock()
		if m.nlink > 1 {
			s.byInode[[2]uint64{m.dev, m.ino}] = f
		}
		s.filesMu.Unlock()
		s.c.inodes.Add(1)
		s.c.bytesFound.Add(m.size)
		g.filesFound.Add(1)
		g.bytesFound.Add(m.size)
		if g.hdd && m.size > 0 && s.opt.Mode != FilesOnly {
			s.lookExtents(f, path)
		}
		found(f)
		s.checkMemory()
		return false
	})
}

// minPathOf is f's first path in byte order so far.
func (s *Scan) minPathOf(f *fileRec) string { return s.pathOf(f.min) }

// enterMount decides whether the walk enters a folder on another file
// system (5.5.3): not without --cross-mounts; with it, only a volume mounted
// noatime or read-only (or with --ignore-noatime) (5.3.3).
func (s *Scan) enterMount(path string, dev uint64, cloneOf map[uint64]bool) bool {
	if !s.opt.CrossMounts {
		s.c.mountsNotEntered.Add(1)
		return false
	}
	v, err := s.fsys.Statfs(path)
	if err != nil || (!v.NoAtime && !v.ReadOnly && !s.opt.IgnoreNoatime) {
		s.c.mountsNoAtime.Add(1)
		s.errs.Note("mount", path, "not entered: its volume isn't mounted noatime (or read-only), so reading it would change access times")
		return false
	}
	cloneOf[dev] = v.CanClone
	return true
}

// lookExtents finds where f sits on a spinning disk, during the walk, as
// copy mode does for a spinning source (5.5.6): opened as for reading, and
// the extents asked of that descriptor. Metadata only.
func (s *Scan) lookExtents(f *fileRec, path string) {
	if m, ok := f.group.drive.(sim.Mapper); ok {
		f.extents = m.Extents(path, f.m.size)
	} else {
		fh, err := s.fsys.OpenFile(path, readFlags)
		if err != nil {
			return // it goes after the mapped files; reading it says what's wrong
		}
		if st, err := fh.Stat(); err == nil && st.Mode().IsRegular() && sameFile(metaOf(st), f.m) {
			f.extents, _ = extent.Of(fh, f.m.size)
		}
		fh.Close()
	}
	if len(f.extents) > 1 {
		f.group.fragmented.Add(1)
	}
}

func sameFile(a, b meta) bool { return a.dev == b.dev && a.ino == b.ino }

// walkSeam is the FS as plan.WalkFS takes it.
type walkSeam struct{ fs FS }

func (w walkSeam) Lstat(p string) (fs.FileInfo, error) { return w.fs.Lstat(p) }
func (w walkSeam) OpenDir(p string) (*os.File, error)  { return w.fs.OpenDir(p) }

var _ plan.DirFS = walkSeam{}
