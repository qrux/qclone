package scan

import (
	"context"
	"errors"
	"fmt"
	"io"
	"sync/atomic"
	"syscall"
	"time"

	"qclone/internal/dispatch"
)

// headDepth is how many reads ahead of its cursor a file's read is still
// near: always eligible, so every open file can always move forward (copy
// mode's ordered writer's constant, 5.7.3).
const headDepth = 4

// ssdFile is the scan's state for one file the dispatcher reads.
type ssdFile struct {
	reading
	refs   atomic.Int64
	gone   atomic.Bool // stopped, failed or dropped: nothing more of it
	reason atomic.Value
}

func ssdOf(d *dispatch.File) *ssdFile { return d.Data.(*ssdFile) }

// ssdCaller is what the dispatcher calls back for a scan (dispatch.Caller):
// the scan reads, holds and chunks; copy mode would write.
type ssdCaller struct {
	s *Scan
	g *group
}

func (c ssdCaller) Start(d *dispatch.File) []dispatch.Span {
	sf := ssdOf(d)
	sf.refs.Store(1) // the dispatcher's own reference, until its last region is handed out
	return []dispatch.Span{{Off: 0, Len: sf.f.m.size}}
}

func (c ssdCaller) Started(*dispatch.File) {}

func (c ssdCaller) Gone(d *dispatch.File) bool { return ssdOf(d).gone.Load() }

func (c ssdCaller) Ref(d *dispatch.File) { ssdOf(d).refs.Add(1) }

func (c ssdCaller) Release(d *dispatch.File) {
	sf := ssdOf(d)
	if sf.refs.Add(-1) != 0 {
		return
	}
	defer c.g.pending.Add(-1)
	s := c.s
	if sf.fh != nil {
		defer sf.fh.Close()
	}
	if sf.gone.Load() || sf.failed.Load() {
		sf.st.drop()
		return
	}
	s.finishRead(&sf.reading)
}

func (c ssdCaller) Abandon(d *dispatch.File) {
	sf := ssdOf(d)
	if sf.gone.CompareAndSwap(false, true) {
		sf.st.drop() // stopped part way: not reached
	}
}

func (c ssdCaller) Trouble(why string) { c.g.trouble(why) }

func (c ssdCaller) Open(d *dispatch.File) error {
	sf := ssdOf(d)
	sf.mu.Lock()
	defer sf.mu.Unlock()
	if sf.fh == nil && sf.openErr == nil {
		sf.fh, sf.openErr = c.s.openRead(sf.f)
	}
	return sf.openErr
}

func (c ssdCaller) ReadAt(d *dispatch.File, b []byte, off int64) (int, error) {
	sf := ssdOf(d)
	n, err := c.s.readAt(sf.f, sf.fh, b, off)
	c.g.d.CountRead(n)
	return n, err
}

// Read is one read of the dispatcher's (5.7.2): 3 attempts, 250 ms ×
// attempt apart, as copy mode; a read that still fails puts the disk in the
// problem state, and the file is unreadable, with no narrowing down, since
// the scan isn't rescuing data. What's read goes to the file's stream.
func (c ssdCaller) Read(ctx context.Context, j dispatch.Job, _ *[]byte, id int) (int, bool) {
	s, sf := c.s, ssdOf(j.F)
	if sf.gone.Load() {
		return 0, true
	}
	if err := c.Open(j.F); err != nil {
		if sf.gone.CompareAndSwap(false, true) {
			if errors.Is(err, errChanged) {
				sf.f.state.Store(stChanged)
				s.c.changed.Add(1)
				s.errs.Log("open", s.pathOf(sf.f.open), err)
			} else {
				s.unreadable(sf.f, err)
			}
		}
		return 0, true
	}
	if j.N == 0 {
		return 0, true
	}
	b := make([]byte, j.N) // its own buffer: the stream keeps it until its chunks are named
	var n int
	var err error
	for attempt := 1; ; attempt++ {
		n, err = c.ReadAt(j.F, b, j.Off)
		if n == j.N {
			err = nil
			break
		}
		if err == nil || errors.Is(err, io.EOF) {
			sf.short.Store(true) // shorter than the walk saw: changed
			err = nil
			break
		}
		if ctx.Err() != nil || attempt >= 3 {
			break
		}
		select {
		case <-time.After(time.Duration(attempt) * 250 * time.Millisecond):
		case <-ctx.Done():
		}
	}
	c.g.d.EndRead(id)
	if err != nil {
		if ctx.Err() == nil {
			c.g.trouble("a read failed")
			if sf.gone.CompareAndSwap(false, true) {
				sf.failed.Store(true)
				s.unreadable(sf.f, err)
			}
		}
		return 0, false
	}
	if sf.short.Load() {
		return n, true
	}
	c.g.bytesRead.Add(int64(n))
	s.c.bytesRead.Add(int64(n))
	c.g.meter.Add(int64(n), time.Now())
	sf.f.dp.AddDone(int64(n))
	sf.st.deliver(j.Off, b)
	return n, true
}

