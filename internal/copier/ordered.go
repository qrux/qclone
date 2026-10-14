package copier

// The ordered writer (spec v6.2 5.4 and 5.8): how a spinning destination is
// written. Its one head should only ever move forward through new files, so
// one writer goes through S, every file to copy in the destination's layout
// order, and writes each file in one run from its start, into space reserved
// for the whole file at once (contiguous where the file system can). The
// readers run ahead of it: what they read waits in the reorder buffer (RAM,
// then a scratch SSD) until the writer reaches it.
//
// Nothing is written until the walk has made every destination directory
// (the skeleton), so the head finishes with the catalog first. Flushes come
// in batches, not per file: a batch ends at 256 MiB, 1,000 files or 2
// seconds, whichever comes first; then one flush for the whole batch
// (F_FULLFSYNC, which also empties the drive's cache), then all the renames,
// then all the attributes, so the journal is visited once per batch. A file
// in a batch is a hidden part until its batch is flushed, and a file still
// being written at a batch's end gets its .map then (the 2-second .map of v5
// is folded into the batch), so a crash loses at most the last batch, and
// nothing looks complete that isn't. With --verify, a batch is read back past
// the cache once the next one has been written (so the drive's own cache has
// moved on), and only then installed.

import (
	"context"
	"fmt"
	"os"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"qclone/internal/extent"
	"qclone/internal/revfs"
	"qclone/internal/tag"
)

const (
	batchBytes = 256 << 20
	batchFiles = 1000
	batchTime  = 2 * time.Second
	headDepth  = 4 // reads in flight at once on the writer's next region
)

// chunkRef is buffered data: in RAM, or in the scratch store.
type chunkRef struct {
	b   []byte
	seg *segment
	at  int64
	n   int
}

// obuf is what the buffer holds of one file.
type obuf struct {
	data     map[int64]chunkRef
	holes    ranges // nothing will come for these: unreadable or skipped
	readDone bool   // the readers are done with it
	cursor   int64  // where the writer is in it
}

type orderedWriter struct {
	e     *Engine
	mu    sync.Mutex
	cond  *sync.Cond
	queue []*file // S order; queue[0] is the file being written
	bufs  map[*file]*obuf

	ram, heldRAM, held int64 // the RAM budget, and bytes held in RAM and in all
	scratch            *scratch
	noMore             bool     // no more files will come
	started            bool     // the skeleton is done and writing has begun
	finished           bool     // the writer has stopped: metadata is done at once
	later              []func() // metadata for the batch's end

	// The writer goroutine's own.
	batch   []*file // data complete, waiting for the flush
	verify  []*file // the previous batch, waiting to be read back (--verify)
	open    []*file // parts open, still being written
	bBytes  int64
	bFiles  int
	bStart  time.Time
	unitTag string

	batches, flushTime atomic.Int64
	// Where files landed (5.8.2, 5.9.8): right after the file before, or
	// not; and in more than one piece. lastEnd is the writer's own.
	adjacent, apart, split atomic.Int64
	lastEnd                int64
	waiting                atomic.Bool // waiting for the readers
	heldNow, heldPeak      atomic.Int64
	scratchNow             atomic.Int64
	scratchTotal           atomic.Int64 // bytes that went through scratch

	onWrite func(show string, off int64, n int, walking bool) // tests only
}

func newOrderedWriter(e *Engine, ram int64, sc *scratch) *orderedWriter {
	w := &orderedWriter{e: e, bufs: map[*file]*obuf{}, ram: ram, scratch: sc}
	w.cond = sync.NewCond(&w.mu)
	return w
}

// capacity is RAM plus scratch.
func (w *orderedWriter) capacity() int64 {
	c := w.ram
	if w.scratch != nil {
		c += w.scratch.cap
	}
	return c
}

