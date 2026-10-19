package scan

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"qclone/internal/dispatch"
	"qclone/internal/nocache"
	"qclone/internal/rate"
)

// A spinning source (5.7): reads of 1 MiB, three in flight, adjacent, in disk
// order (the copy's sweepChunk and sweepReaders).
const (
	hddRead    = 1 << 20
	hddReaders = 3
)

// reading is one file being read: its descriptor, its stream, and its reads
// in flight.
type reading struct {
	f        *fileRec
	st       *stream
	mu       sync.Mutex
	fh       *os.File
	openErr  error
	inflight int
	issued   int64 // bytes handed out
	failed   atomic.Bool
	deferred atomic.Bool
	short    atomic.Bool // a read came up short: the file changed
	closed   bool        // settled (under mu): no more reads of it
	started  time.Time   // the display's: when its first read went out
	meter    *rate.Meter // its bytes read, for the display
	read     atomic.Int64
}

// open opens the file to read (5.2.6) and checks it's the one the walk saw.
func (s *Scan) openRead(f *fileRec) (*os.File, error) {
	path := s.pathOf(f.open)
	fh, err := s.fsys.OpenFile(path, readFlags)
	if err != nil {
		return nil, err
	}
	st, err := fh.Stat()
	if err != nil {
		fh.Close()
		return nil, err
	}
	if !st.Mode().IsRegular() || !sameFile(metaOf(st), f.m) {
		fh.Close()
		return nil, errChanged
	}
	if !s.opt.Cached {
		nocache.Set(fh)
	}
	return fh, nil
}

var errChanged = errors.New("it changed: it isn't the file the walk found")

// readAt reads b at off of f through its group's simulated disk, if it has
// one.
func (s *Scan) readAt(f *fileRec, fh *os.File, b []byte, off int64) (int, error) {
	if d := f.group.drive; d != nil {
		return d.ReadAt(s.pathOf(f.open), f.m.size, fh, b, off)
	}
	return fh.ReadAt(b, off)
}

// afterRead is the check after a file's last read (5.18.3): fstat must show
// the size, modification time and change time the walk's lstat saw.
func afterRead(fh *os.File, f *fileRec) bool {
	st, err := fh.Stat()
	if err != nil {
		return false
	}
	m := metaOf(st)
	return sameFile(m, f.m) && m.size == f.m.size && m.mtime == f.m.mtime && m.ctime == f.m.ctime
}

// finishRead ends a file that every byte was read of: the after-read check,
// then it's counted (or listed as changed).
func (s *Scan) finishRead(r *reading) {
	ok := !r.short.Load() && afterRead(r.fh, r.f) && r.st.end()
	if !ok {
		r.st.drop()
		r.f.state.Store(stChanged)
		s.c.changed.Add(1)
		s.errs.Log("read", s.pathOf(r.f.open), fmt.Errorf("changed while it was read (its size, modification time or change time moved, or a read came up short); not counted"))
		return
	}
	r.f.group.filesRead.Add(1)
	s.c.filesRead.Add(1)
	s.complete(r.st)
}

func (s *Scan) unreadable(f *fileRec, err error) {
	f.state.Store(stUnreadable)
	s.c.unreadable.Add(1)
	s.errs.Log("read", s.pathOf(f.open), fmt.Errorf("can't be read: %s; not counted", why(err)))
}

// diskOrder sorts a spinning disk's files by the device offset of their
// first byte, one way, upward; files the file system won't map go after,
// in walk order (5.7.2).
func diskOrder(files []*fileRec) {
	sort.SliceStable(files, func(i, j int) bool {
		a, b := files[i], files[j]
		switch {
		case len(a.extents) > 0 && len(b.extents) > 0:
			return a.extents[0].Physical < b.extents[0].Physical
		case len(a.extents) > 0:
			return true
		case len(b.extents) > 0:
			return false
		}
		return a.key < b.key
	})
}

