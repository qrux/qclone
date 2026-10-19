// Package dispatch is qclone's SSD read dispatcher, shared by copy mode and
// the scan (spec qclone-v7.3 5.2.10, 5.7): it decides which read goes out
// next, and leaves what's done with the bytes to its caller (copy mode writes
// them; the scan chunks them).
//
// Files come from a queue the caller fills (in hash order, among the next
// 1,024 found, or in the order found). Each is cut into regions (32 MiB),
// each judged on its own: unknown until a read of it comes back, then fresh
// while its reads take less than StuckAfter (50 ms), or slow, and
// quarantined, once one doesn't. A read is one command to the drive (the
// chunk is the largest read the disk takes at once), so reads in flight
// count what the drive counts, and never exceed the queue length Q, measured
// at the start (calibrate.go): nothing waits in macOS's queue, where a fresh
// read would sit behind slow ones and be judged by the wait. Slow files are
// quarantined: only R of them at a time (the slow lane, R measured, at most
// Q - 8), fewest bytes left first, get reads, one each; the rest are paused.
// The other slots explore: W flying reads of fresh regions (W tuned); when
// there's no fresh work, tries of unknown regions, breadth first; and with
// nothing to try, probes, which read slow regions again, stalest verdict
// first. 8 slots (the reserve) are never the slow lane's, and once slow work
// fills the queue, probes still come first on 8, so probing never stops.
package dispatch

import (
	"context"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"qclone/internal/devstat"
	"qclone/internal/tuner"
)

// HashWindow is how many found files hash order chooses among.
const HashWindow = 1024

const (
	defaultStuckAfter = 50 * time.Millisecond
	DefaultChunk      = 256 << 10
	DefaultRegion     = 32 << 20
	defaultQueue      = 32                     // a SATA drive's command queue, when nothing better is known
	MaxQueue          = 256                    // workers in the pool
	probeReserve      = 8                      // slots kept for probing (half a queue of 16 or less): R is at most Q - 8
	MaxOpenFiles      = 1024                   // files open at once: explored, paused, or being read
	DispatchTick      = 20 * time.Millisecond  // the dispatcher looks again at least this often
	starvedAfter      = 100 * time.Millisecond // a lane short of work this long: nothing to measure
	DefaultStallLine  = 500 * time.Millisecond // a read this slow means its disk has a problem
)

// Lanes a read can go out in.
const (
	LaneFly   = iota // a fresh region's chunk: one of W
	LaneSlow         // a slow region's chunk: counted as stuck from the start
	LaneTry          // the first read of an unknown region
	LaneProbe        // a slow region read again, to see whether it's still slow
	nLanes
)

// Span is a stretch of a file: Len bytes from Off.
type Span struct{ Off, Len int64 }

// File is one file as the dispatcher sees it. The caller makes it, puts its
// own state in Data, and pushes it on the queue.
type File struct {
	Size     int64
	Key, Seq uint64 // the queue's order: path hash (or seq), then the order found
	Data     interface{}

	done        atomic.Int64 // bytes the caller has finished with (AddDone)
	reads       atomic.Int64 // reads of it in flight now
	flying      atomic.Int64 // of those, flying reads (fresh regions)
	slowOut     atomic.Int64 // of those, slow-lane reads
	inLane      atomic.Bool  // it holds one of the slow lane's R places
	probing     atomic.Int64 // probes of it in flight now (at most one)
	everSlow    atomic.Bool  // a read of it has been slow
	regions     []*Region    // set before the file is listed as active, then never changed
	regionsLeft int          // regions still with chunks to hand out (the dispatcher's own count)
}

// AddDone counts n more of f's bytes finished, for the slow lane's "fewest
// bytes left" (copy mode: written; the scan: read).
func (f *File) AddDone(n int64) { f.done.Add(n) }

// Done is how many of f's bytes are finished.
func (f *File) Done() int64 { return f.done.Load() }

// Reading: a read of f is in flight now.
func (f *File) Reading() bool { return f.reads.Load() > 0 }

// InSlowLane: f holds one of the slow lane's places.
func (f *File) InSlowLane() bool { return f.inLane.Load() }

// Recovered: f has had slow reads, isn't quarantined, and a fresh region of
// it is being read.
func (f *File) Recovered() bool {
	return !f.Quarantined() && f.everSlow.Load() && f.flying.Load() > 0
}

// Regions are f's regions, in offset order (set once the dispatcher starts
// it).
func (f *File) Regions() []*Region { return f.regions }

// Quarantined: f is paused. Nothing fresh is left in it, some of it is slow
// (stuck reads out, or slow regions waiting), and it doesn't hold a place in
// the slow lane, so it gets no reads.
func (f *File) Quarantined() bool {
	if f.inLane.Load() {
		return false
	}
	slow := false
	for _, r := range f.regions {
		left := r.left.Load() > 0
		switch {
		case r.slow() && (left || r.stuck.Load() > 0):
			slow = true
		case left:
			return false // fresh or untried work left
		}
	}
	return slow
}

// Region is a stretch of a file, at most RegionSize long, that the
// dispatcher hands out chunk by chunk and judges on its own: unknown until a
// read of it has finished, then fresh while its reads come back fast, or slow
// (quarantined) once one doesn't. Data written together sits together and
// ages together, so one read is a good guess for the rest of a region, while
// a big file can hold old and fresh stretches side by side.
type Region struct {
	f        *File
	todo     []Span       // what's left to hand out
	zero     bool         // nothing to read, but one empty job must still go, so the file is opened and finished
	rank     int          // its place in the file's breadth-first descent: 0 is its start, then its middle, its quarters, ...
	left     atomic.Int64 // bytes not yet handed out (todo's total, for readers other than the dispatcher)
	inflight atomic.Int64
	stuck    atomic.Int64 // reads of it in flight now that count as stuck
	lastSlow atomic.Bool  // its last finished read took longer than StuckAfter
	proven   atomic.Bool  // a read of it has finished
	judged   atomic.Int64 // when its last read finished (nanos from start + 1): the verdict's age
}