// enqueue adds f to S (files arrive in S order).
func (w *orderedWriter) enqueue(f *file) {
	w.mu.Lock()
	w.queue = append(w.queue, f)
	w.bufs[f] = &obuf{data: map[int64]chunkRef{}}
	w.mu.Unlock()
	w.cond.Broadcast()
}

// put buffers a chunk the readers read: in RAM while the budget lasts, then
// in scratch.
func (w *orderedWriter) put(f *file, off int64, b []byte) error {
	n := int64(len(b))
	if n == 0 {
		return nil
	}
	var ref chunkRef
	w.mu.Lock()
	inRAM := w.heldRAM+n <= w.ram || w.scratch == nil
	if inRAM {
		w.heldRAM += n
	}
	w.mu.Unlock()
	if inRAM {
		ref = chunkRef{b: append([]byte(nil), b...), n: int(n)}
	} else {
		seg, at, err := w.scratch.put(b)
		if err != nil {
			return err
		}
		ref = chunkRef{seg: seg, at: at, n: int(n)}
		w.scratchNow.Store(w.scratch.used())
		w.scratchTotal.Add(n)
	}
	w.mu.Lock()
	ob := w.bufs[f]
	if ob == nil { // already settled (failed): drop it
		if inRAM {
			w.heldRAM -= n
		} else {
			w.scratch.drop(ref.seg, n)
		}
		w.mu.Unlock()
		return nil
	}
	ob.data[off] = ref
	w.held += n

	w.heldNow.Store(w.held)
	if w.held > w.heldPeak.Load() {
		w.heldPeak.Store(w.held)
	}
	w.mu.Unlock()
	w.cond.Broadcast()
	return nil
}

// hole says nothing will come for [off, off+n) of f in this pass.
func (w *orderedWriter) hole(f *file, off, n int64) {
	w.mu.Lock()
	if ob := w.bufs[f]; ob != nil {
		ob.holes.add(off, n)
	}
	w.mu.Unlock()
	w.cond.Broadcast()
}

// readerDone: the readers have finished with f.
func (w *orderedWriter) readerDone(f *file) {
	f.ioMu.Lock()
	if f.sf != nil {
		f.sf.Close()
		f.sf = nil
	}
	f.ioMu.Unlock()
	w.mu.Lock()
	if ob := w.bufs[f]; ob != nil {
		ob.readDone = true
	}
	w.mu.Unlock()
	w.cond.Broadcast()
}

// close: no more files will come.
func (w *orderedWriter) close() {
	w.mu.Lock()
	w.noMore = true
	w.mu.Unlock()
	w.cond.Broadcast()
}

// room says whether n more bytes may be read ahead: what's held, plus what
// reads in flight will bring, must fit the buffer.
func (w *orderedWriter) room(inflight, n int64) bool {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.roomLocked(inflight, n)
}

// headRegion is the region the writer needs next: the lowest one with work
// left in the file it's on, while that has fewer than headDepth reads out.
// Destination order wins: it goes ahead of every lane, and within headDepth
// chunks of where the writer is, past the buffer's budget too, so the writer
// can't wait on a buffer full of later files. Further ahead, the budget
// holds (room says whether the buffer has room for one more read).
func (w *orderedWriter) headRegion(chunk int64, room bool) *region {
	w.mu.Lock()
	defer w.mu.Unlock()
	if !w.started {
		return nil // still the skeleton: the writer isn't waiting on anything yet
	}
	for _, f := range w.queue {
		if f.failed.Load() || f.canceled.Load() {
			continue // the writer will settle it and move on
		}
		for _, r := range f.regions {
			if r.exhausted() || r.left.Load() == 0 {
				continue
			}
			near := len(r.todo) > 0 && r.todo[0].Off < w.bufs[f].cursor+headDepth*chunk
			if r.inflight.Load() < headDepth && (room || near) {
				return r
			}
			return nil // its next bytes are on their way, or it's too far ahead for the budget
		}
		return nil // all read: what's next for the writer is in flight or buffered
	}
	return nil
}

