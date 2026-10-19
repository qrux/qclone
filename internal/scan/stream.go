package scan

import (
	"encoding/binary"
	"math/rand"
	"runtime"
	"sort"
	"sync"
	"sync/atomic"
	"time"

	"qclone/internal/blake3"
	"qclone/internal/cdc"
)

// chunk is one chunk of a file, as its chunker cut it.
type chunk struct {
	off  int64
	n    uint32
	how  cdc.Cut
	name [32]byte // unkeyed BLAKE3 of its bytes, in memory only (5.8.4)
}

// cutter is one chunker over a file's bytes: the scan has one (5.8), the
// mask study one per candidate (5.21.4).
type cutter struct {
	c      *cdc.Chunker
	seg    [][]byte // the current chunk's bytes so far, as they arrived
	segLen int
	start  int64
	chunks []*chunk
	wg     sync.WaitGroup
}

// stream follows one file's bytes, in file order, through its cutters (or,
// in files-only mode, one whole-file hash). Bytes that arrive ahead of the
// cursor wait in held (the SSD hold, 5.7.3).
type stream struct {
	s      *Scan
	f      *fileRec
	mu     sync.Mutex
	cursor int64
	at     atomic.Int64 // cursor, for readers that mustn't wait for mu (the hold's eligibility)
	held   map[int64][]byte
	cuts   []*cutter
	whole  *blake3.Hasher
	dead   bool // dropped: unreadable, changed, deferred or stopped
}

func (s *Scan) newStream(f *fileRec) *stream {
	st := &stream{s: s, f: f}
	switch s.opt.Mode {
	case Full:
		st.cuts = []*cutter{{c: cdc.New(cdc.Default)}}
	case Study:
		for _, c := range cdc.Candidates {
			st.cuts = append(st.cuts, &cutter{c: cdc.New(c.Params)})
		}
	case FilesOnly:
		st.whole = blake3.New()
	}
	return st
}

// Cursor is the first byte not yet chunked. It takes no lock: the
// dispatcher asks it for every read it considers, and a delivery can hold
// the stream's lock while it waits for the hash pool.
func (st *stream) Cursor() int64 { return st.at.Load() }

// deliver takes bytes read at off. In order, they go through the cutters
// now (on this goroutine), with any held bytes that follow; ahead of the
// cursor, they wait in the hold. It reports how many held bytes it freed.
func (st *stream) deliver(off int64, b []byte) (freed int64) {
	st.mu.Lock()
	defer st.mu.Unlock()
	if st.dead || len(b) == 0 {
		return 0
	}
	if off != st.cursor {
		if off > st.cursor {
			if st.held == nil {
				st.held = map[int64][]byte{}
			}
			st.held[off] = b
			st.s.addHeld(int64(len(b)))
		}
		return 0
	}
	st.feed(b)
	for {
		next, ok := st.held[st.cursor]
		if !ok {
			break
		}
		delete(st.held, st.cursor)
		freed += int64(len(next))
		st.feed(next)
	}
	if freed > 0 {
		st.s.addHeld(-freed)
	}
	return freed
}

func (st *stream) feed(b []byte) {
	st.cursor += int64(len(b))
	st.at.Store(st.cursor)
	if st.whole != nil {
		st.whole.Write(b)
	}
	for _, ct := range st.cuts {
		st.cut(ct, b)
	}
}

func (st *stream) cut(ct *cutter, b []byte) {
	for len(b) > 0 {
		n, how := ct.c.Next(b)
		if n < 0 {
			ct.seg = append(ct.seg, b)
			ct.segLen += len(b)
			return
		}
		if n > 0 {
			ct.seg = append(ct.seg, b[:n])
			ct.segLen += n
		}
		st.emit(ct, how)
		b = b[n:]
	}
}

// emit ends the current chunk and has it named.
func (st *stream) emit(ct *cutter, how cdc.Cut) {
	ck := &chunk{off: ct.start, n: uint32(ct.segLen), how: how}
	ct.start += int64(ct.segLen)
	segs := ct.seg
	ct.seg, ct.segLen = nil, 0
	ct.chunks = append(ct.chunks, ck)
	if st.s.opt.Hooks != nil && st.s.opt.Hooks.SerialHash {
		nameChunk(segs, ck)
		return
	}
	ct.wg.Add(1)
	hashPool.jobs <- hashJob{segs, ck, &ct.wg}
}

// drop forgets a file's partial state: what it held, and its chunks.
func (st *stream) drop() {
	st.mu.Lock()
	defer st.mu.Unlock()
	if st.dead {
		return
	}
	st.dead = true
	var held int64
	for _, b := range st.held {
		held += int64(len(b))
	}
	st.held = nil
	if held > 0 {
		st.s.addHeld(-held)
	}
	for _, ct := range st.cuts {
		ct.wg.Wait()
		ct.chunks, ct.seg = nil, nil
	}
}

