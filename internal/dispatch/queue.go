package dispatch

import (
	"container/heap"
	"sync"
	"time"
	"unsafe"
)

// gate admits up to limit workers at once; the limit can change at any time.
// Lowering it doesn't interrupt anyone: the extra workers finish their chunk
// and then wait.
type gate struct {
	mu       sync.Mutex
	cond     *sync.Cond
	limit    int
	inflight int
	open     bool
}

func newGate(limit int) *gate {
	g := &gate{limit: limit}
	g.cond = sync.NewCond(&g.mu)
	return g
}

func (g *gate) acquire() {
	g.mu.Lock()
	for !g.open && g.inflight >= g.limit {
		g.cond.Wait()
	}
	g.inflight++
	g.mu.Unlock()
}

func (g *gate) release() {
	g.mu.Lock()
	g.inflight--
	g.mu.Unlock()
	g.cond.Signal()
}

func (g *gate) setLimit(n int) {
	g.mu.Lock()
	changed := n != g.limit
	g.limit = n
	g.mu.Unlock()
	if changed {
		g.cond.Broadcast()
	}
}

// openAll lets everyone through, so workers can drain the queue on cancel.
func (g *gate) openAll() {
	g.mu.Lock()
	g.open = true
	g.mu.Unlock()
	g.cond.Broadcast()
}

// windowPatience is how long the queue waits for the walk to fill its window
// before handing out a file from a partial one.
const windowPatience = 500 * time.Millisecond

// Queue sits between the walk and the dispatcher. It hands out, from the
// next `window` files the walk has found, the one with the lowest key: in
// hash order the key is a hash of the path, so files come out scattered
// across folders; otherwise it's the order found, and the window is 1. The
// walk can run ahead without limit, so the totals are known early.
type Queue struct {
	mu       sync.Mutex
	fifo     []*File
	head     int
	win      fileHeap
	window   int
	closed   bool
	lastPush time.Time
	kick     chan struct{} // nudges the dispatcher: a file arrived, or the walk ended
}

// NewQueue is a queue on its own (copy mode's spinning source reads from one
// without the dispatcher).
func NewQueue(window int) *Queue {
	q := &Queue{}
	q.init(window)
	return q
}

func (q *Queue) init(window int) {
	if window < 1 {
		window = 1
	}
	q.window = window
	q.kick = make(chan struct{}, 1)
}

func (q *Queue) nudge() {
	select {
	case q.kick <- struct{}{}:
	default:
	}
}

// Kick is signaled when a file arrives or the walk ends.
func (q *Queue) Kick() <-chan struct{} { return q.kick }

// Push adds a file the walk found.
func (q *Queue) Push(f *File) {
	q.mu.Lock()
	q.fifo = append(q.fifo, f)
	q.lastPush = time.Now()
	q.mu.Unlock()
	q.nudge()
}

// Close: the walk has ended (or the run was stopped).
func (q *Queue) Close() {
	q.mu.Lock()
	q.closed = true
	q.mu.Unlock()
	q.nudge()
}

// TryPop returns the next file if one may go now. done means the walk has
// ended and nothing is left. While the walk is still finding files it holds
// out for a full window, unless nothing new has turned up for a moment.
func (q *Queue) TryPop(now time.Time) (f *File, done bool) {
	q.mu.Lock()
	defer q.mu.Unlock()
	for len(q.win) < q.window && q.head < len(q.fifo) {
		heap.Push(&q.win, q.fifo[q.head])
		q.fifo[q.head] = nil
		q.head++
	}
	if q.head > 4096 && q.head*2 > len(q.fifo) {
		q.fifo = append(q.fifo[:0], q.fifo[q.head:]...)
		q.head = 0
	}
	if len(q.win) == 0 {
		return nil, q.closed && q.head == len(q.fifo)
	}
	if len(q.win) < q.window && !q.closed && now.Sub(q.lastPush) < windowPatience {
		return nil, false
	}
	return heap.Pop(&q.win).(*File), false
}

type fileHeap []*File

func (h fileHeap) Len() int { return len(h) }
func (h fileHeap) Less(i, j int) bool {
	if h[i].Key != h[j].Key {
		return h[i].Key < h[j].Key
	}
	return h[i].Seq < h[j].Seq
}
func (h fileHeap) Swap(i, j int)       { h[i], h[j] = h[j], h[i] }
func (h *fileHeap) Push(x interface{}) { *h = append(*h, x.(*File)) }
func (h *fileHeap) Pop() interface{} {
	old := *h
	f := old[len(old)-1]
	old[len(old)-1] = nil
	*h = old[:len(old)-1]
	return f
}

// AlignedBuf returns n bytes of *buf, growing it as needed, starting on a
// 16 KiB boundary so uncached I/O can go straight to the disk.
func AlignedBuf(buf *[]byte, n int) []byte {
	const align = 16 << 10
	if cap(*buf) < n {
		size := 1 << 16
		for size < n {
			size <<= 1
		}
		raw := make([]byte, size+align)
		off := 0
		if r := int(uintptr(unsafe.Pointer(&raw[0])) % align); r != 0 {
			off = align - r
		}
		*buf = raw[off : off+size]
	}
	return (*buf)[:n]
}