// roomLocked is room for a caller that holds w.mu.
func (w *orderedWriter) roomLocked(inflight, n int64) bool {
	return w.held+inflight+n <= w.capacity()
}

// metaLater does a metadata write at the end of the batch, so none lands in
// the middle of one; before writing has begun (the skeleton), it's done now.
func (w *orderedWriter) metaLater(f func()) {
	w.mu.Lock()
	if !w.started || w.finished {
		w.mu.Unlock()
		f()
		return
	}
	w.later = append(w.later, f)
	w.mu.Unlock()
}

// step is what the writer does next.
type step struct {
	kind int
	f    *file
	off  int64
	ref  chunkRef
}

const (
	stepWrite    = iota // write ref at off of f
	stepComplete        // every byte of f is written
	stepSettle          // f is finished some other way: failed, canceled, or with holes
	stepFlush           // the batch is due
	stepDone            // nothing left
)

// advance moves f's cursor past what's already on the disk (written, or
// from an earlier run) and past holes.
func advance(f *file, ob *obuf) {
	f.rangeMu.Lock()
	defer f.rangeMu.Unlock()
	for moved := true; moved; {
		moved = false
		for _, set := range []ranges{f.doneSet, ob.holes} {
			for _, s := range set {
				if s.Off <= ob.cursor && ob.cursor < s.end() {
					ob.cursor, moved = s.end(), true
				}
			}
		}
	}
}

// next waits for the writer's next step.
func (w *orderedWriter) next(ctx context.Context) step {
	w.mu.Lock()
	defer w.mu.Unlock()
	for {
		if ctx.Err() != nil {
			return step{kind: stepDone}
		}
		if w.batchDue() {
			return step{kind: stepFlush}
		}
		if len(w.queue) == 0 {
			if w.noMore {
				return step{kind: stepDone}
			}
			w.wait()
			continue
		}
		f := w.queue[0]
		ob := w.bufs[f]
		if f.failed.Load() || f.canceled.Load() {
			if ob.readDone {
				return w.pop(stepSettle)
			}
			w.wait()
			continue
		}
		advance(f, ob)
		if ob.cursor >= f.size {
			if !ob.readDone {
				w.wait()
				continue
			}
			if len(ob.holes) > 0 {
				return w.pop(stepSettle)
			}
			return w.pop(stepComplete)
		}
		if ref, ok := ob.data[ob.cursor]; ok {
			delete(ob.data, ob.cursor)
			w.release(ref)
			return step{kind: stepWrite, f: f, off: ob.cursor, ref: ref}
		}
		if ob.readDone {
			// The readers are done and the next bytes never came: the run is
			// stopping, or a read failed in a way the file's failure records.
			f.canceled.Store(true)
			return w.pop(stepSettle)
		}
		w.wait()
	}
}

func (w *orderedWriter) wait() {
	w.waiting.Store(true)
	w.cond.Wait()
	w.waiting.Store(false)
}

// release takes a buffered chunk off the books; the caller holds w.mu.
func (w *orderedWriter) release(ref chunkRef) {
	w.held -= int64(ref.n)
	if ref.seg == nil {
		w.heldRAM -= int64(ref.n)
	}
	w.heldNow.Store(w.held)
}

// pop takes the head file out of the queue; the caller holds w.mu.
func (w *orderedWriter) pop(kind int) step {
	f := w.queue[0]
	w.queue[0] = nil
	w.queue = w.queue[1:]
	if ob := w.bufs[f]; ob != nil {
		for _, ref := range ob.data { // left over: a failed or canceled file's
			w.release(ref)
			if ref.seg != nil {
				w.scratch.drop(ref.seg, int64(ref.n))
			}
		}
	}
	delete(w.bufs, f)
	return step{kind: kind, f: f}
}

