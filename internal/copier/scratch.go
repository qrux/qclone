package copier

// The scratch store (spec v6.2 5.4.3): a spare SSD that holds what the
// reorder buffer can't fit in RAM. Chunks are appended to segment files of
// 256 MiB in a hidden folder of qclone's own on it; a segment is removed once
// everything in it has been taken back, and the folder when the run ends.
// It costs a second write and a second read of every byte that goes through
// it, so it pays only when the seeks it saves on the source cost more.

import (
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"syscall"

	"qclone/internal/nocache"
)

const segmentSize = 256 << 20

type segment struct {
	f    *os.File
	size int64 // bytes appended
	live int64 // bytes not yet taken back
}

type scratch struct {
	dir string
	cap int64 // bytes it may hold

	mu   sync.Mutex
	cur  *segment
	segs map[*segment]bool // every segment not yet removed
	n    int
	live int64
}

// newScratch makes qclone's folder under path, and takes as its capacity
// what's free on that volume less 1 GiB.
func newScratch(path string) (*scratch, error) {
	var st syscall.Statfs_t
	if err := syscall.Statfs(path, &st); err != nil {
		return nil, err
	}
	free := int64(st.Bavail) * int64(st.Bsize)
	dir := filepath.Join(path, fmt.Sprintf(".qclone-scratch-%d", os.Getpid()))
	if err := os.Mkdir(dir, 0o700); err != nil {
		return nil, err
	}
	return &scratch{dir: dir, cap: max(free-1<<30, 0), segs: map[*segment]bool{}}, nil
}

// put appends b and says where it went.
func (s *scratch) put(b []byte) (*segment, int64, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.live+int64(len(b)) > s.cap {
		return nil, 0, fmt.Errorf("the scratch disk is full")
	}
	if s.cur == nil || s.cur.size+int64(len(b)) > segmentSize {
		s.n++
		f, err := os.OpenFile(filepath.Join(s.dir, fmt.Sprintf("%06d", s.n)), os.O_RDWR|os.O_CREATE|os.O_EXCL, 0o600)
		if err != nil {
			return nil, 0, err
		}
		nocache.Set(f) // it's there to spare RAM: don't let the cache take it back
		if s.cur != nil && s.cur.live == 0 {
			s.remove(s.cur)
		}
		s.cur = &segment{f: f}
		s.segs[s.cur] = true
	}
	seg, at := s.cur, s.cur.size
	if _, err := seg.f.WriteAt(b, at); err != nil {
		return nil, 0, err
	}
	seg.size += int64(len(b))
	seg.live += int64(len(b))
	s.live += int64(len(b))
	return seg, at, nil
}

// take reads back n bytes at at in seg, and frees them.
func (s *scratch) take(seg *segment, at int64, n int) ([]byte, error) {
	b := make([]byte, n)
	if _, err := seg.f.ReadAt(b, at); err != nil {
		return nil, err
	}
	s.drop(seg, int64(n))
	return b, nil
}

// drop frees n bytes of seg without reading them.
func (s *scratch) drop(seg *segment, n int64) {
	s.mu.Lock()
	defer s.mu.Unlock()
	seg.live -= n
	s.live -= n
	if seg.live == 0 && seg != s.cur {
		s.remove(seg)
	}
}

func (s *scratch) remove(seg *segment) {
	name := seg.f.Name()
	seg.f.Close()
	os.Remove(name) // qclone's own segment
	delete(s.segs, seg)
}

func (s *scratch) used() int64 {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.live
}

// close removes the segments it made, then its (now empty) folder.
func (s *scratch) close() {
	s.mu.Lock()
	defer s.mu.Unlock()
	for seg := range s.segs {
		s.remove(seg)
	}
	s.cur = nil
	os.Remove(s.dir)
}
