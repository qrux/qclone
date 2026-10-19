package copier

// Reading a spinning source (spec v6.2 5.3 and 5.5 to 5.7).
//
// A spinning disk has one head, and where it is decides what a read costs: a
// seek and half a turn (12-15 ms) against 1.5 ms for 256 KiB in sequence. So
// nothing v5 does to an SSD (reads in flight by the dozen, files mixed by
// hash, tries and probes all over) applies. Instead:
//
//   - The walk finishes first, extents and all, so the head visits the
//     catalog once and never goes back for metadata mid-sweep.
//   - What's left to read is cut into pieces of 1 MiB at known device
//     offsets, and an elevator serves them in disk order, one way: up to the
//     highest, then back to the lowest. Pieces that join behind the head wait
//     for the next sweep. A few reads (3) are in flight, adjacent, so the
//     drive always has the next one queued.
//   - A read past the stall line (500 ms) means a weak spot: the drive is
//     retrying, and every read queued behind it waits. The range is skipped
//     instead of waited on: skip-ahead marks the next stretch skipped and
//     jumps past it, doubling the jump each stall in a row and halving it
//     each clean read (ddrescue's rule).
//   - Three phases, back to back: the sweep, with skip-ahead; a gentle
//     return over what was skipped, once, in disk order, with ordinary
//     patience; then the grind: v5's retries and bisection for whatever
//     still fails. A skipped range stays in the part's map, so a stopped run
//     picks up at the next phase.
//
// With a spinning destination too (hdd -> hdd), the destination's order
// wins: the ordered writer takes files in S order, and the reader works
// through S a unit at a time: the largest subtree, in DFS order, whose files
// fit in the buffer, descending into a subtree's children until they do. A
// unit's files are read in disk order into the buffer, and units join the
// elevator while there's room for them. A file bigger than the buffer is a
// unit of its own, read by offset, streaming. With a solid-state destination
// (hdd -> ssd) the source's order wins outright: everything is one sweep,
// written wherever it lands.

import (
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"qclone/internal/dispatch"
	"qclone/internal/extent"
	"qclone/internal/nocache"
	"qclone/internal/rate"
	"qclone/internal/sim"
)

const (
	sweepChunk   = 1 << 20 // a piece (5.5.4: 1-4 MiB, open)
	sweepReaders = 3       // reads in flight on a spinning source, adjacent (5.5.5: 2-4)
	skipStart    = 1 << 20 // skip-ahead's first jump
	skipMost     = 1 << 30
	sweepOpenMax = 256 // files held open at once while sweeping
	// sweepUp is the elevator's direction: one way, upward (5.5.2: "one way
	// for now. Flippable later.").
	sweepUp = true
)

// The phases of a run with a spinning source (5.7).
const (
	phaseSweep  = "sweep"
	phaseReturn = "gentle return"
	phaseGrind  = "grind"
)

// piece is a stretch of a file to read, and where it is.
type piece struct {
	f      *file
	off, n int64
	key    int64 // the elevator's order: the device offset (or the file offset, for a file streamed by offset)
}

// elevator serves pieces in disk order, one way (5.5).
type elevator struct {
	mu      sync.Mutex
	cond    *sync.Cond
	cur     []piece // this sweep's, sorted, from at
	at      int
	next    []piece // behind the head: the next sweep's, sorted
	head    int64   // the key just past the last piece handed out
	started bool
	pending int64 // bytes waiting
	sweeps  int   // sweeps begun
	closed  bool  // no more will join
}

func newElevator() *elevator {
	el := &elevator{}
	el.cond = sync.NewCond(&el.mu)
	return el
}

func dir(key int64) int64 {
	if sweepUp {
		return key
	}
	return -key
}

func mergePieces(a, b []piece) []piece {
	out := make([]piece, 0, len(a)+len(b))
	for len(a) > 0 && len(b) > 0 {
		if dir(a[0].key) <= dir(b[0].key) {
			out, a = append(out, a[0]), a[1:]
		} else {
			out, b = append(out, b[0]), b[1:]
		}
	}
	return append(append(out, a...), b...)
}