func (w *orderedWriter) batchDue() bool {
	if w.bFiles == 0 && w.bBytes == 0 && len(w.later) == 0 && len(w.verify) == 0 {
		return false
	}
	if w.bBytes >= batchBytes || w.bFiles >= batchFiles {
		return true
	}
	return !w.bStart.IsZero() && time.Since(w.bStart) >= batchTime
}

// run is the writer goroutine. It returns once every file is written and
// installed, or kept for a rerun when the run stops.
func (w *orderedWriter) run(ctx context.Context, skeleton <-chan struct{}) {
	select {
	case <-skeleton:
	case <-ctx.Done():
	}
	w.mu.Lock()
	w.started = true
	later := w.later
	w.later = nil
	w.mu.Unlock()
	for _, f := range later {
		f()
	}
	tick := time.NewTicker(batchTime / 4)
	defer tick.Stop()
	stop := make(chan struct{})
	defer close(stop)
	go func() {
		for {
			select {
			case <-stop:
				return
			case <-tick.C:
				w.cond.Broadcast()
			}
		}
	}()
	for {
		s := w.next(ctx)
		if w.bStart.IsZero() && s.kind != stepFlush && s.kind != stepDone {
			w.bStart = time.Now()
		}
		switch s.kind {
		case stepWrite:
			w.write(s.f, s.off, s.ref)
		case stepComplete:
			w.complete(s.f)
		case stepSettle:
			w.settle(s.f)
		case stepFlush:
			w.endBatch()
		case stepDone:
			w.endBatch()
			w.endBatch() // --verify: the last batch is read back now
			w.mu.Lock()
			w.finished = true
			w.mu.Unlock()
			w.stopAll()
			return
		}
	}
}

// openPart opens f's part for writing and reserves room for all of it.
func (w *orderedWriter) openPart(f *file) error {
	df, err := w.e.openPartFile(f)
	if err != nil {
		return err
	}
	if !w.e.opt.Cached {
		noCache(df)
	}
	if fi, err := df.Stat(); err == nil {
		preallocate(df, f.size-fi.Size())
	}
	f.ioMu.Lock()
	f.df = df
	f.ioMu.Unlock()
	w.open = append(w.open, f)
	return nil
}

func (w *orderedWriter) write(f *file, off int64, ref chunkRef) {
	e := w.e
	b := ref.b
	if ref.seg != nil {
		var err error
		if b, err = w.scratch.take(ref.seg, ref.at, ref.n); err != nil {
			f.fail("scratch", err)
			return
		}
		w.scratchNow.Store(w.scratch.used())
	}
	if f.failed.Load() {
		return
	}
	if f.df == nil {
		if err := w.openPart(f); err != nil {
			f.fail("open", err)
			return
		}
	}
	if _, err := f.df.WriteAt(b, off); err != nil {
		e.writeFailed(f, err)
		return
	}
	if w.onWrite != nil {
		w.onWrite(f.show, off, len(b), e.scanning.Load())
	}
	e.feed(f, off, b)
	e.addDone(f, off, int64(len(b)))
	e.counted(f, len(b))
	w.bBytes += int64(len(b))
}

// complete: every byte of f is written. Its hashes are finished (from the
// stream, or by reading back what an earlier run wrote), its signature is
// asked for, and it joins the batch.
func (w *orderedWriter) complete(f *file) {
	e := w.e
	if f.df == nil { // nothing to write: an empty file, or all from an earlier run
		if err := w.openPart(f); err != nil {
			f.fail("open", err)
			w.settle(f)
			return
		}
	}
	if fi, err := f.df.Stat(); err == nil && fi.Size() != f.size {
		if err := f.df.Truncate(f.size); err != nil {
			e.writeFailed(f, err)
			w.settle(f)
			return
		}
	}
	rec, err := e.finishHash(f, f.df, false)
	if err != nil {
		f.fail("hash", err)
		w.settle(f)
		return
	}
	rec.Size = f.size
	w.dropOpen(f) // finished writing: from here it's the batch's
	f.mismatch = !e.checkSource(f, rec)
	f.rec = rec
	f.signed = make(chan struct{})
	go func() {
		e.signRecord(f, rec)
		close(f.signed)
	}()
	w.batch = append(w.batch, f)
	w.bFiles++
}

