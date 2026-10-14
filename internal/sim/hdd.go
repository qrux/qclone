package sim

// HDD is a simulated spinning disk (spec v6.2 9.6): one actuator, so reads
// are served one at a time, the queued one nearest the head first, as a
// drive's command queue (NCQ) does; a seek that costs more the further
// the head goes,
// plus half a revolution; reading through a short gap instead of seeking; and
// weak sectors that stall the whole queue while the drive retries, then fail
// or come back. Each file sits at a place on the disk worked out from its
// name, so the disk's order is not the copy's order; some files are in two
// pieces. Like Device, the bytes are the real file's; only the time is
// modeled.

import (
	"hash/fnv"
	"io"
	"math"
	"sync"
	"syscall"
	"time"

	"qclone/internal/devstat"
	"qclone/internal/extent"
)

// HDDProfile is how the simulated disk behaves.
type HDDProfile struct {
	Size      int64         // bytes on the disk
	Rate      float64       // bytes/s read in sequence
	SeekMin   time.Duration // the shortest seek
	SeekMax   time.Duration // across the whole disk
	Rotation  time.Duration // one revolution: a seek waits half of one on average
	Near      int64         // a gap forward this short is read through, not sought over
	FragEvery int           // about one file in this many is in two pieces (0: none)
	Weak      []Weak
	Scale     float64 // modeled time is multiplied by this (tests run faster)
}

// Weak is a stretch of the disk that stalls each read touching it.
type Weak struct {
	At, Len int64         // device offsets
	Stall   time.Duration // how long each read touching it takes (the drive's retries)
	Fails   int           // reads that fail before one succeeds; -1: they all fail
}

// Spinning is a 7,200 rpm disk of 4 TB, at full speed (Scale 1).
func Spinning() HDDProfile {
	return HDDProfile{
		Size: 4e12, Rate: 150e6,
		SeekMin: 1 * time.Millisecond, SeekMax: 15 * time.Millisecond,
		Rotation: 8333 * time.Microsecond, Near: 2 << 20,
		FragEvery: 5, Scale: 1,
	}
}

// HDD is the simulated disk.
type HDD struct {
	p HDDProfile

	mu       sync.Mutex
	cond     *sync.Cond
	busy     bool             // the actuator is serving a read
	queue    map[*int64]int64 // reads waiting, by where they start
	head     int64
	attempts map[int]int // reads that touched each weak stretch
	seeks    int64
	travel   int64

	statsMu sync.Mutex // the counters never wait for the actuator, as a real disk's don't
	stats   devstat.Stats
}

// NewHDD makes a simulated spinning disk.
func NewHDD(p HDDProfile) *HDD {
	if p.Scale <= 0 {
		p.Scale = 1
	}
	d := &HDD{p: p, attempts: map[int]int{}, queue: map[*int64]int64{}}
	d.cond = sync.NewCond(&d.mu)
	return d
}

// next is the queued read the drive serves next: the nearest to the head,
// either way, as a drive's queue picks the shortest access. The caller
// holds d.mu.
func (d *HDD) next() *int64 {
	var best *int64
	var bestDist int64
	for id, at := range d.queue {
		dist := at - d.head
		if dist < 0 {
			dist = -dist
		}
		if best == nil || dist < bestDist {
			best, bestDist = id, dist
		}
	}
	return best
}

func (d *HDD) hash(key string, salt byte) uint64 {
	h := fnv.New64a()
	io.WriteString(h, key)
	h.Write([]byte{salt})
	return h.Sum64()
}

// Extents says where the file named key, of size bytes, sits on the disk.
func (d *HDD) Extents(key string, size int64) []extent.Extent {
	if size <= 0 {
		return nil
	}
	room := d.p.Size - size
	place := func(salt byte) int64 { return int64(d.hash(key, salt)%uint64(room/4096)) * 4096 }
	if d.p.FragEvery > 0 && size >= 8192 && d.hash(key, 'f')%uint64(d.p.FragEvery) == 0 {
		half := (size / 2) &^ 4095
		return []extent.Extent{{Logical: 0, Physical: place(1), Length: half}, {Logical: half, Physical: place(2), Length: size - half}}
	}
	return []extent.Extent{{Logical: 0, Physical: place(1), Length: size}}
}