// add puts pieces in line: those ahead of the head in this sweep, the rest
// in the next.
func (el *elevator) add(ps []piece) {
	sort.Slice(ps, func(i, j int) bool { return dir(ps[i].key) < dir(ps[j].key) })
	el.mu.Lock()
	var ahead, behind []piece
	for _, p := range ps {
		if el.started && dir(p.key) < el.head {
			behind = append(behind, p)
		} else {
			ahead = append(ahead, p)
		}
		el.pending += p.n
	}
	el.cur, el.at = mergePieces(el.cur[el.at:], ahead), 0
	el.next = mergePieces(el.next, behind)
	el.mu.Unlock()
	el.cond.Broadcast()
}

// take hands out the next piece, waiting for one; false once closed and empty.
func (el *elevator) take(ctx context.Context) (piece, bool) {
	el.mu.Lock()
	defer el.mu.Unlock()
	for {
		if el.at < len(el.cur) {
			p := el.cur[el.at]
			el.at++
			el.head = dir(p.key) + p.n
			if !el.started {
				el.started, el.sweeps = true, 1
			}
			el.pending -= p.n
			return p, true
		}
		if len(el.next) > 0 { // back to the lowest: a new sweep
			el.cur, el.at, el.next = el.next, 0, nil
			el.head = dir(el.cur[0].key)
			el.sweeps++
			continue
		}
		if el.closed || ctx.Err() != nil {
			return piece{}, false
		}
		el.cond.Wait()
	}
}

// skip drops this sweep's pieces within n bytes past the head, and moves the
// head past them: skip-ahead.
func (el *elevator) skip(n int64) []piece {
	el.mu.Lock()
	defer el.mu.Unlock()
	end := el.head + n
	var out []piece
	for el.at < len(el.cur) && dir(el.cur[el.at].key) < end {
		p := el.cur[el.at]
		el.at++
		el.pending -= p.n
		out = append(out, p)
	}
	el.head = end
	return out
}

func (el *elevator) close() {
	el.mu.Lock()
	el.closed = true
	el.mu.Unlock()
	el.cond.Broadcast()
}

// wake lets waiting readers see a canceled context.
func (el *elevator) wake() { el.cond.Broadcast() }

func (el *elevator) waiting() int64 {
	el.mu.Lock()
	defer el.mu.Unlock()
	return el.pending
}

func (el *elevator) sweepCount() int {
	el.mu.Lock()
	defer el.mu.Unlock()
	return el.sweeps
}

// sweepSlot is one read in flight, for the stall watch.
type sweepSlot struct {
	mu    sync.Mutex
	start time.Time // zero when not reading
	epoch int64     // skip-ahead's count when it was issued
	fired bool      // it has already set off skip-ahead
}

// sweeper is the state of a run with a spinning source.
type sweeper struct {
	el       *elevator
	slots    [sweepReaders]sweepSlot
	phase    atomic.Value // string
	skipSize atomic.Int64
	epoch    atomic.Int64 // skip-ahead events so far
	inflight atomic.Int64 // bytes of reads in flight

	skippedRanges, skippedBytes atomic.Int64
	returned, ground            atomic.Int64 // bytes recovered by the gentle return, and by the grind
	units, unitsIn              atomic.Int64
	unitNow                     atomic.Value // string: the unit read last, for the display
	erc                         string

	settleSlots chan struct{}  // installs running beside the sweep
	settling    sync.WaitGroup // and their count

	mu       sync.Mutex
	deferred []*file // files with skipped ranges, for the later phases
	open     []*file // files with descriptors open, least recently used first
}

// sweepAll copies from a spinning source: plan, sweep, gentle return, grind.
func (e *Engine) sweepAll(ctx context.Context, writerDone <-chan struct{}) {
	sw := e.sw
	sw.phase.Store(phaseSweep)
	select {
	case <-e.scanEnd:
	case <-ctx.Done():
	}
	if ctx.Err() == nil {
		e.prepareSpinner()
	}
	files := e.sweepPlan(ctx)
	var readers sync.WaitGroup
	for i := 0; i < sweepReaders; i++ {
		readers.Add(1)
		go func(id int) {
			defer readers.Done()
			e.sweepReader(ctx, id)
		}(i)
	}
	stopWake := context.AfterFunc(ctx, sw.el.wake)
	defer stopWake()
	e.admit(ctx, files)
	readers.Wait()
	sw.settling.Wait()
	e.dispatchDone.Store(true)
	if w := e.ordered; w != nil {
		w.close()
		<-writerDone
	}
	e.direct.Store(true) // from here on, writes go straight into the parts
	sw.mu.Lock()
	deferred := sw.deferred
	sw.deferred = nil
	sw.mu.Unlock()
	if len(deferred) == 0 {
		return
	}
	for _, f := range deferred {
		e.revive(f)
	}
	if ctx.Err() == nil {
		sw.phase.Store(phaseReturn)
		e.gentleReturn(ctx, deferred)
	}
	if ctx.Err() == nil {
		sw.phase.Store(phaseGrind)
		e.grind(ctx, deferred)
	}
	for _, f := range deferred {
		if ctx.Err() != nil {
			f.canceled.Store(true)
		}
		e.ensureOpen(f, true)
		e.settle(f)
	}
}