// File is the file r belongs to.
func (r *Region) File() *File { return r.f }

// Exhausted: everything in r has been handed out.
func (r *Region) Exhausted() bool { return !r.zero && len(r.todo) == 0 }

// Left is how many of r's bytes haven't been handed out.
func (r *Region) Left() int64 { return r.left.Load() }

// Inflight is how many reads of r are out now.
func (r *Region) Inflight() int64 { return r.inflight.Load() }

// NextOff is where r's next read starts (the dispatcher's own; callers ask
// from the dispatcher's goroutine, through its hooks).
func (r *Region) NextOff() (int64, bool) {
	if len(r.todo) == 0 {
		return 0, false
	}
	return r.todo[0].Off, true
}

// NextLen is how long r's next read would be with chunk c.
func (r *Region) NextLen(c int64) int64 {
	if len(r.todo) == 0 {
		return 0
	}
	return min(c, r.todo[0].Len)
}

func (r *Region) next(chunk int64) Job {
	if r.zero {
		r.zero = false
		return Job{F: r.f, R: r}
	}
	g := &r.todo[0]
	n := min(chunk, g.Len)
	j := Job{F: r.f, R: r, Off: g.Off, N: int(n)}
	g.Off += n
	g.Len -= n
	if g.Len == 0 {
		r.todo = r.todo[1:]
	}
	return j
}

func total(s []Span) int64 {
	var n int64
	for _, g := range s {
		n += g.Len
	}
	return n
}

// slow: a read of it is stuck now, or its last one took too long.
func (r *Region) slow() bool { return r.stuck.Load() > 0 || r.lastSlow.Load() }

// Fresh: r has work left, and its reads come back fast.
func (r *Region) Fresh() bool { return freshRegion(r) }

// Slow: r has work left, and its reads are slow.
func (r *Region) Slow() bool { return slowRegion(r) }

func slowRegion(r *Region) bool  { return !r.Exhausted() && r.slow() }
func freshRegion(r *Region) bool { return !r.Exhausted() && r.proven.Load() && !r.slow() }

// untried: no read of it has come back, and none is out now.
func untried(r *Region) bool {
	return !r.Exhausted() && !r.proven.Load() && r.inflight.Load() == 0 && r.stuck.Load() == 0
}

// Job is one read: N bytes of F at Off, in a lane. N is 0 for the one empty
// job of a file with nothing to read.
type Job struct {
	F    *File
	R    *Region
	Off  int64
	N    int
	Lane int
}

// Caller is what the dispatcher needs from whoever uses it.
type Caller interface {
	// Start readies f when the dispatcher takes it from the queue, and
	// returns what's left of it to read, in offset order. Nothing left:
	// one empty job still goes out, so f is opened and finished.
	Start(f *File) []Span
	// Started: f's regions are set (File.Regions); it's now in flight.
	Started(f *File)
	// Gone: f failed or was stopped: nothing more of it is handed out.
	Gone(f *File) bool
	// Ref: one more reference to f (a read of it goes out). Release: one
	// ends (a read finished, or the dispatcher handed out the last of it).
	// The first reference is the dispatcher's own, from Start.
	Ref(f *File)
	Release(f *File)
	// Abandon: the dispatcher stops with f not all handed out (the run was
	// stopped); its own reference is released right after.
	Abandon(f *File)
	// Read does job j for worker id: reads it (with the caller's retries)
	// and does what the caller does with the bytes. It calls EndRead(id)
	// once the reading itself is over, before anything slower. clean is
	// false when it ran into unreadable sectors, so the tuners learn
	// nothing from it.
	Read(ctx context.Context, j Job, buf *[]byte, id int) (n int, clean bool)
	// Open opens f for reading (measuring the queue reads files the
	// dispatcher has started, before any job); ReadAt reads it.
	Open(f *File) error
	ReadAt(f *File, b []byte, off int64) (int, error)
	// Trouble: a read took longer than the stall line.
	Trouble(why string)
}

// Ahead is optional: what copy mode's ordered writer needs next goes ahead
// of every lane (head), and the rest is read only while room says so.
type Ahead interface {
	Ahead(chunk, inflight int64) (head *Region, room bool)
}

// Options configure a dispatcher.
type Options struct {
	Readers    int           // flying reads at the start (W)
	Tuner      tuner.Config  // for W; Tuner.MaxReaders is an optional limit
	SlowLane   int           // R at the start; R is measured unless SlowFixed
	SlowFixed  bool          // keep R at SlowLane (0: no slow lane)
	Queue      int           // Q, the most reads in flight; 0: measured at the start, else 32
	NoLanes    bool          // read every region alike, in order, Readers at a time (rclone's way, to compare)
	StuckAfter time.Duration // a read in flight this long is slow (0: 50 ms)
	StallLine  time.Duration // a read this slow is Trouble (0: 500 ms)
	Chunk      int           // bytes per read (0: MaxRead, at most 256 KiB)
	MaxRead    int64         // the largest read the source disks take in one command (0: not known)
	RegionSize int64         // 0: 32 MiB
	Fixed      bool          // never change W or R
	Window     int           // the queue's window: HashWindow for hash order, else 1
	MaxOpen    int           // files open at once (0: 1,024)

	// Eligible is optional: a read of r that isn't eligible isn't handed out
	// (the scan's hold, 5.7.3). Every lane's choice skips such regions.
	Eligible func(r *Region, n int64) bool

	// SourceStats is the source disk's own counters (nil: none, or more than
	// one disk), for measuring whether reads are being split.
	SourceStats func() (devstat.Stats, error)

	slowTunerConfig *tuner.Config // tests only
}

