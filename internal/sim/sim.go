// Package sim pretends the source is a degraded SSD, for the demo and the
// tests. It is never used unless asked for (qclone --simulate degraded).
//
// The drive is modeled as one bandwidth server shared by all reads (what the
// controller and its error-correction engine can deliver in total) plus a
// floor on each read's own time (one read can only go so fast, however idle
// the drive). So n reads in flight deliver about min(n * OpRate, Bandwidth):
// more reads help until the drive saturates, which is the question qclone's
// tuner has to answer by measurement on a real drive.
//
// The bridged drive adds what a real path has in front of the drive: macOS
// cuts each read into commands of at most MaxTransfer bytes; the drive works
// on Slots commands at once and the rest wait in the host's queue, first come
// first served; and inside the drive, old and fresh data are served apart, so
// a fresh command that reaches the drive isn't held up by old ones, while one
// still waiting in the host's queue is.
package sim

import (
	"container/heap"
	"hash/fnv"
	"io"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"

	"qclone/internal/devstat"
	"qclone/internal/extent"
)

// Region is how one part of the drive behaves.
type Region struct {
	OpRate    float64       // bytes/s a single read can reach on its own
	Bandwidth float64       // bytes/s the whole drive can deliver to all reads together
	Overhead  time.Duration // fixed cost per read
}

// Profile maps files and offsets to regions.
type Profile struct {
	Fast, Slow Region
	RegionSize int64   // big files are split into regions this size
	SlowShare  float64 // share of a big file's regions that are slow
	OldMarker  string  // any path component starting with this marks the whole file slow

	BadEvery  int           // in slow regions, about one 4 KiB sector in this many can't be read (0: none)
	FailDelay time.Duration // how long a read that hits one takes to fail

	MaxTransfer int64 // the most bytes one command carries; a read is cut into commands this size (0: one command)
	Unpublished bool  // MaxTransfer isn't reported (Info.MaxRead is 0), as on the real drive v5 ran on
	Slots       int   // commands the drive works on at once; the rest wait in the host's queue (0: no limit)
	Apart       bool  // old and fresh data have bandwidth of their own inside the drive
}

// Degraded is the case qclone was built for: about 2 MB/s in old regions at rclone's
// default four transfers, and 500 MB/s in recently written ones. Whether a real
// drive's slow regions scale with more reads in flight is unknown; this one
// does, up to 8 MB/s.
func Degraded() Profile {
	return Profile{
		Fast:       Region{OpRate: 300e6, Bandwidth: 500e6, Overhead: 100 * time.Microsecond},
		Slow:       Region{OpRate: 0.6e6, Bandwidth: 8e6, Overhead: 2 * time.Millisecond},
		RegionSize: 32 << 20,
		SlowShare:  0.3,
		OldMarker:  "old",
	}
}

// Failing is Degraded with some sectors in its slow regions that can't be
// read at all, as on a drive past saving: for the rescue demo.
func Failing() Profile {
	p := Degraded()
	p.BadEvery = 6000
	p.FailDelay = 200 * time.Millisecond
	return p
}

// Bridged is a degraded SATA SSD behind a bridge, the shape of the drive v4
// ran on: reads cut into 64 KiB commands, 32 commands in the drive at once,
// old data at about 4 MB/s in all and never under 60 ms a command, fresh data
// at 400 MB/s, and the two served apart inside the drive.
func Bridged() Profile {
	return Profile{
		Fast:        Region{OpRate: 300e6, Bandwidth: 400e6, Overhead: 150 * time.Microsecond},
		Slow:        Region{OpRate: 4e6, Bandwidth: 4e6, Overhead: 60 * time.Millisecond},
		RegionSize:  32 << 20,
		SlowShare:   0.3,
		OldMarker:   "old",
		MaxTransfer: 64 << 10,
		Slots:       32,
		Apart:       true,
	}
}

// badSector says whether the 4 KiB sector at index i of the file named key is unreadable.
func (p Profile) badSector(key string, size, i int64) bool {
	if p.BadEvery <= 0 || p.RegionFor(key, size, i*4096) != p.Slow {
		return false
	}
	h := fnv.New32a()
	io.WriteString(h, key)
	var b [8]byte
	for k := range b {
		b[k] = byte(i >> (8 * k))
	}
	h.Write(b[:])
	h.Write([]byte("bad"))
	return h.Sum32()%uint32(p.BadEvery) == 0
}

// Model is the drive's queue in virtual time.
type Model struct {
	mu    sync.Mutex
	free  [2]time.Duration // when each bandwidth server is next idle: [0] all data, or fresh when served apart; [1] old, apart
	slots durations        // when each of the drive's busy command slots is next free (a heap, at most Profile.Slots)
	admit time.Duration    // when the last command got into the drive: the host's queue is first come, first served
}

// read returns when a read of n bytes in region r, issued at start, ends:
// cut into commands of p.MaxTransfer, all issued at once, it ends with its
// last one.
func (m *Model) read(p Profile, start time.Duration, r Region, n int) time.Duration {
	m.mu.Lock()
	defer m.mu.Unlock()
	end := start
	for left := n; ; {
		k := left
		if p.MaxTransfer > 0 && int64(k) > p.MaxTransfer {
			k = int(p.MaxTransfer)
		}
		end = max(end, m.command(p, start, r, k))
		if left -= k; left <= 0 {
			return end
		}
	}
}