// sweepPlan readies every file the walk found, in S order, and cuts what's
// left of each into pieces at their places on the disk.
func (e *Engine) sweepPlan(ctx context.Context) []*file {
	var files []*file
	for {
		df, done := e.d.Queue().TryPop(time.Now())
		if df == nil {
			if done || ctx.Err() != nil {
				break
			}
			time.Sleep(dispatch.DispatchTick)
			continue
		}
		files = append(files, fileOf(df))
	}
	mapper, _ := e.opt.Sim.(sim.Mapper)
	var unmapped int64 = 1 << 62 // files the disk won't map go after the rest, in S order
	for _, f := range files {
		f.started = time.Now()
		f.meter = rate.New(f.started)
		e.prepare(f)
		e.startHash(f)
		e.mu.Lock()
		e.active[f] = struct{}{}
		e.mu.Unlock()
		if w := e.ordered; w != nil {
			w.enqueue(f)
			f.rangeMu.Lock()
			for _, s := range f.skipSet {
				w.hole(f, s.Off, s.Len)
			}
			f.rangeMu.Unlock()
		}
		if mapper != nil {
			f.extents = mapper.Extents(f.show, f.size)
		} else if es, err := extent.Path(f.src, f.size); err == nil {
			f.extents = es
		}
		f.rangeMu.Lock()
		todo := f.doneSet.gaps(f.size)
		for _, s := range f.skipSet { // skipped in an earlier run: for the gentle return
			todo = todo.minus(s.Off, s.Len)
		}
		f.rangeMu.Unlock()
		for _, g := range todo {
			for off := g.Off; off < g.end(); {
				lba, run := locate(f.extents, off)
				n := min(g.end()-off, run, sweepChunk-off%sweepChunk)
				if lba < 0 {
					lba, unmapped = unmapped, unmapped+n
				}
				f.pieces = append(f.pieces, piece{f: f, off: off, n: n, key: lba})
				off += n
			}
		}
		f.todo = todo.total()
		f.refs.Store(int64(len(f.pieces)) + 1)
	}
	return files
}

// locate is the device offset of byte off of a file with these extents, and
// how many bytes follow it there; -1 when it isn't mapped.
func locate(es []extent.Extent, off int64) (int64, int64) {
	for _, x := range es {
		if off >= x.Logical && off < x.Logical+x.Length {
			return x.Physical + off - x.Logical, x.Logical + x.Length - off
		}
	}
	return -1, 1 << 62
}

// unit is a run of S read together (5.4.4).
type unit struct {
	files  []*file
	bytes  int64
	name   string // its folder, for the display
	stream bool   // one file bigger than the buffer: read by offset
}

// planUnits cuts S into units that fit capacity: the largest subtree whose
// files fit, descending into a subtree's children, in order, until each does.
func planUnits(files []*file, capacity int64) []unit {
	var out []unit
	var split func(fs []*file, depth int)
	split = func(fs []*file, depth int) {
		var total int64
		for _, f := range fs {
			total += f.todo
		}
		name := ""
		if parts := strings.Split(fs[0].show, "/"); depth > 0 && depth < len(parts) {
			name = strings.Join(parts[:depth], "/") + "/"
		}
		if total <= capacity {
			out = append(out, unit{files: fs, bytes: total, name: name})
			return
		}
		// Its children, in order: each file directly in it, and each folder.
		for i := 0; i < len(fs); {
			parts := strings.Split(fs[i].show, "/")
			if len(parts) <= depth+1 { // a file of this folder
				f := fs[i]
				out = append(out, unit{files: []*file{f}, bytes: f.todo, name: name, stream: f.todo > capacity})
				i++
				continue
			}
			j := i + 1
			for j < len(fs) {
				q := strings.Split(fs[j].show, "/")
				if len(q) <= depth+1 || q[depth] != parts[depth] {
					break
				}
				j++
			}
			split(fs[i:j], depth+1)
			i = j
		}
	}
	if len(files) > 0 {
		split(files, 0)
	}
	return out
}