// readHDD reads a spinning disk's files (5.7): the walk is done; files go in
// disk order, whole, start to end; a stall (a read past 500 ms, or an error)
// defers that file, and the deferred ones are read once more at the end, one
// read at a time with ordinary patience. No skip-ahead, no bisection, no
// drive settings.
func (s *Scan) readHDD(ctx context.Context, g *group, files []*fileRec) {
	var todo []*fileRec
	for _, f := range files {
		if f.state.Load() == stFound && f.m.size > 0 {
			todo = append(todo, f)
		}
	}
	diskOrder(todo)
	g.sweeping.Store(true) // this ROOT's walk is done: its totals are known
	if h := s.opt.Hooks; h != nil && h.Delay != nil {
		h.Delay(g.n)
	}
	type job struct {
		r   *reading
		off int64
		n   int
	}
	var (
		mu       sync.Mutex
		next     int // index into todo
		cur      *reading
		deferred []*fileRec
	)
	// take hands out the next read: the rest of the file in hand, or the
	// start of the next one.
	take := func() (job, bool) {
		mu.Lock()
		defer mu.Unlock()
		for ctx.Err() == nil {
			if cur != nil && !cur.deferred.Load() && !cur.failed.Load() {
				cur.mu.Lock()
				if !cur.closed && cur.issued < cur.f.m.size {
					n := int(min(int64(hddRead), cur.f.m.size-cur.issued))
					j := job{cur, cur.issued, n}
					cur.issued += int64(n)
					cur.inflight++
					cur.mu.Unlock()
					return j, true
				}
				cur.mu.Unlock()
			}
			if next >= len(todo) {
				return job{}, false
			}
			f := todo[next]
			next++
			cur = &reading{f: f, st: s.newStream(f)}
			s.activeAdd(cur)
		}
		return job{}, false
	}
	type started struct {
		r  *reading
		at time.Time
	}
	var inflightMu sync.Mutex
	inflight := map[*job]started{}
	stopWatch := make(chan struct{})
	go func() { // the stall line: a read in flight past it defers its file
		t := time.NewTicker(20 * time.Millisecond)
		defer t.Stop()
		for {
			select {
			case <-stopWatch:
				return
			case now := <-t.C:
				inflightMu.Lock()
				for _, st := range inflight {
					if now.Sub(st.at) > dispatch.DefaultStallLine && st.r.deferred.CompareAndSwap(false, true) {
						g.stalls.Add(1)
						g.trouble(fmt.Sprintf("a read took over %s", dispatch.DefaultStallLine))
					}
				}
				inflightMu.Unlock()
			}
		}
	}()
	// settle closes a file once its last read is back: finished, or dropped
	// for the second pass.
	settle := func(r *reading) {
		r.mu.Lock()
		r.inflight--
		last := !r.closed && r.inflight == 0 && (r.issued == r.f.m.size || r.deferred.Load() || r.failed.Load() || ctx.Err() != nil)
		if last {
			r.closed = true
		}
		r.mu.Unlock()
		if !last {
			return
		}
		switch {
		case r.deferred.Load():
			r.st.drop()
			mu.Lock()
			deferred = append(deferred, r.f)
			mu.Unlock()
			g.deferred.Add(1)
		case r.failed.Load():
			r.st.drop()
		case ctx.Err() != nil && r.st.Cursor() < r.f.m.size:
			r.st.drop() // stopped part way: not reached
		default:
			s.finishRead(r)
		}
		if r.fh != nil {
			r.fh.Close()
		}
		s.activeDel(r)
	}
	var wg sync.WaitGroup
	for i := 0; i < hddReaders; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for {
				j, ok := take()
				if !ok {
					return
				}
				r := j.r
				r.mu.Lock()
				if r.fh == nil && r.openErr == nil {
					r.fh, r.openErr = s.openRead(r.f)
				}
				fh, oerr := r.fh, r.openErr
				r.mu.Unlock()
				if oerr != nil {
					if r.failed.CompareAndSwap(false, true) {
						if errors.Is(oerr, errChanged) {
							r.f.state.Store(stChanged)
							s.c.changed.Add(1)
							s.errs.Log("open", s.pathOf(r.f.open), oerr)
						} else {
							s.unreadable(r.f, oerr)
						}
					}
					settle(r)
					continue
				}
				if r.deferred.Load() {
					settle(r)
					continue
				}
				b := make([]byte, j.n)
				jp := &j
				inflightMu.Lock()
				inflight[jp] = started{r, time.Now()}
				inflightMu.Unlock()
				n, err := s.readAt(r.f, fh, b, j.off)
				inflightMu.Lock()
				delete(inflight, jp)
				inflightMu.Unlock()
				switch {
				case err != nil && !errors.Is(err, io.EOF):
					if r.deferred.CompareAndSwap(false, true) {
						g.stalls.Add(1)
						g.trouble("a read failed")
					}
				case n < j.n:
					r.short.Store(true)
				case !r.deferred.Load():
					s.counted(g, r, n)
					r.st.deliver(j.off, b[:n])
				}
				settle(r)
			}
		}()
	}
	wg.Wait()
	close(stopWatch)
	// The second pass: what stalled, once more, in disk order, one read at a
	// time with ordinary patience. A file that fails again is unreadable.
	diskOrder(deferred)
	for _, f := range deferred {
		if ctx.Err() != nil {
			return
		}
		s.readPatiently(ctx, g, f)
	}
}

// readPatiently reads one file start to end, one read at a time.
func (s *Scan) readPatiently(ctx context.Context, g *group, f *fileRec) {
	r := &reading{f: f, st: s.newStream(f)}
	s.activeAdd(r)
	defer s.activeDel(r)
	fh, err := s.openRead(f)
	if err != nil {
		if errors.Is(err, errChanged) {
			f.state.Store(stChanged)
			s.c.changed.Add(1)
			s.errs.Log("open", s.pathOf(f.open), err)
		} else {
			s.unreadable(f, err)
		}
		return
	}
	defer fh.Close()
	r.fh = fh
	for off := int64(0); off < f.m.size; {
		if ctx.Err() != nil {
			r.st.drop()
			return
		}
		n := int(min(int64(hddRead), f.m.size-off))
		b := make([]byte, n)
		k, err := s.readAt(f, fh, b, off)
		if err != nil && !errors.Is(err, io.EOF) {
			r.st.drop()
			s.unreadable(f, err)
			return
		}
		if k < n {
			r.short.Store(true)
			break
		}
		s.counted(g, r, k)
		r.st.deliver(off, b)
		off += int64(k)
	}
	s.finishRead(r)
}