// settle finishes a file that won't be installed whole now: v5's way (its
// part kept with a map, discarded, or with --rescue installed with zeros).
// A file the writer never had to write to (all of it from an earlier run,
// or unreadable) still has its part opened, so it can be kept or installed.
func (w *orderedWriter) settle(f *file) {
	if f.df == nil && !f.failed.Load() && !f.canceled.Load() {
		if err := w.openPart(f); err != nil {
			f.fail("open", err)
		}
	}
	w.dropOpen(f)
	w.e.settle(f)
}

func (w *orderedWriter) dropOpen(f *file) {
	for i, g := range w.open {
		if g == f {
			w.open = append(w.open[:i], w.open[i+1:]...)
			return
		}
	}
}

// endBatch flushes the batch, saves the maps of files still being written,
// and installs: this batch, or with --verify the one before, once read back.
func (w *orderedWriter) endBatch() {
	e := w.e
	t0 := time.Now()
	// One flush for the batch: each file's own metadata, then one full
	// flush, which also empties the drive's cache.
	var any *os.File
	for _, f := range w.batch {
		if err := syscall.Fsync(int(f.df.Fd())); err != nil {
			e.writeFailed(f, err)
		}
		any = f.df
	}
	for _, f := range w.open {
		if f.df != nil {
			any = f.df
		}
	}
	if any != nil {
		if err := fullSync(any); err != nil && diskError(err) {
			e.dstTrouble(fmt.Sprintf("a flush failed: %v", err))
		}
	}
	w.landed(w.batch)
	// Files still being written: their maps, now that the disk has what
	// they claim. A part that will outlive the batch wears the yellow tag.
	for _, f := range w.open {
		f.rangeMu.Lock()
		dirty := f.dirty
		f.rangeMu.Unlock()
		if f.df == nil || f.base == "" || !dirty {
			continue
		}
		f.ioMu.Lock()
		e.saveProgress(f)
		f.ioMu.Unlock()
		if !f.partTagged && tag.Enabled {
			f.partTagged = true
			tag.Add(f.tmp)
		}
	}
	install := w.batch
	if e.opt.Verify {
		install = w.verify
		w.verify = w.batch
		for _, f := range install {
			if err := verifyPart(f); err != nil {
				f.fail("verify", err)
			}
		}
	}
	w.install(install)
	w.batch = nil
	w.mu.Lock()
	later := w.later
	w.later = nil
	w.mu.Unlock()
	for _, fn := range later {
		fn()
	}
	w.bBytes, w.bFiles, w.bStart = 0, 0, time.Time{}
	if len(install) > 0 || any != nil {
		w.batches.Add(1)
		w.flushTime.Add(int64(time.Since(t0)))
	}
}

// landed checks where a flushed batch's files sit on the destination: each
// in one piece, right after the one before (the layout depends on the file
// system placing new files that way; HFS+ mostly does, but doesn't promise).
func (w *orderedWriter) landed(fs []*file) {
	for _, f := range fs {
		es, err := extent.Of(f.df, f.size)
		if err != nil || len(es) == 0 {
			continue
		}
		if len(es) > 1 {
			w.split.Add(1)
		}
		if w.lastEnd > 0 {
			if es[0].Physical == w.lastEnd {
				w.adjacent.Add(1)
			} else {
				w.apart.Add(1)
			}
		}
		w.lastEnd = es[len(es)-1].End()
	}
}

