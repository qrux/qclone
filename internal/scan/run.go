package scan

import (
	"context"
	"runtime/debug"
	"sync"
	"time"
	"unsafe"

	"qclone/internal/errlog"
	"qclone/internal/exit"
	"qclone/internal/rate"
)

// newErrLog is the scan's error file: copy mode's convention (5.18.1),
// created at the first error through createOutput, so it's checked against
// every tree again and never written through a symlink.
func newErrLog(s *Scan, path string) *errlog.Log {
	l := errlog.New(path, s.opt.Args, s.opt.Started)
	l.SetOpener(s.createOutput)
	return l
}

// Stop stops the scan cleanly (5.18.5-6): nothing more is read, reads in
// flight finish, and what was counted is written, marked partial. reason is
// "interrupt" or "memory"; the first reason given stays.
func (s *Scan) Stop(reason string) {
	if s.stopReason.CompareAndSwap(nil, reason) && s.cancel != nil {
		s.cancel()
	}
}

// Abandon is a second Ctrl-C: reads still in flight aren't waited for.
func (s *Scan) Abandon() { s.abandoned.Store(true) }

// stopped is why the scan stopped early, or "".
func (s *Scan) stopped() string {
	if r, ok := s.stopReason.Load().(string); ok {
		return r
	}
	return ""
}

const (
	fileRecBytes = int64(unsafe.Sizeof(fileRec{})) + 16
	pathRecBytes = int64(unsafe.Sizeof(pathRec{}))
	dirRecBytes  = int64(unsafe.Sizeof(dirRec{}))
)

// memNow is what the index and the tables take now (5.13): the budget less
// the hold is what they may take.
func (s *Scan) memNow() int64 {
	var m int64
	if s.idx != nil {
		m += s.idx.bytes.Load()
	}
	for _, x := range s.studyIdx {
		m += x.bytes.Load()
	}
	m += int64(s.ft.len()) * fileRecBytes
	s.pathsMu.Lock()
	m += int64(len(s.paths))*pathRecBytes + int64(len(s.dirs))*dirRecBytes
	s.pathsMu.Unlock()
	m += s.namesBytes.Load() + runsAdded.Load()*16 + s.setBytes.Load()
	return m
}

// checkMemory stops the scan at its budget (5.13.8): no spilling.
func (s *Scan) checkMemory() {
	m := s.memNow()
	for {
		p := s.memPeak.Load()
		if m <= p || s.memPeak.CompareAndSwap(p, m) {
			break
		}
	}
	if m > s.budget-s.hold && s.stopped() == "" {
		s.Stop("memory")
	}
}

// Result is how a scan went.
type Result struct {
	Code int // its exit status (5.20)
}

// Run reads every ROOT, counts, writes the dup log (or the mask-stats
// file), and shows the summary on the terminal. A Ctrl-C (Stop) or the
// memory budget ends it early, with everything written marked partial.
func (s *Scan) Run(parent context.Context) Result {
	s.started = time.Now()
	debug.SetMemoryLimit(s.budget + minBeside)
	noMaterialize() // dataless files: not downloaded by reading (5.2.7); skipped anyway
	ctx, cancel := context.WithCancel(parent)
	s.cancel = cancel
	defer cancel()
	switch s.opt.Mode {
	case Full:
		s.idx = newIndex()
	case Study:
		s.initStudy()
	}
	for _, g := range s.groups {
		g.meter = rate.New(s.started)
		if !g.hdd {
			s.newDispatcher(g)
		}
		if g.src != nil {
			if st, err := g.src.Stats(); err == nil {
				g.devFirst, g.haveFirst = st, true
			}
		}
	}
	disp := s.startDisplay()
	s.read(ctx)
	if h := s.opt.Hooks; h != nil && h.Panic {
		panic("a test hook's panic")
	}
	s.readEnd = time.Now()
	disp.stop()
	return s.finish()
}