// Dispatcher hands out reads.
type Dispatcher struct {
	opt    Options
	c      Caller
	ahead  Ahead
	start  time.Time
	closed atomic.Bool

	tuner      *tuner.Tuner // W
	slowTuner  *tuner.Tuner // R; nil when there's no slow lane or it's fixed
	gate       *gate
	stuckAfter time.Duration
	stallLine  time.Duration
	queue      atomic.Int64 // Q
	queueHow   atomic.Value // string
	flying     atomic.Int64 // W
	slowLane   atomic.Int64 // R
	slowOn     atomic.Bool  // the slow tuner is in use (Q leaves room for a slow lane)
	inLane     [nLanes]atomic.Int64
	stuck      atomic.Int64 // reads in flight now that count as stuck
	reading    atomic.Int64 // reads in flight now
	peakStuck  atomic.Int64
	quarantine atomic.Int64 // slow regions with chunks waiting
	filling    atomic.Bool  // everything explored and nothing fresh: slow work fills the queue, probes first on the reserve
	chunk      atomic.Int64 // bytes per read now: Options.Chunk, the disk's largest read, or measured (measureSplit)
	chunkHow   atomic.Value // string: where the chunk size came from
	readCalls  atomic.Int64 // reads of the source made (every ReadAt counted), and their bytes,
	readCallB  atomic.Int64 // for measureSplit to set against the disk's own counts
	split      splitSample  // measureSplit's last sample (Tick's own)
	probed     atomic.Int64 // probes finished
	probeFresh atomic.Int64 // of those, the ones that came back fresh
	sweepFrom  atomic.Int64 // when the probes' current pass began (nanos from start + 1); 0: no probe yet
	sweeps     atomic.Int64 // passes finished
	sweepDone  atomic.Int64 // slow regions judged again this pass
	sweepOf    atomic.Int64 // slow regions in all
	flyShort   atomic.Int64 // since when W couldn't be filled for lack of fresh work (nanos from start + 1); 0: it could
	slowShort  atomic.Int64 // since when R wasn't in force or couldn't be filled; 0: it was
	ineligible atomic.Int64 // reads not handed out, or not yet, for want of eligibility (Options.Eligible)
	nudge      chan struct{}
	seq        atomic.Uint64

	q         Queue
	want      chan chan Job // a worker through the gate asks for a chunk
	quit      chan struct{} // closed when the dispatcher has nothing more
	workers   []slot
	rr        int     // the dispatcher's round-robin position
	lane      []*File // the files holding the slow lane's places (the dispatcher's own)
	filesOpen int     // files with regions still to hand out (the dispatcher's own count)
	openNow   atomic.Int64
	wg        sync.WaitGroup
}

// slot is one worker's read in flight, as the control loop sees it.
type slot struct {
	mu    sync.Mutex
	r     *Region
	start time.Duration // from the run's start; < 0 when not reading
	lane  int           // the lane the read went out in
	stuck bool          // counted in Dispatcher.stuck and r.stuck now
	was   bool          // counted as stuck at some point: not a flying read
}

// New prepares a dispatcher. ahead may be nil.
func New(c Caller, ahead Ahead, opt Options, start time.Time) *Dispatcher {
	if opt.Tuner.MaxReaders < 1 {
		opt.Tuner = tuner.DefaultConfig()
	}
	if opt.RegionSize <= 0 {
		opt.RegionSize = DefaultRegion
	}
	if opt.Queue > MaxQueue {
		opt.Queue = MaxQueue
	}
	if opt.SlowLane < 0 {
		opt.SlowLane = 0
	}
	if opt.MaxOpen <= 0 {
		opt.MaxOpen = MaxOpenFiles
	}
	d := &Dispatcher{
		opt:        opt,
		c:          c,
		ahead:      ahead,
		start:      start,
		tuner:      tuner.New(opt.Tuner, opt.Readers, opt.Fixed),
		stuckAfter: opt.StuckAfter,
		stallLine:  opt.StallLine,
		nudge:      make(chan struct{}, 1),
		want:       make(chan chan Job),
		quit:       make(chan struct{}),
	}
	if d.stuckAfter <= 0 {
		d.stuckAfter = defaultStuckAfter
	}
	if d.stallLine <= 0 {
		d.stallLine = DefaultStallLine
	}
	d.workers = make([]slot, MaxQueue)
	for i := range d.workers {
		d.workers[i].start = -1
	}
	d.gate = newGate(0)
	if !opt.NoLanes && !opt.Fixed && !opt.SlowFixed {
		s := opt.SlowLane
		if s < 1 {
			s = 4
		}
		cfg := SlowTunerConfig(MaxQueue)
		if opt.slowTunerConfig != nil {
			cfg = *opt.slowTunerConfig
		}
		d.slowTuner = tuner.New(cfg, s, false)
	}
	switch {
	case opt.NoLanes:
		d.SetQueue(d.tuner.Readers(), "set")
	case opt.Queue > 0:
		d.SetQueue(opt.Queue, "set")
	default:
		d.SetQueue(defaultQueue, "default") // until measured
	}
	d.q.init(opt.Window)
	switch {
	case opt.Chunk > 0:
		d.chunk.Store(int64(opt.Chunk))
		d.chunkHow.Store("set")
	default:
		c, how := commandChunk(opt.MaxRead)
		d.chunk.Store(int64(c))
		d.chunkHow.Store(how)
	}
	return d
}

// Queue is the files waiting: the caller pushes, and closes it when the walk
// ends.
func (d *Dispatcher) Queue() *Queue { return &d.q }

// Chunk is the bytes per read now.
func (d *Dispatcher) Chunk() int64 { return d.chunk.Load() }

// Since is how long the dispatcher has run, on the monotonic clock.
func (d *Dispatcher) Since(t time.Time) time.Duration { return t.Sub(d.start) }

// commandChunk is the chunk size when none is set: the largest read the
// source disks take in one command, so each read is one command and Q counts
// what the drive counts. (On a bridge that takes 64 KiB, a 256 KiB read is
// four commands, so 32 reads would be 128 commands for a drive that holds 32;
// the rest wait in macOS, and a fresh read waiting behind slow ones takes as
// long as they do.) At most 256 KiB, in whole 4 KiB, and at least 16 KiB.
func commandChunk(most int64) (int, string) {
	if most <= 0 {
		return DefaultChunk, "default"
	}
	return int(min(max(most&^(4<<10-1), 16<<10), DefaultChunk)), "disk"
}