// verifyPart reads f's part back past the cache, hashes it with the
// record's salt, and checks it against what was hashed from the stream; the
// record is then the read-back's (it's the same).
func verifyPart(f *file) error {
	h := revfs.NewHasher(f.rec.Salt)
	if err := hashFrom(h, f.df, 0, f.size); err != nil {
		return err
	}
	if !h.Record(f.mtime).SameHash(f.rec) {
		return errVerify
	}
	return nil
}

// install puts a flushed batch in place: all the renames, then all the
// attributes, modes and times.
func (w *orderedWriter) install(fs []*file) {
	e := w.e
	for _, f := range fs {
		if f.failed.Load() {
			continue
		}
		if err := os.Rename(f.tmp, f.dst); err != nil {
			f.fail("finish", err)
		}
	}
	for _, f := range fs {
		f.ioMu.Lock()
		if f.df != nil {
			f.df.Close()
		}
		f.closed = true
		f.ioMu.Unlock()
		if f.tmp != "" {
			e.releaseTmp(f.tmp)
		}
		if f.failed.Load() {
			if f.df != nil {
				os.Remove(f.tmp)
			}
			if f.base != "" {
				os.Remove(mapPath(f.base))
			}
			w.counts(f, false)
			continue
		}
		<-f.signed
		if err := syncXattrs(f.src, f.dst); err != nil {
			e.logErr("xattr", f.src, fmt.Errorf("extended attributes not all copied: %v", err))
		}
		if err := revfs.Write(f.dst, f.rec); err != nil {
			e.logErr("xattr", f.src, fmt.Errorf("the hash record couldn't be written: %v", err))
		}
		if f.partTagged {
			tag.Remove(f.dst, ownYellow(f.src))
		}
		if err := os.Chmod(f.dst, f.mode.Perm()|f.mode&(os.ModeSetuid|os.ModeSetgid|os.ModeSticky)); err != nil {
			e.logErr("chmod", f.dst, err)
		}
		if err := os.Chtimes(f.dst, f.mtime, f.mtime); err != nil {
			e.logErr("times", f.dst, err)
		}
		if f.base != "" && (f.resuming || f.mapped) {
			os.Remove(mapPath(f.base))
		}
		if f.patch != nil {
			os.Remove(markerPath(e.tmpBase(f.dst))) // whole now
		}
		w.counts(f, true)
	}
}

// counts finishes a file's books, as settle does for v5's files.
func (w *orderedWriter) counts(f *file, ok bool) {
	e := w.e
	e.mu.Lock()
	delete(e.active, f)
	e.mu.Unlock()
	if f.hash != nil {
		f.hash.mu.Lock()
		e.dropHeld(f.hash)
		f.hash.mu.Unlock()
	}
	if !ok {
		f.errMu.Lock()
		e.logErr(f.failOp, f.src, f.failErr)
		f.errMu.Unlock()
		e.filesFailed.Add(1)
		e.bytesDone.Add(-f.done.Load())
		e.bytesFailed.Add(f.size)
		return
	}
	e.filesDone.Add(1)
	e.afterInstall(f, f.rec, true)
}

// stopAll settles whatever is left when the writer stops: the run was
// stopped, so each part keeps what it has for the next run.
func (w *orderedWriter) stopAll() {
	w.mu.Lock()
	for !w.noMore {
		w.cond.Wait() // the readers are still finishing
	}
	rest := w.queue
	w.queue = nil
	w.mu.Unlock()
	for _, f := range rest {
		f.canceled.Store(true)
		w.mu.Lock()
		if ob := w.bufs[f]; ob != nil {
			for _, ref := range ob.data {
				w.release(ref)
				if ref.seg != nil {
					w.scratch.drop(ref.seg, int64(ref.n))
				}
			}
			delete(w.bufs, f)
		}
		w.mu.Unlock()
		w.settle(f)
	}
	for _, f := range append(w.batch, w.verify...) { // not reached on a clean end
		f.canceled.Store(true)
		w.settle(f)
	}
	w.batch, w.verify = nil, nil
}