// read runs every disk group at the same time, each reading its ROOTs one
// after another (5.6), and returns once all have stopped.
func (s *Scan) read(ctx context.Context) {
	if s.opt.Mode == FilesOnly {
		s.readFilesOnly(ctx)
		return
	}
	var wg sync.WaitGroup
	for _, g := range s.groups {
		wg.Add(1)
		go func(g *group) {
			defer wg.Done()
			if g.hdd {
				s.walkGroup(ctx, g, func(f *fileRec) { s.found(f, true) })
				s.readHDD(ctx, g, g.files)
				return
			}
			done := make(chan struct{})
			go func() {
				defer close(done)
				g.d.Run(ctx)
			}()
			s.walkGroup(ctx, g, func(f *fileRec) {
				if s.found(f, false) {
					s.pushSSD(f)
				}
			})
			g.d.Queue().Close()
			s.wait(done)
		}(g)
	}
	wg.Wait()
	s.walkDone.Store(s.allWalked())
}

// wait waits for readers, unless a second Ctrl-C said not to.
func (s *Scan) wait(done chan struct{}) {
	t := time.NewTicker(50 * time.Millisecond)
	defer t.Stop()
	for {
		select {
		case <-done:
			return
		case <-t.C:
			if s.abandoned.Load() {
				return
			}
		}
	}
}

// allWalked: each group's walk got to its end.
func (s *Scan) allWalked() bool {
	for _, g := range s.groups {
		if !g.walkComplete.Load() {
			return false
		}
	}
	return true
}

// found takes a file the walk found: an empty one is done at once (it isn't
// read), a spinning disk's waits for the walk's end. It says whether the
// file is to be read now.
func (s *Scan) found(f *fileRec, hdd bool) bool {
	if f.m.size == 0 {
		f.cid = emptyID
		f.state.Store(stDone)
		s.c.applied.Add(1)
		if s.opt.Mode == Study {
			s.studyEmpty()
		}
		return false
	}
	if hdd {
		f.group.files = append(f.group.files, f)
		return false
	}
	return true
}

// readFilesOnly walks everything first, then reads only the files whose size
// another file shares (5.12.2).
func (s *Scan) readFilesOnly(ctx context.Context) {
	var wg sync.WaitGroup
	for _, g := range s.groups {
		wg.Add(1)
		go func(g *group) {
			defer wg.Done()
			s.walkGroup(ctx, g, func(f *fileRec) {
				if f.m.size == 0 {
					s.found(f, false)
					return
				}
				g.files = append(g.files, f)
			})
		}(g)
	}
	wg.Wait()
	s.walkDone.Store(s.allWalked())
	if !s.walkDone.Load() {
		return // stopped during the walk: nothing read
	}
	bySize := map[int64]int{}
	for _, g := range s.groups {
		for _, f := range g.files {
			bySize[f.m.size]++
		}
	}
	for _, g := range s.groups {
		wg.Add(1)
		go func(g *group) {
			defer wg.Done()
			var todo []*fileRec
			for _, f := range g.files {
				if bySize[f.m.size] == 1 {
					f.state.Store(stUnique)
					s.c.bytesSkipped.Add(f.m.size)
					continue
				}
				todo = append(todo, f)
			}
			if g.hdd {
				for _, f := range todo {
					if ctx.Err() != nil {
						return
					}
					s.lookExtents(f, s.pathOf(f.open))
				}
				s.readHDD(ctx, g, todo)
				return
			}
			done := make(chan struct{})
			go func() {
				defer close(done)
				g.d.Run(ctx)
			}()
			for _, f := range todo {
				s.pushSSD(f)
			}
			g.d.Queue().Close()
			s.wait(done)
		}(g)
	}
	wg.Wait()
}

// code is the scan's exit status (5.20).
func (s *Scan) code() int {
	switch s.stopped() {
	case "interrupt":
		return exit.Stopped
	case "memory":
		return exit.Memory
	}
	if s.errs.Count() > 0 {
		return exit.Errors
	}
	return exit.OK
}

// LogPanic puts a panic's trace in the error file, which is kept.
func (s *Scan) LogPanic(err error) {
	s.errs.Log("panic", "qclone", err)
	s.errs.Close()
}