// admit feeds the elevator: everything at once for a solid-state
// destination; for a spinning one, unit by unit while the buffer has room.
func (e *Engine) admit(ctx context.Context, files []*file) {
	sw := e.sw
	defer sw.el.close()
	for _, f := range files {
		e.release(f) // the plan's own reference: a file with nothing to read finishes now
	}
	w := e.ordered
	if w == nil {
		var all []piece
		for _, f := range files {
			all = append(all, f.pieces...)
			f.pieces = nil
		}
		sw.units.Store(1)
		sw.unitsIn.Store(1)
		sw.el.add(all)
		return
	}
	units := planUnits(files, w.capacity())
	sw.units.Store(int64(len(units)))
	reserved := func() int64 { return w.heldNow.Load() + sw.el.waiting() + sw.inflight.Load() }
	wait := func(ok func() bool) bool {
		for !ok() {
			if ctx.Err() != nil {
				return false
			}
			time.Sleep(5 * time.Millisecond)
		}
		return true
	}
	for _, u := range units {
		if u.stream {
			f := u.files[0]
			if !wait(func() bool { return reserved() == 0 }) {
				return
			}
			sw.unitNow.Store(u.name)
			sw.unitsIn.Add(1)
			ps := f.pieces
			f.pieces = nil
			sort.Slice(ps, func(i, j int) bool { return ps[i].off < ps[j].off })
			for _, p := range ps {
				p.key = p.off
				if !wait(func() bool { return reserved()+p.n <= w.capacity() }) {
					return
				}
				sw.el.add([]piece{p})
			}
			continue
		}
		if !wait(func() bool { r := reserved(); return r == 0 || r+u.bytes <= w.capacity() }) {
			return
		}
		sw.unitNow.Store(u.name)
		sw.unitsIn.Add(1)
		var ps []piece
		for _, f := range u.files {
			ps = append(ps, f.pieces...)
			f.pieces = nil
		}
		sw.el.add(ps)
	}
}

// sweepReader is one of the reads in flight during the sweep.
func (e *Engine) sweepReader(ctx context.Context, id int) {
	sw := e.sw
	var buf []byte
	slot := &sw.slots[id]
	for {
		p, ok := sw.el.take(ctx)
		if !ok {
			return
		}
		f := p.f
		if ctx.Err() != nil {
			f.canceled.Store(true)
		}
		if f.failed.Load() || f.canceled.Load() {
			e.release(f)
			continue
		}
		if err := e.ensureOpen(f, false); err != nil {
			f.fail("open", err)
			e.release(f)
			continue
		}
		b := alignedBuf(&buf, int(p.n))
		sw.inflight.Add(p.n)
		f.reads.Add(1)
		slot.mu.Lock()
		slot.start, slot.epoch, slot.fired = time.Now(), sw.epoch.Load(), false
		slot.mu.Unlock()
		n, err := e.readAt(f, b, p.off)
		slot.mu.Lock()
		stalled := slot.fired
		slot.start = time.Time{}
		slot.mu.Unlock()
		f.reads.Add(-1)
		e.readBytes.Add(int64(n))
		switch {
		case int64(n) == p.n:
			if !stalled {
				for { // a clean read halves the skip
					s := sw.skipSize.Load()
					if sw.skipSize.CompareAndSwap(s, max(s/2, skipStart)) {
						break
					}
				}
			}
			e.store(f, p.off, b)
		case err == nil || errors.Is(err, io.EOF):
			f.fail(fmt.Sprintf("read at byte %d", p.off), fmt.Errorf("file shrank while being copied (was %d bytes)", f.size))
		default:
			// An error is a weak spot too: skip ahead, and come back to it.
			e.srcTrouble("a read failed")
			e.markSkipped(p)
			e.stalled(slot.epoch)
		}
		sw.inflight.Add(-p.n)
		e.release(f)
	}
}