// addHeld counts bytes into (or out of) the hold; when room comes back, the
// dispatchers look again.
func (s *Scan) addHeld(n int64) {
	h := s.held.Add(n)
	for {
		p := s.holdPeak.Load()
		if h <= p || s.holdPeak.CompareAndSwap(p, h) {
			break
		}
	}
	if n < 0 {
		for _, g := range s.groups {
			if g.d != nil {
				g.d.Poke()
			}
		}
	}
}

// eligible is the hold's rule for a read of n bytes of r (5.7.3): a read
// near its file's cursor always goes; any other only while held bytes,
// reads in flight and this one leave room for every open file's near reads.
func (s *Scan) eligible(r *dispatch.Region, n int64) bool {
	off, ok := r.NextOff()
	if !ok {
		return true
	}
	sf := ssdOf(r.File())
	c := int64(dispatch.DefaultChunk)
	var inflight, open int64
	for _, g := range s.groups {
		if g.d != nil {
			c = g.d.Chunk()
			inflight += g.d.InFlight() * g.d.Chunk()
			open += int64(g.d.OpenFiles())
		}
	}
	if off < sf.st.Cursor()+headDepth*c {
		return true
	}
	return s.held.Load()+inflight+n <= s.hold-open*headDepth*c
}

// openCap is N, the most files the dispatcher opens at once in scan mode:
// min(1,024, H / (4 × the read size)), so the near reads of every open file
// fit in the hold, and fewer if the descriptor limit is lower (5.7.3).
func (s *Scan) openCap(g *group) (int, string) {
	c := g.d.Chunk()
	n := int(min(int64(dispatch.MaxOpenFiles), s.hold/(headDepth*c)))
	var lim syscall.Rlimit
	if syscall.Getrlimit(syscall.RLIMIT_NOFILE, &lim) == nil && lim.Cur < uint64(n+64) {
		n = max(1, int(lim.Cur)-64)
		return n, fmt.Sprintf("lowered to %d by the open-files limit (%d)", n, lim.Cur)
	}
	return max(1, n), ""
}

// newDispatcher makes an SSD group's dispatcher, with copy mode's constants
// and defaults, the hold's eligibility, and the open-files cap.
func (s *Scan) newDispatcher(g *group) {
	var most int64
	if g.src != nil {
		most = g.src.Info().MaxRead
	}
	o := dispatch.Options{
		Readers: s.opt.Readers, Tuner: s.opt.Tuner, SlowLane: s.opt.SlowLane, SlowFixed: s.opt.SlowFixed,
		Queue: s.opt.Queue, NoLanes: s.opt.NoLanes, Chunk: s.opt.Chunk, MaxRead: most, Fixed: s.opt.Fixed,
		Window: dispatch.HashWindow, Eligible: s.eligible,
	}
	if g.src != nil {
		o.SourceStats = g.src.Stats
	}
	g.d = dispatch.New(ssdCaller{s, g}, nil, o, time.Now())
	g.openCap, g.capWhy = s.openCap(g)
	g.d.SetMaxOpen(g.openCap)
}

// pushSSD queues a file for its group's dispatcher.
func (s *Scan) pushSSD(f *fileRec) {
	sf := &ssdFile{reading: reading{f: f, st: s.newStream(f)}}
	f.dp = &dispatch.File{Size: f.m.size, Key: f.hashKey, Seq: f.key, Data: sf}
	f.group.d.Queue().Push(f.dp)
}