// splitSample is the counters measureSplit compares, at one moment.
type splitSample struct {
	at           time.Time
	disk         devstat.Stats
	calls, bytes int64
}

const (
	splitWindow = 2 * time.Second // what measureSplit measures over
	splitReads  = 16              // the fewest reads that make a measurement
)

// CountRead counts one read of the source, of n bytes, for measureSplit.
// The caller counts every read it makes (salvage's too).
func (d *Dispatcher) CountRead(n int) {
	d.readCalls.Add(1)
	d.readCallB.Add(int64(n))
}

// measureSplit checks, from the source disk's own counters, that each read is
// one command, for when the disk doesn't publish its limit (commandChunk
// found none, or one larger than what something below actually sends). Over
// each window: if the disk counted half again as many read ops as were made,
// and as many bytes give or take a fifth (so the traffic is ours), the reads
// are being cut up, and the chunk shrinks to the size of the ops: the largest
// power of two at most 1.25 times their average, at least 16 KiB. It only
// shrinks, and leaves a chunk set by --chunk alone.
func (d *Dispatcher) measureSplit(now time.Time) {
	if d.opt.SourceStats == nil || d.chunkHow.Load() == "set" {
		return
	}
	if !d.split.at.IsZero() && now.Sub(d.split.at) < splitWindow {
		return
	}
	st, err := d.opt.SourceStats()
	if err != nil {
		return
	}
	prev := d.split
	d.split = splitSample{at: now, disk: st, calls: d.readCalls.Load(), bytes: d.readCallB.Load()}
	if prev.at.IsZero() || st.ReadOps < prev.disk.ReadOps || st.ReadBytes < prev.disk.ReadBytes {
		return
	}
	n, b := d.split.calls-prev.calls, d.split.bytes-prev.bytes
	ops, db := int64(st.ReadOps-prev.disk.ReadOps), int64(st.ReadBytes-prev.disk.ReadBytes)
	if n < splitReads || ops < n*3/2 || b <= 0 || db < b*4/5 || db > b*5/4 {
		return
	}
	size := int64(16 << 10)
	for size*2 <= db*5/4/ops {
		size *= 2
	}
	if size < d.chunk.Load() {
		d.chunk.Store(size)
		d.chunkHow.Store("measured")
	}
}

// Run hands out reads to a pool of workers until the queue is closed and
// empty, or ctx is done, and returns when every worker has stopped.
func (d *Dispatcher) Run(ctx context.Context) {
	go func() {
		<-ctx.Done()
		d.q.Close()
		d.gate.openAll()
	}()
	go d.dispatch(ctx)
	for i := range d.workers {
		d.wg.Add(1)
		go func(id int) {
			defer d.wg.Done()
			d.worker(ctx, id)
		}(i)
	}
	d.wg.Wait()
}

func (d *Dispatcher) startFile(f *File) []*Region {
	todo := d.c.Start(f)
	var rs []*Region
	if total(todo) == 0 {
		rs = []*Region{{f: f, zero: true}}
	} else {
		size := d.opt.RegionSize
		byIndex := map[int64]*Region{}
		for _, g := range todo {
			for off, end := g.Off, g.Off+g.Len; off < end; {
				i := off / size
				stop := min((i+1)*size, end)
				r := byIndex[i]
				if r == nil {
					r = &Region{f: f}
					byIndex[i] = r
					rs = append(rs, r) // in offset order: todo is sorted
				}
				r.todo = append(r.todo, Span{off, stop - off})
				off = stop
			}
		}
		for k, pos := range breadthFirst(len(rs)) {
			rs[pos].rank = k
		}
		for _, r := range rs {
			r.left.Store(total(r.todo))
		}
	}
	f.regionsLeft = len(rs)
	d.filesOpen++
	d.openNow.Store(int64(d.filesOpen))
	f.regions = rs
	d.c.Started(f)
	return rs
}

// breadthFirst lists 0..n-1 in a breadth-first descent: the start, then the
// middle, then the quarters, and so on, so the first few tries sample a whole
// file before any part of it is looked at closely.
func breadthFirst(n int) []int {
	if n == 0 {
		return nil
	}
	order := []int{0}
	seen := make([]bool, n)
	seen[0] = true
	queue := [][2]int{{0, n}}
	for len(queue) > 0 {
		lo, hi := queue[0][0], queue[0][1]
		queue = queue[1:]
		if hi-lo < 2 {
			continue
		}
		mid := (lo + hi) / 2
		if !seen[mid] {
			seen[mid] = true
			order = append(order, mid)
		}
		queue = append(queue, [2]int{lo, mid}, [2]int{mid, hi})
	}
	return order
}

// dispatch hands each worker that asks the chunk pick chooses at that moment.
func (d *Dispatcher) dispatch(ctx context.Context) {
	var open []*Region
	var waiting []chan Job
	walkDone := false
	defer func() {
		released := map[*File]bool{}
		for _, r := range open {
			if !released[r.f] {
				released[r.f] = true
				d.c.Abandon(r.f)
				d.c.Release(r.f)
			}
		}
		d.closed.Store(true)
		close(d.quit)
		for _, c := range waiting {
			close(c)
		}
	}()
	if d.queueHow.Load() == "default" {
		d.measureQueue(ctx, &open, &walkDone)
	}
	t := time.NewTimer(DispatchTick)
	defer t.Stop()
	var noted time.Time
	for {
		if ctx.Err() != nil {
			return
		}
		for len(waiting) > 0 {
			j, ok := d.pick(&open, &walkDone)
			if !ok {
				break
			}
			waiting[0] <- j
			waiting = waiting[1:]
		}
		if now := time.Now(); now.Sub(noted) >= DispatchTick/2 {
			noted = now
			d.note(open)
		}
		if walkDone && len(open) == 0 {
			return
		}
		t.Reset(DispatchTick)
		select {
		case <-ctx.Done():
		case r := <-d.want:
			waiting = append(waiting, r)
		case <-d.q.kick:
		case <-d.nudge:
		case <-t.C:
		}
	}
}