// watchStalls is the control loop's look at the reads in flight: one past
// the stall line sets off skip-ahead, once.
func (e *Engine) watchStalls(now time.Time) {
	sw := e.sw
	if sw == nil || sw.phase.Load() != phaseSweep {
		return
	}
	for i := range sw.slots {
		s := &sw.slots[i]
		s.mu.Lock()
		fire := !s.start.IsZero() && !s.fired && now.Sub(s.start) > e.stallLine
		if fire {
			s.fired = true
		}
		epoch := s.epoch
		s.mu.Unlock()
		if fire {
			e.srcTrouble(fmt.Sprintf("a read took over %s: skipping ahead", e.stallLine))
			e.stalled(epoch)
		}
	}
}

// stalled jumps the elevator ahead, unless a jump has been made since the
// read that stalled went out (every read in flight stalls together behind a
// weak spot: that's one stall, not three). Each stall in a row doubles the
// jump.
func (e *Engine) stalled(epoch int64) {
	sw := e.sw
	if !sw.epoch.CompareAndSwap(epoch, epoch+1) {
		return
	}
	size := sw.skipSize.Load()
	sw.skipSize.Store(min(size*2, skipMost))
	for _, p := range sw.el.skip(size) {
		e.markSkipped(p)
		e.release(p.f)
	}
}

// markSkipped records a piece as skipped: it waits for the gentle return.
func (e *Engine) markSkipped(p piece) {
	sw := e.sw
	p.f.rangeMu.Lock()
	p.f.skipSet.add(p.off, p.n)
	p.f.dirty = true
	p.f.rangeMu.Unlock()
	sw.skippedRanges.Add(1)
	sw.skippedBytes.Add(p.n)
	if w := e.ordered; w != nil && !e.direct.Load() {
		w.hole(p.f, p.off, p.n)
	}
}

// deferFile: f has skipped ranges; settle kept its part, and the later
// phases come back for them.
func (e *Engine) deferFile(f *file) {
	sw := e.sw
	sw.mu.Lock()
	sw.deferred = append(sw.deferred, f)
	sw.mu.Unlock()
}

// revive makes a deferred file live again for the later phases.
func (e *Engine) revive(f *file) {
	f.ioMu.Lock()
	f.closed = false
	f.sf, f.df = nil, nil // settle closed them; ensureOpen opens them again
	f.ioMu.Unlock()
	f.resuming = true // its part and map are on the disk now
	e.mu.Lock()
	e.active[f] = struct{}{}
	e.tmps[strings.ToLower(f.tmp)] = true
	e.mu.Unlock()
}

// ensureOpen opens f's source (and, writing straight into parts, its part:
// part says to open the part even when the ordered writer has it in hand),
// closing the least recently used files with nothing in flight past
// sweepOpenMax.
func (e *Engine) ensureOpen(f *file, part bool) error {
	sw := e.sw
	f.ioMu.Lock()
	var err error
	if f.sf == nil {
		if f.sf, err = os.Open(f.src); err == nil && !e.opt.Cached {
			nocache.Set(f.sf)
		}
	}
	if err == nil && f.df == nil && (part || e.ordered == nil || e.direct.Load()) {
		var df *os.File
		if df, err = e.openPartFile(f); err == nil {
			if !f.resuming && !f.partTagged {
				f.partTagged = true
				e.tagAdd(f.tmp)
			}
			f.resuming = true // made now: later opens reopen it
			if !e.opt.Cached {
				nocache.Set(df)
			}
			f.df = df
		}
	}
	f.ioMu.Unlock()
	if err != nil || sw == nil {
		return err
	}
	sw.mu.Lock()
	defer sw.mu.Unlock()
	for i, g := range sw.open {
		if g == f {
			sw.open = append(sw.open[:i], sw.open[i+1:]...)
			break
		}
	}
	sw.open = append(sw.open, f)
	for i := 0; len(sw.open) > sweepOpenMax && i < len(sw.open)-1; {
		g := sw.open[i]
		if g.reads.Load() > 0 {
			i++
			continue
		}
		g.ioMu.Lock()
		if g.sf != nil {
			g.sf.Close()
			g.sf = nil
		}
		if g.df != nil && (e.ordered == nil || e.direct.Load()) {
			g.df.Close()
			g.df = nil
		}
		g.ioMu.Unlock()
		sw.open = append(sw.open[:i], sw.open[i+1:]...)
	}
	return nil
}

// forget drops f from the open list (it was settled, which closed it).
func (e *Engine) forget(f *file) {
	sw := e.sw
	if sw == nil {
		return
	}
	sw.mu.Lock()
	defer sw.mu.Unlock()
	for i, g := range sw.open {
		if g == f {
			sw.open = append(sw.open[:i], sw.open[i+1:]...)
			return
		}
	}
}