// end finishes the stream at the end of the file: the last bytes are a
// final chunk, however short, and every chunk is named. complete is false
// when bytes are missing (a short read, or the stream was dropped).
func (st *stream) end() (complete bool) {
	st.mu.Lock()
	defer st.mu.Unlock()
	if st.dead || st.cursor != st.f.m.size {
		return false
	}
	for _, ct := range st.cuts {
		if ct.segLen > 0 {
			st.emit(ct, cdc.ByEnd)
		}
	}
	for _, ct := range st.cuts {
		ct.wg.Wait()
	}
	return true
}

// The pool that names chunks: GOMAXPROCS workers, so one big file can use
// more than one core for BLAKE3 (5.8.8).
type hashJob struct {
	segs [][]byte
	ck   *chunk
	wg   *sync.WaitGroup
}

var hashPool = startHashPool()

type pool struct{ jobs chan hashJob }

func startHashPool() *pool {
	p := &pool{jobs: make(chan hashJob, 4*runtime.GOMAXPROCS(0))}
	for i := 0; i < runtime.GOMAXPROCS(0); i++ {
		go func() {
			for j := range p.jobs {
				nameChunk(j.segs, j.ck)
				j.wg.Done()
			}
		}()
	}
	return p
}

func nameChunk(segs [][]byte, ck *chunk) {
	if len(segs) == 1 {
		ck.name = blake3.Sum256(segs[0])
		return
	}
	h := blake3.New()
	for _, b := range segs {
		h.Write(b)
	}
	h.Sum(ck.name[:0])
}

// contentID is a file's content id from its chunks (5.10.2): the first 16
// bytes of BLAKE3("qclone scan content v2" || size as 8 bytes little-endian
// || for each chunk, its length as 4 bytes little-endian || its name). Two
// files have the same content id when they have the same bytes. In memory
// only.
func contentID(size int64, chunks []*chunk) [16]byte {
	h := blake3.New()
	h.Write([]byte("qclone scan content v2"))
	var b [8]byte
	binary.LittleEndian.PutUint64(b[:], uint64(size))
	h.Write(b[:])
	for _, ck := range chunks {
		binary.LittleEndian.PutUint32(b[:4], ck.n)
		h.Write(b[:4])
		h.Write(ck.name[:])
	}
	var out [32]byte
	h.Sum(out[:0])
	var id [16]byte
	copy(id[:], out[:16])
	return id
}

// emptyID is an empty file's content id.
var emptyID = contentID(0, nil)

// complete counts a file whose bytes all went through its stream and whose
// after-read check passed (5.18.3): its chunks are applied to the index
// (5.11.8), and its content id is set.
func (s *Scan) complete(st *stream) {
	f := st.f
	if h := s.opt.Hooks; h != nil && h.Shuffle {
		time.Sleep(time.Duration(rand.Intn(3000)) * time.Microsecond)
	}
	s.applyMu.RLock()
	defer s.applyMu.RUnlock()
	if s.frozen {
		return // the dup log is being written from what was counted before
	}
	switch s.opt.Mode {
	case FilesOnly:
		var out [32]byte
		st.whole.Sum(out[:0])
		copy(f.cid[:], out[:16])
	case Full:
		chunks := st.cuts[0].chunks
		f.cid = contentID(f.m.size, chunks)
		for _, ck := range chunks {
			var name [16]byte
			copy(name[:], ck.name[:16])
			what, other, otherOff := s.idx.apply(&name, ck.n, f.id, f.key, ck.off, s.keyOf)
			n := int64(ck.n)
			switch what {
			case applyTook:
				o := s.ft.get(other)
				o.dupBytes.Add(n)
				o.addRun(otherOff, n)
				o.involved.Store(true)
				f.involved.Store(true)
			case applyDup:
				f.dupBytes.Add(n)
				f.addRun(ck.off, n)
				f.involved.Store(true)
				s.ft.get(other).involved.Store(true)
			}
		}
		s.c.chunks.Add(int64(len(chunks)))
		s.c.chunkBytes.Add(f.m.size)
	case Study:
		s.studyFile(f, st)
	}
	for _, ct := range st.cuts {
		ct.chunks = nil
	}
	f.state.Store(stDone)
	s.applied()
	s.checkMemory()
}

// applied counts one more file whose content is known, and runs the test
// hook once that many are.
func (s *Scan) applied() {
	n := s.c.applied.Add(1)
	if h := s.opt.Hooks; h != nil && h.AfterFiles > 0 && n >= int64(h.AfterFiles) && h.Pause != nil && s.hooked.CompareAndSwap(false, true) {
		h.Pause()
	}
}

func (s *Scan) keyOf(id uint32) uint64 { return s.ft.get(id).key }

// mergeRuns sorts a file's duplicate runs and joins adjacent ones, once,
// before the clone check (5.10.11).
func mergeRuns(rs []span) []span {
	sort.Slice(rs, func(i, j int) bool { return rs[i].off < rs[j].off })
	var out []span
	for _, r := range rs {
		if n := len(out); n > 0 && out[n-1].off+out[n-1].n >= r.off {
			if end := r.off + r.n; end > out[n-1].off+out[n-1].n {
				out[n-1].n = end - out[n-1].off
			}
			continue
		}
		out = append(out, r)
	}
	return out
}