// Done: the dispatcher has handed out everything it will.
func (d *Dispatcher) Done() bool { return d.closed.Load() }

// eligible applies Options.Eligible to r's next read.
func (d *Dispatcher) eligible(r *Region) bool {
	if d.opt.Eligible == nil || r.zero {
		return true
	}
	if d.opt.Eligible(r, r.NextLen(d.chunk.Load())) {
		return true
	}
	d.ineligible.Add(1)
	return false
}

// and narrows a lane's test to regions whose next read is eligible.
func (d *Dispatcher) and(ok func(*Region) bool) func(*Region) bool {
	if d.opt.Eligible == nil {
		return ok
	}
	return func(r *Region) bool { return ok(r) && d.eligible(r) }
}

// pick chooses the next chunk for a worker that's ready, within Q reads in
// flight, in this order:
//
//  1. The slow lane: while fewer than R slow reads are out, the next slow
//     chunk of a file in the lane (laneRegion). These R slots are kept for
//     slow work whenever there is any.
//  2. Flying reads: while fewer than W are out, a fresh region's next chunk.
//     While fresh work waits, nothing else goes out ahead of it.
//  3. With no fresh work: a try, the first read of a region nobody has read
//     yet, breadth first (nextTry).
//  4. With nothing to try: a probe, a slow region read again to see whether
//     it's still slow, stalest verdict first (nextProbe); at most the
//     reserve's 8 at once. Once slow work fills the queue, probes come
//     before it.
//
// Flying reads, tries and probes share the Q - R slots the slow lane doesn't
// keep (all Q when there's no slow work), and those slots stay theirs while
// anything is left to explore, even when there's nothing to try this moment. A
// try that turns out slow keeps its slot until its read is done; its file then
// waits in quarantine. Once the whole source has been explored and nothing is
// fresh, slow work fills the queue, but probes come first on the reserve's 8
// slots, so probing never stops: a verdict is one read at one moment, and a
// region judged slow may read fast now. With no slow lane (R = 0), slow work
// fills the queue that way whenever there's nothing else to do.
func (d *Dispatcher) pick(open *[]*Region, walkDone *bool) (Job, bool) {
	inFly, inSlow, inTry, inProbe := d.inLane[LaneFly].Load(), d.inLane[LaneSlow].Load(), d.inLane[LaneTry].Load(), d.inLane[LaneProbe].Load()
	q := d.queue.Load()
	if inFly+inSlow+inTry+inProbe >= q {
		return Job{}, false
	}
	if d.opt.NoLanes {
		return d.pickInOrder(open, walkDone)
	}
	if a := d.ahead; a != nil {
		// Destination order wins: the writer's next bytes go ahead of every
		// lane, and the rest is read ahead only while the buffer has room.
		c := d.chunk.Load()
		h, room := a.Ahead(c, (inFly+inSlow+inTry+inProbe)*c)
		if h != nil {
			return d.take(open, h, laneOf(h)), true
		}
		if !room {
			return Job{}, false
		}
	}
	r, keep := d.slowLane.Load(), Reserve(q)
	fresh := d.choose(*open, d.and(freshRegion))
	fill := false
	if fresh == nil && inFly == 0 && inTry == 0 {
		untriedLeft := d.choose(*open, untried) != nil
		explorable := untriedLeft || !*walkDone                           // more to look at, now or later
		now := untriedLeft || (!*walkDone && d.filesOpen < d.opt.MaxOpen) // more to look at now
		fill = !explorable || r == 0 && !now
	}
	d.filling.Store(fill)
	slots := r // the slow lane's
	if fill {
		// The reserve's slots go to probes first. What they can't use
		// (nothing left to probe that hasn't a read out) slow work may
		// have, so no slot sits idle at the end of a run; a probe that
		// turns up waits only for the next read to finish.
		if inProbe < keep {
			if p := d.nextProbe(*open); p != nil {
				return d.take(open, p, LaneProbe), true
			}
		}
		slots = q - inProbe
	}
	if inSlow < slots {
		if s := d.laneRegion(*open, slots); s != nil {
			return d.take(open, s, LaneSlow), true
		}
	}
	room := q
	if fill || d.choose(*open, slowRegion) != nil {
		room = q - slots
	}
	if inFly+inTry+inProbe >= room {
		return Job{}, false
	}
	if fresh != nil {
		if inFly < d.flying.Load() {
			return d.take(open, fresh, LaneFly), true
		}
		return Job{}, false
	}
	if t := d.nextTry(open, walkDone); t != nil {
		return d.take(open, t, LaneTry), true
	}
	if inProbe < keep {
		if p := d.nextProbe(*open); p != nil {
			return d.take(open, p, LaneProbe), true
		}
	}
	return Job{}, false
}

// laneOf is the lane a read of r counts in when it goes out ahead of the
// lanes (the ordered writer's next region).
func laneOf(r *Region) int {
	switch {
	case freshRegion(r):
		return LaneFly
	case slowRegion(r):
		return LaneSlow
	}
	return LaneTry
}

// Reserve is how many of q slots the slow lane never gets, and probes come
// first on once slow work fills the queue: probeReserve, or half a queue of
// 16 or less, so a short queue still has a slow lane.
func Reserve(q int64) int64 { return min(probeReserve, q/2) }

// nextProbe picks a slow region to read again: the one whose verdict is
// oldest, with no read of it out now, in a file with no other probe out. A
// probe is judged like any read, so a region found slow while the drive was
// busy, or that reads fast now, turns fresh. Its bytes are used like every
// read's, so probing costs no bytes.
func (d *Dispatcher) nextProbe(open []*Region) *Region {
	var best *Region
	for _, r := range open {
		if r.inflight.Load() == 0 && r.f.probing.Load() == 0 && slowRegion(r) && (best == nil || r.judged.Load() < best.judged.Load()) && d.eligible(r) {
			best = r
		}
	}
	return best
}