// skippedPieces lists what the files still have skipped, in disk order.
func skippedPieces(files []*file) []piece {
	var ps []piece
	for _, f := range files {
		if f.failed.Load() {
			continue
		}
		f.rangeMu.Lock()
		for _, s := range f.skipSet {
			for off := s.Off; off < s.end(); {
				lba, run := locate(f.extents, off)
				n := min(s.end()-off, run, sweepChunk)
				if lba < 0 {
					lba = 1 << 62
				}
				ps = append(ps, piece{f: f, off: off, n: n, key: lba})
				off += n
			}
		}
		f.rangeMu.Unlock()
	}
	sort.SliceStable(ps, func(i, j int) bool { return dir(ps[i].key) < dir(ps[j].key) })
	return ps
}

// gentleReturn reads each skipped range once, in disk order, with ordinary
// patience and no bisection (5.7): it picks up the ranges that were only
// skipped on suspicion. What still fails waits for the grind.
func (e *Engine) gentleReturn(ctx context.Context, files []*file) {
	var buf []byte
	for _, p := range skippedPieces(files) {
		if ctx.Err() != nil {
			return
		}
		f := p.f
		if f.failed.Load() || e.ensureOpen(f, true) != nil {
			continue
		}
		b := alignedBuf(&buf, int(p.n))
		f.reads.Add(1)
		n, err := e.readAt(f, b, p.off)
		f.reads.Add(-1)
		e.readBytes.Add(int64(n))
		if err == nil && int64(n) == p.n && e.store(f, p.off, b) == nil {
			e.unskip(f, p.off, p.n)
			e.sw.returned.Add(p.n)
		}
	}
}

// grind gives what still fails v5's treatment (5.7): retries, then bisection
// down to 4 KiB; what's left is unreadable, for --rescue as in v5.
func (e *Engine) grind(ctx context.Context, files []*file) {
	var buf []byte
	for _, p := range skippedPieces(files) {
		if ctx.Err() != nil {
			return
		}
		f := p.f
		if f.failed.Load() || e.ensureOpen(f, true) != nil {
			continue
		}
		b := alignedBuf(&buf, int(p.n))
		f.reads.Add(1)
		var n int
		var err error
		for attempt := 1; ; attempt++ {
			n, err = e.readAt(f, b, p.off)
			if int64(n) == p.n || attempt >= e.opt.Retries || ctx.Err() != nil {
				break
			}
			e.retries.Add(1)
			select {
			case <-time.After(time.Duration(attempt) * 250 * time.Millisecond):
			case <-ctx.Done():
			}
		}
		e.readBytes.Add(int64(n))
		switch {
		case int64(n) == p.n:
			if e.store(f, p.off, b) == nil {
				e.sw.ground.Add(p.n)
			}
		case ctx.Err() != nil:
			f.reads.Add(-1)
			return
		case err == nil || errors.Is(err, io.EOF):
			f.fail(fmt.Sprintf("read at byte %d", p.off), fmt.Errorf("file shrank while being copied (was %d bytes)", f.size))
		default:
			e.sw.ground.Add(int64(e.salvage(f, func() bool { return ctx.Err() != nil }, b, p.off)))
		}
		f.reads.Add(-1)
		if !f.canceled.Load() {
			e.unskip(f, p.off, p.n) // read, or narrowed down to what can't be
		}
	}
}

func (e *Engine) unskip(f *file, off, n int64) {
	f.rangeMu.Lock()
	f.skipSet = f.skipSet.minus(off, n)
	f.dirty = true
	f.rangeMu.Unlock()
}

// Snapshot fields of a spinning source.
func (e *Engine) sweepSnapshot(s *Snapshot) {
	sw := e.sw
	if sw == nil {
		return
	}
	s.Phase, _ = sw.phase.Load().(string)
	s.SkippedRanges, s.SkippedBytes = sw.skippedRanges.Load(), sw.skippedBytes.Load()
	s.SkipSize = sw.skipSize.Load()
	s.Returned, s.Ground = sw.returned.Load(), sw.ground.Load()
	if sw.el != nil {
		s.Sweeps = sw.el.sweepCount()
	}
	s.Units, s.UnitsIn = sw.units.Load(), sw.unitsIn.Load()
	s.UnitNow, _ = sw.unitNow.Load().(string)
	s.ERC = sw.erc
}
