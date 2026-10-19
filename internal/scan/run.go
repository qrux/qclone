package scan

import (
	"context"
	"os"
	"runtime/debug"
	"sync"
	"time"
	"unsafe"

	"qclone/internal/errlog"
	"qclone/internal/exit"
	"qclone/internal/rate"
	"qclone/internal/status"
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
	debug.SetMemoryLimit(s.budget + minBeside)
	noMaterialize() // dataless files: not downloaded by reading (5.2.7); skipped anyway
	ctx, cancel := context.WithCancel(parent)
	s.cancel = cancel
	defer cancel()
	ctlDone := s.control()
	s.read(ctx)
	ctlDone()
	if h := s.opt.Hooks; h != nil && h.Panic {
		panic("a test hook's panic")
	}
	s.readEnd = time.Now()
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
				// Each ROOT walked to its end, then read in disk order.
				s.walkGroup(ctx, g, func(f *fileRec) { s.found(f, true) }, func(*root) {
					s.readHDD(ctx, g, g.files)
					g.files = nil
				})
				return
			}
			done := make(chan struct{})
			go func() {
				defer close(done)
				g.d.Run(ctx)
			}()
			// Reading starts while the walk goes on; the next ROOT's walk
			// waits until this one's files are all read.
			s.walkGroup(ctx, g, func(f *fileRec) {
				if s.found(f, false) {
					g.pending.Add(1)
					s.pushSSD(f)
				}
			}, func(*root) { s.idle(ctx, g) })
			g.d.Queue().Close()
			s.wait(done)
		}(g)
	}
	wg.Wait()
	s.walkDone.Store(s.allWalked())
}

// idle waits until every file pushed to g's dispatcher is done with.
func (s *Scan) idle(ctx context.Context, g *group) {
	for g.pending.Load() > 0 && ctx.Err() == nil && !s.abandoned.Load() {
		time.Sleep(10 * time.Millisecond)
	}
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
		s.applied()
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
			}, nil)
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
			// ROOT by ROOT, as in a full scan (5.6.1).
			byRoot := map[*root][]*fileRec{}
			for _, f := range g.files {
				if bySize[f.m.size] == 1 {
					f.state.Store(stUnique)
					s.c.bytesSkipped.Add(f.m.size)
					continue
				}
				byRoot[f.root] = append(byRoot[f.root], f)
			}
			if g.hdd {
				for _, r := range g.roots {
					for _, f := range byRoot[r] {
						if ctx.Err() != nil {
							return
						}
						s.lookExtents(f, s.pathOf(f.open))
					}
					s.readHDD(ctx, g, byRoot[r])
				}
				return
			}
			done := make(chan struct{})
			go func() {
				defer close(done)
				g.d.Run(ctx)
			}()
			for _, r := range g.roots {
				for _, f := range byRoot[r] {
					g.pending.Add(1)
					s.pushSSD(f)
				}
				s.idle(ctx, g)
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

// control marks stuck reads, measures split reads and steps the tuners of
// every SSD group's dispatcher every 20 ms, as copy mode's control loop does
// (5.7.2). It returns the function that stops it.
func (s *Scan) control() func() {
	quit := make(chan struct{})
	done := make(chan struct{})
	go func() {
		defer close(done)
		t := time.NewTicker(20 * time.Millisecond)
		defer t.Stop()
		var polled time.Time
		for {
			select {
			case <-quit:
				return
			case now := <-t.C:
				if now.Sub(polled) >= time.Second { // the disks' own counters (5.7.2)
					polled = now
					s.pollDisks(now)
					if r, ok := s.meter.Rate(now); ok {
						s.peak.See(r)
					}
				}
				for _, g := range s.groups {
					if g.d != nil {
						g.d.Tick(now, s.nearEnd(g, now))
					}
				}
				if h := s.opt.Hooks; h != nil && h.Tick != nil {
					h.Tick(s)
				}
			}
		}
	}()
	return func() {
		close(quit)
		<-done
	}
}

// nearEnd: under 10 s of reading left on g, too little to measure by.
func (s *Scan) nearEnd(g *group, now time.Time) bool {
	if !g.walked.Load() {
		return false
	}
	left := g.bytesFound.Load() - g.bytesRead.Load()
	r, ok := g.meter.Rate(now)
	return ok && float64(left) < r*10
}

// ready makes what the run and the display need, at the end of Prepare: the
// index, the meters, the dispatchers, the disks' watchers.
func (s *Scan) ready() {
	s.started = time.Now()
	s.meter = rate.New(s.started)
	s.active = map[*reading]struct{}{}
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
			g.watch = status.NewWatcher("source", g.src)
		}
	}
}

// ErrorFile creates the error file now and returns it (for
// debug.SetCrashOutput, when the user named one).
func (s *Scan) ErrorFile() (*os.File, error) { return s.errs.OpenNow() }