// laneRegion picks the slow lane's next read. The lane holds up to R slow
// files, chosen by fewest bytes left, and each keeps its place until it has
// no slow work left, so files get finished rather than all read a little.
// Every other slow file is paused. Each file in the lane gets one read at a
// time; only when fewer than R files have slow work does one get more, so the
// lane stays full to the end.
func (d *Dispatcher) laneRegion(open []*Region, r int64) *Region {
	keep := d.lane[:0]
	for _, f := range d.lane {
		if slowWork(f) {
			keep = append(keep, f)
		} else {
			f.inLane.Store(false)
		}
	}
	d.lane = keep
	if int64(len(d.lane)) > r { // the lane shrank (R measured lower, or filling ended): keep the files nearest done
		sort.SliceStable(d.lane, func(i, j int) bool { return bytesLeft(d.lane[i]) < bytesLeft(d.lane[j]) })
		for _, f := range d.lane[r:] {
			f.inLane.Store(false)
		}
		d.lane = d.lane[:r]
	}
	for int64(len(d.lane)) < r {
		var best *File
		for _, g := range open {
			if f := g.f; !f.inLane.Load() && slowRegion(g) && (best == nil || bytesLeft(f) < bytesLeft(best)) {
				best = f
			}
		}
		if best == nil {
			break
		}
		best.inLane.Store(true)
		d.lane = append(d.lane, best)
	}
	for _, f := range d.lane {
		if f.slowOut.Load() == 0 {
			if g := d.slowChunk(f); g != nil {
				return g
			}
		}
	}
	if int64(len(d.lane)) < r {
		for _, f := range d.lane {
			if g := d.slowChunk(f); g != nil {
				return g
			}
		}
	}
	return nil
}

// slowChunk returns a region of f with slow work to hand out, or nil.
func (d *Dispatcher) slowChunk(f *File) *Region {
	for _, g := range f.regions {
		if slowRegion(g) && d.eligible(g) {
			return g
		}
	}
	return nil
}

func slowWork(f *File) bool {
	for _, g := range f.regions {
		if slowRegion(g) {
			return true
		}
	}
	return false
}

// bytesLeft is how much of f is still to be done.
func bytesLeft(f *File) int64 { return f.Size - f.done.Load() }

// nextTry picks a region nobody has read yet, breadth first across files and
// within them: every open file's first region, then a new file's, then the
// next level down in the open files (their middles, then their quarters, ...).
// A region gets one try at a time. New files open while fewer than MaxOpen
// are open.
func (d *Dispatcher) nextTry(open *[]*Region, walkDone *bool) *Region {
	var best *Region
	for _, r := range *open {
		if untried(r) && (best == nil || r.rank < best.rank) && d.eligible(r) {
			best = r
			if r.rank == 0 {
				break
			}
		}
	}
	if (best == nil || best.rank > 0) && !*walkDone && d.filesOpen < d.opt.MaxOpen {
		f, done := d.q.TryPop(time.Now())
		if f != nil {
			rs := d.startFile(f)
			*open = append(*open, rs...)
			if d.eligible(rs[0]) {
				return rs[0]
			}
			return best
		}
		*walkDone = done
	}
	return best
}

// pickInOrder reads the way rclone does, to compare: up to W files at once,
// each read one chunk at a time from start to end, in the walk's order.
func (d *Dispatcher) pickInOrder(open *[]*Region, walkDone *bool) (Job, bool) {
	busy := map[*File]bool{}
	for _, r := range *open {
		if busy[r.f] {
			continue
		}
		busy[r.f] = true
		if r.inflight.Load() == 0 && !r.Exhausted() && d.eligible(r) {
			return d.take(open, r, LaneFly), true
		}
	}
	if !*walkDone && d.filesOpen < int(d.flying.Load()) && d.filesOpen < d.opt.MaxOpen {
		f, done := d.q.TryPop(time.Now())
		if f != nil {
			rs := d.startFile(f)
			*open = append(*open, rs...)
			if d.eligible(rs[0]) {
				return d.take(open, rs[0], LaneFly), true
			}
			return Job{}, false
		}
		*walkDone = done
	}
	return Job{}, false
}

// note records, for the tuners and the display, whether each lane could be
// kept full and how many slow regions wait.
func (d *Dispatcher) note(open []*Region) {
	now := int64(time.Since(d.start)) + 1
	from := d.sweepFrom.Load()
	fresh, slow, again := false, 0, 0
	for _, r := range open {
		switch {
		case freshRegion(r):
			fresh = true
		case slowRegion(r):
			slow++
			if from != 0 && r.judged.Load() >= from {
				again++
			}
		}
	}
	d.quarantine.Store(int64(slow))
	// A pass of the probes ends when every slow region has been judged again
	// since it began, by a probe or by the slow lane.
	if from != 0 && slow > 0 && again == slow {
		d.sweeps.Add(1)
		d.sweepFrom.Store(now)
		again = 0
	}
	d.sweepDone.Store(int64(again))
	d.sweepOf.Store(int64(slow))
	set := func(a *atomic.Int64, short bool) {
		if !short {
			a.Store(0)
		} else if a.Load() == 0 {
			a.Store(now)
		}
	}
	set(&d.flyShort, !fresh && d.inLane[LaneFly].Load() < d.flying.Load())
	set(&d.slowShort, slow == 0 || d.filling.Load())
}

// choose returns the next open region, in turn, that ok accepts.
func (d *Dispatcher) choose(open []*Region, ok func(*Region) bool) *Region {
	for i := range open {
		k := (d.rr + i) % len(open)
		if ok(open[k]) {
			d.rr = k + 1
			return open[k]
		}
	}
	return nil
}

// take cuts r's next chunk and hands it out in lane.
func (d *Dispatcher) take(open *[]*Region, r *Region, lane int) Job {
	j := r.next(d.chunk.Load())
	j.Lane = lane
	r.left.Store(total(r.todo))
	d.c.Ref(r.f)
	r.f.reads.Add(1)
	if lane == LaneFly {
		r.f.flying.Add(1)
	}
	r.inflight.Add(1)
	d.inLane[lane].Add(1)
	switch lane {
	case LaneSlow:
		d.stick(r)
		r.f.slowOut.Add(1)
	case LaneProbe:
		r.f.probing.Add(1)
		d.sweepFrom.CompareAndSwap(0, int64(time.Since(d.start))+1) // the first probe starts the first pass
	}
	if r.Exhausted() || d.c.Gone(r.f) {
		for k := range *open {
			if (*open)[k] == r {
				*open = append((*open)[:k], (*open)[k+1:]...)
				break
			}
		}
		if r.f.regionsLeft--; r.f.regionsLeft == 0 {
			d.filesOpen--
			d.openNow.Store(int64(d.filesOpen))
			d.c.Release(r.f)
		}
	}
	return j
}