// lba is the device offset of byte off of the file, and how many bytes
// follow it there.
func (d *HDD) lba(es []extent.Extent, off int64) (int64, int64) {
	for _, e := range es {
		if off >= e.Logical && off < e.Logical+e.Length {
			return e.Physical + off - e.Logical, e.Logical + e.Length - off
		}
	}
	return 0, math.MaxInt64
}

// cost is the time to move the head to at and read n bytes; the caller holds d.mu.
func (d *HDD) cost(at, n int64) time.Duration {
	var t time.Duration
	switch gap := at - d.head; {
	case gap == 0:
	case gap > 0 && gap <= d.p.Near:
		t += secs(float64(gap) / d.p.Rate) // read through it
	default:
		dist := math.Abs(float64(gap))
		t += d.p.SeekMin + time.Duration(float64(d.p.SeekMax-d.p.SeekMin)*math.Sqrt(dist/float64(d.p.Size))) + d.p.Rotation/2
		d.seeks++
		d.travel += int64(dist)
	}
	d.head = at + n
	return t + secs(float64(n)/d.p.Rate)
}

// ReadAt reads as the simulated disk would: one read at a time, each costing
// its seek, its rotation and its transfer, and a weak stretch stalling it.
func (d *HDD) ReadAt(key string, size int64, f io.ReaderAt, buf []byte, off int64) (int, error) {
	es := d.Extents(key, size)
	first, _ := d.lba(es, off)
	id := new(int64)
	d.mu.Lock()
	d.queue[id] = first
	for d.busy || d.next() != id {
		d.cond.Wait()
	}
	delete(d.queue, id)
	d.busy = true
	defer func() {
		d.mu.Lock()
		d.busy = false
		d.mu.Unlock()
		d.cond.Broadcast()
	}()
	defer d.mu.Unlock()
	start := time.Now()
	var t time.Duration
	var fail error
	for at, left := off, int64(len(buf)); left > 0; {
		lba, run := d.lba(es, at)
		k := min(left, run)
		t += d.cost(lba, k)
		for i, w := range d.p.Weak {
			if lba < w.At+w.Len && w.At < lba+k {
				t += w.Stall
				d.attempts[i]++
				if w.Fails < 0 || d.attempts[i] <= w.Fails {
					fail = syscall.EIO
				}
			}
		}
		at += k
		left -= k
	}
	d.mu.Unlock() // the actuator stays busy; others may queue meanwhile
	n, err := f.ReadAt(buf, off)
	time.Sleep(time.Duration(float64(t)*d.p.Scale) - time.Since(start))
	d.mu.Lock()
	took := time.Since(start)
	d.statsMu.Lock()
	defer d.statsMu.Unlock()
	if fail != nil {
		d.stats.ReadErrors++
		return 0, fail
	}
	d.stats.ReadBytes += uint64(n)
	d.stats.ReadOps++
	d.stats.ReadTime += took
	return n, err
}

// Seeks is how many times the head has sought, and how far it has gone.
func (d *HDD) Seeks() (int64, int64) {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.seeks, d.travel
}

// Info implements devstat.Source.
func (d *HDD) Info() devstat.Info {
	return devstat.Info{Name: "sim0", Model: "simulated spinning disk", Interconnect: "simulated", Medium: "Rotational", Simulated: true}
}

// Stats implements devstat.Source.
func (d *HDD) Stats() (devstat.Stats, error) {
	d.statsMu.Lock()
	defer d.statsMu.Unlock()
	return d.stats, nil
}

// Close implements devstat.Source.
func (d *HDD) Close() {}

// WeakSpinning is Spinning, made small (2 GiB) so the demo's files fill
// much of it, with 24 weak stretches spread evenly over it, for the demo of
// the three phases: most stall and then read on a later try; one in six
// never reads.
func WeakSpinning() HDDProfile {
	p := Spinning()
	p.Size = 2 << 30
	for i := int64(0); i < 24; i++ {
		fails := 1
		if i%6 == 0 {
			fails = -1
		}
		p.Weak = append(p.Weak, Weak{At: (i*(p.Size/24) + 1<<20) &^ 4095, Len: 64 << 10, Stall: 1500 * time.Millisecond, Fails: fails})
	}
	return p
}