// command schedules one command; the caller holds m.mu.
func (m *Model) command(p Profile, start time.Duration, r Region, n int) time.Duration {
	if p.Slots > 0 {
		start = max(start, m.admit)
		if len(m.slots) >= p.Slots {
			start = max(start, m.slots[0])
		}
		m.admit = start
	}
	k := 0
	if p.Apart && r == p.Slow {
		k = 1
	}
	m.free[k] = max(m.free[k], start) + secs(float64(n)/r.Bandwidth)
	end := max(start+r.Overhead+secs(float64(n)/r.OpRate), m.free[k])
	if p.Slots > 0 {
		if len(m.slots) >= p.Slots {
			m.slots[0] = end
			heap.Fix(&m.slots, 0)
		} else {
			heap.Push(&m.slots, end)
		}
	}
	return end
}

// durations is a min-heap.
type durations []time.Duration

func (h durations) Len() int            { return len(h) }
func (h durations) Less(i, j int) bool  { return h[i] < h[j] }
func (h durations) Swap(i, j int)       { h[i], h[j] = h[j], h[i] }
func (h *durations) Push(x interface{}) { *h = append(*h, x.(time.Duration)) }
func (h *durations) Pop() interface{} {
	old := *h
	x := old[len(old)-1]
	*h = old[:len(old)-1]
	return x
}

func secs(s float64) time.Duration { return time.Duration(s * float64(time.Second)) }

// RegionFor says how the read at off in the file named key (a path relative
// to its source root) behaves.
func (p Profile) RegionFor(key string, size, off int64) Region {
	if p.OldMarker != "" {
		for _, part := range strings.Split(filepath.ToSlash(key), "/") {
			if strings.HasPrefix(strings.ToLower(part), p.OldMarker) {
				return p.Slow
			}
		}
	}
	if p.RegionSize > 0 && size >= 2*p.RegionSize {
		h := fnv.New32a()
		io.WriteString(h, key)
		var b [8]byte
		idx := off / p.RegionSize
		for i := range b {
			b[i] = byte(idx >> (8 * i))
		}
		h.Write(b[:])
		if float64(h.Sum32()%1000) < p.SlowShare*1000 {
			return p.Slow
		}
	}
	return p.Fast
}

// Drive is a simulated source disk: Device (a solid-state one) or HDD.
type Drive interface {
	devstat.Source
	ReadAt(key string, size int64, f io.ReaderAt, buf []byte, off int64) (int, error)
}

// Mapper is a simulated disk that says where each file sits on it.
type Mapper interface {
	Extents(key string, size int64) []extent.Extent
}

// Device runs the model in real time and counts what it did, so it can stand
// in for the source disk in the display.
type Device struct {
	p     Profile
	m     Model
	start time.Time

	mu    sync.Mutex
	stats devstat.Stats
}

// NewDevice starts a simulated drive.
func NewDevice(p Profile) *Device { return &Device{p: p, start: time.Now()} }

// ReadAt reads from f as the simulated drive would: the bytes are real, the
// time taken is the model's.
func (d *Device) ReadAt(key string, size int64, f io.ReaderAt, buf []byte, off int64) (int, error) {
	for i := off / 4096; i*4096 < off+int64(len(buf)); i++ {
		if d.p.badSector(key, size, i) {
			time.Sleep(d.p.FailDelay)
			d.mu.Lock()
			d.stats.ReadErrors++
			d.mu.Unlock()
			return 0, syscall.EIO
		}
	}
	r := d.p.RegionFor(key, size, off)
	issued := time.Now()
	end := d.m.read(d.p, issued.Sub(d.start), r, len(buf))
	n, err := f.ReadAt(buf, off)
	if wait := time.Until(d.start.Add(end)); wait > 0 {
		time.Sleep(wait)
	}
	took := time.Since(issued)
	d.mu.Lock()
	d.stats.ReadBytes += uint64(n)
	ops := 1
	if t := d.p.MaxTransfer; t > 0 && n > 0 {
		ops = int((int64(n) + t - 1) / t)
	}
	d.stats.ReadOps += uint64(ops)
	d.stats.ReadTime += took * time.Duration(ops)
	d.mu.Unlock()
	return n, err
}

// Info implements devstat.Source.
func (d *Device) Info() devstat.Info {
	return devstat.Info{Name: "sim0", Model: "simulated degraded SSD", Interconnect: "simulated", Medium: "Solid State", MaxRead: d.maxRead(), Simulated: true}
}

func (d *Device) maxRead() int64 {
	if d.p.Unpublished {
		return 0
	}
	return d.p.MaxTransfer
}

// Stats implements devstat.Source.
func (d *Device) Stats() (devstat.Stats, error) {
	d.mu.Lock()
	defer d.mu.Unlock()
	return d.stats, nil
}

// Close implements devstat.Source.
func (d *Device) Close() {}