// SetQueue sets Q, and with it the slow lane's ceiling, Q less the reserve,
// so some slots are always left to explore and probe. A queue of 1 has no
// slow lane.
func (d *Dispatcher) SetQueue(q int, how string) {
	q = max(1, min(q, MaxQueue))
	d.queue.Store(int64(q))
	d.queueHow.Store(how)
	d.gate.setLimit(q)
	d.tuner.SetMax(min(d.opt.Tuner.MaxReaders, q))
	d.flying.Store(int64(d.tuner.Readers()))
	rmax := q - int(Reserve(int64(q)))
	switch {
	case d.opt.NoLanes || q < 2:
		d.slowOn.Store(false)
		d.slowLane.Store(0)
	case d.slowTuner == nil:
		d.slowOn.Store(false)
		d.slowLane.Store(int64(min(d.opt.SlowLane, rmax)))
	default:
		d.slowTuner.SetMax(rmax)
		d.slowOn.Store(true)
		d.slowLane.Store(int64(d.slowTuner.Readers()))
	}
	d.Poke()
}

// SlowTunerConfig: R is judged on every read, slow ones among them, which
// finish in lumps seconds apart, so each measurement needs longer and more of
// them. A measurement counts only reads begun after the change, so it waits
// out the reads already in flight (Settle): with a full queue of slow reads
// that's most of a second, and any of it left in the window would read as a
// loss for every change tried.
func SlowTunerConfig(max int) tuner.Config {
	return tuner.Config{
		MinReaders: 1, MaxReaders: max, Step: 4,
		Window:    3 * time.Second,
		MaxWindow: 30 * time.Second,
		MinOps:    20,
		Settle:    2 * time.Second,
		Gain:      0.05,
		Recheck:   60 * time.Second,
	}
}

// SlowTuner is R's tuner, or nil (tests only).
func (d *Dispatcher) SlowTuner() *tuner.Tuner { return d.slowTuner }

// WithSlowTuner replaces R's tuner configuration (tests only).
func (o Options) WithSlowTuner(c tuner.Config) Options {
	o.slowTunerConfig = &c
	return o
}

// stick counts one more read of r as stuck.
func (d *Dispatcher) stick(r *Region) {
	r.f.everSlow.Store(true)
	r.stuck.Add(1)
	n := d.stuck.Add(1)
	for {
		p := d.peakStuck.Load()
		if n <= p || d.peakStuck.CompareAndSwap(p, n) {
			break
		}
	}
	d.Poke()
}

// unstick counts one read of r as no longer stuck: it ended.
func (d *Dispatcher) unstick(r *Region) {
	r.stuck.Add(-1)
	d.stuck.Add(-1)
	d.Poke()
}

// Poke tells the dispatcher to look again (something it waits on changed:
// the caller's room for reads, say).
func (d *Dispatcher) Poke() {
	select {
	case d.nudge <- struct{}{}:
	default:
	}
}

// beginRead notes that worker id started reading a chunk of r at now;
// counted means the dispatcher already counts it as stuck.
func (d *Dispatcher) beginRead(id int, r *Region, lane int, now time.Duration) {
	counted := lane == LaneSlow
	s := &d.workers[id]
	s.mu.Lock()
	s.r, s.start, s.stuck, s.was, s.lane = r, now, counted, counted, lane
	s.mu.Unlock()
	d.reading.Add(1)
}

// EndRead notes that worker id's read is over (the caller calls it once the
// bytes are in, before doing anything slow with them).
func (d *Dispatcher) EndRead(id int) { d.endRead(id, time.Since(d.start)) }

// endRead notes that worker id's read is over, and reports whether it ever
// counted as stuck. Calling it again before the next beginRead changes nothing.
func (d *Dispatcher) endRead(id int, now time.Duration) (wasStuck bool) {
	s := &d.workers[id]
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.start < 0 {
		return s.was
	}
	slow := now-s.start > d.stuckAfter
	if now-s.start > d.stallLine {
		d.c.Trouble("a read took " + (now - s.start).Round(time.Millisecond).String())
	}
	s.r.lastSlow.Store(slow)
	s.r.judged.Store(int64(now) + 1)
	if slow {
		s.r.f.everSlow.Store(true)
	}
	s.r.proven.Store(true)
	if s.lane == LaneProbe {
		d.probed.Add(1)
		if !slow {
			d.probeFresh.Add(1)
		}
	}
	if s.stuck {
		d.unstick(s.r)
	}
	s.start, s.stuck = -1, false
	d.reading.Add(-1)
	return s.was
}

// markStuck counts every read that has now been in flight longer than
// StuckAfter as stuck.
func (d *Dispatcher) markStuck(now time.Duration) {
	for i := range d.workers {
		s := &d.workers[i]
		s.mu.Lock()
		if s.start >= 0 && !s.stuck && now-s.start > d.stuckAfter {
			s.stuck, s.was = true, true
			d.stick(s.r)
		}
		s.mu.Unlock()
	}
}

// finished tells the dispatcher a chunk is done.
func (d *Dispatcher) finished(j Job) {
	j.F.reads.Add(-1)
	switch j.Lane {
	case LaneFly:
		j.F.flying.Add(-1)
	case LaneSlow:
		j.F.slowOut.Add(-1)
	case LaneProbe:
		j.F.probing.Add(-1)
	}
	j.R.inflight.Add(-1)
	d.inLane[j.Lane].Add(-1)
	d.Poke()
}

func (d *Dispatcher) worker(ctx context.Context, id int) {
	var buf []byte
	reply := make(chan Job, 1)
	for {
		d.gate.acquire()
		select {
		case d.want <- reply:
		case <-d.quit:
			d.gate.release()
			return
		}
		j, ok := <-reply
		if !ok {
			d.gate.release()
			return
		}
		// Monotonic, from the run's start: the wall clock can jump, and
		// stands still neither while the Mac sleeps.
		t0 := time.Now()
		d.beginRead(id, j.R, j.Lane, t0.Sub(d.start))
		if ctx.Err() != nil {
			d.endRead(id, t0.Sub(d.start))
			d.gate.release()
			d.c.Abandon(j.F)
			d.finished(j)
			d.c.Release(j.F)
			continue
		}
		n, clean := d.c.Read(ctx, j, &buf, id)
		t1 := time.Now()
		stuck := d.endRead(id, t1.Sub(d.start))
		// W's tuner sees only the flying reads that stayed fast. R's sees
		// every read: the slow lane's slots come out of the other lanes', so
		// judged on its own reads it would always find more slots pay (it
		// takes the drive's time from the tries); only the drive's total
		// says whether they do. A chunk that hit unreadable sectors tells
		// neither anything.
		op := tuner.Op{Start: t0.Sub(d.start), End: t1.Sub(d.start), Bytes: int64(n)}
		if clean {
			if j.Lane == LaneFly && !stuck {
				d.tuner.Record(op)
			}
			if d.slowTuner != nil {
				d.slowTuner.Record(op)
			}
		}
		d.gate.release()
		d.finished(j)
		d.c.Release(j.F)
	}
}

// Tick marks stuck reads, measures whether reads are being split, and steps
// the tuners; the caller calls it every 20 ms. nearEnd: too little work is
// left to measure anything by.
func (d *Dispatcher) Tick(now time.Time, nearEnd bool) {
	at := now.Sub(d.start)
	d.markStuck(at)
	d.measureSplit(now)
	// The tuners take turns: R is judged on every read, flying ones among
	// them, so a change of W in the middle of R's test would be taken for
	// R's doing, and the other way round.
	wait := d.slowOn.Load() && d.slowTuner.Busy()
	if w := d.tuner.Step(tuner.Probe{Now: at, Starved: nearEnd || d.short(&d.flyShort, at), Wait: wait}); int64(w) != d.flying.Load() {
		d.flying.Store(int64(w))
		d.Poke()
	}
	if d.slowOn.Load() {
		if r := d.slowTuner.Step(tuner.Probe{Now: at, Starved: nearEnd || d.short(&d.slowShort, at), Wait: d.tuner.Busy()}); int64(r) != d.slowLane.Load() {
			d.slowLane.Store(int64(r))
			d.Poke()
		}
	}
}

// short: a lane has been short of work (since, from note) for starvedAfter.
func (d *Dispatcher) short(since *atomic.Int64, at time.Duration) bool {
	s := since.Load()
	return s != 0 && at-time.Duration(s-1) >= starvedAfter
}

// Stats is the dispatcher's state for the display.
type Stats struct {
	Tuner, SlowTuner              tuner.Status
	Queue                         int    // Q
	QueueHow                      string // "measured", "set", or "default" (no fresh data to measure)
	SlowLane                      int    // R
	InFly, InSlow, InTry, InProbe int    // reads in flight in each lane
	Reserve                       int
	Filling                       bool
	Probed, ProbedFresh           int64
	Sweep, SweepDone, SweepOf     int
	ChunkHow                      string
	Reading, Stuck, PeakStuck     int
	Quarantined                   int
	Chunk                         int
	FilesOpen                     int
	Ineligible                    int64 // times a read waited for the caller's room (Options.Eligible)
}

// Stats returns the dispatcher's state now.
func (d *Dispatcher) Stats(now time.Time) Stats {
	s := Stats{
		Tuner:       d.tuner.Status(now.Sub(d.start)),
		Queue:       int(d.queue.Load()),
		QueueHow:    d.queueHow.Load().(string),
		SlowLane:    int(d.slowLane.Load()),
		InFly:       int(d.inLane[LaneFly].Load()),
		InSlow:      int(d.inLane[LaneSlow].Load()),
		InTry:       int(d.inLane[LaneTry].Load()),
		InProbe:     int(d.inLane[LaneProbe].Load()),
		Reserve:     int(Reserve(d.queue.Load())),
		Filling:     d.filling.Load(),
		Probed:      d.probed.Load(),
		ProbedFresh: d.probeFresh.Load(),
		SweepDone:   int(d.sweepDone.Load()),
		SweepOf:     int(d.sweepOf.Load()),
		ChunkHow:    d.chunkHow.Load().(string),
		Reading:     int(d.reading.Load()),
		Stuck:       int(d.stuck.Load()),
		PeakStuck:   int(d.peakStuck.Load()),
		Quarantined: int(d.quarantine.Load()),
		Chunk:       int(d.chunk.Load()),
		FilesOpen:   int(d.openNow.Load()),
		Ineligible:  d.ineligible.Load(),
	}
	if d.sweepFrom.Load() != 0 {
		s.Sweep = int(d.sweeps.Load()) + 1
	}
	switch {
	case d.slowOn.Load():
		s.SlowTuner = d.slowTuner.Status(now.Sub(d.start))
	case s.SlowLane > 0:
		s.SlowTuner = tuner.Status{Mode: "fixed", Readers: s.SlowLane}
	default:
		s.SlowTuner = tuner.Status{Mode: "off"}
	}
	return s
}

// OpenFiles is how many files have regions still to hand out.
func (d *Dispatcher) OpenFiles() int { return int(d.openNow.Load()) }

// SetMaxOpen sets the most files open at once; call it before Run.
func (d *Dispatcher) SetMaxOpen(n int) { d.opt.MaxOpen = max(1, n) }

// InFlight is the reads out now, in all lanes.
func (d *Dispatcher) InFlight() int64 {
	var n int64
	for i := range d.inLane {
		n += d.inLane[i].Load()
	}
	return n
}
