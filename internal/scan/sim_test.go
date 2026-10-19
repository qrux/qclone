package scan

import (
	"errors"
	"fmt"
	"io"
	"path/filepath"
	"reflect"
	"sort"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"

	"qclone/internal/extent"
	"qclone/internal/sim"
)

// read is one read a simulated disk served.
type readRec struct {
	key  string
	off  int64
	n    int
	at   time.Time
	disk string
}

type readLog struct {
	mu    sync.Mutex
	reads []readRec
}

func (l *readLog) add(r readRec) {
	l.mu.Lock()
	l.reads = append(l.reads, r)
	l.mu.Unlock()
}

// recHDD is a simulated spinning disk that records its reads.
type recHDD struct {
	*sim.HDD
	name string
	log  *readLog
}

func (d recHDD) ReadAt(key string, size int64, f io.ReaderAt, b []byte, off int64) (int, error) {
	d.log.add(readRec{key, off, len(b), time.Now(), d.name})
	return d.HDD.ReadAt(key, size, f, b, off)
}

// recSSD is a simulated solid-state disk that records its reads, and fails
// every read of fail's bytes.
type recSSD struct {
	*sim.Device
	log  *readLog
	fail func(key string, off int64, n int) bool
}

func (d recSSD) ReadAt(key string, size int64, f io.ReaderAt, b []byte, off int64) (int, error) {
	d.log.add(readRec{key, off, len(b), time.Now(), "ssd"})
	if d.fail != nil && d.fail(key, off, len(b)) {
		return 0, syscall.EIO
	}
	return d.Device.ReadAt(key, size, f, b, off)
}

// spinTree is files scattered over a simulated disk.
func spinTree(t *testing.T, root string, n int) {
	t.Helper()
	for i := 0; i < n; i++ {
		write(t, filepath.Join(root, fmt.Sprintf("d%d", i%4), fmt.Sprintf("f%03d.bin", i)), gen(uint64(100+i), 150_000+i*1000))
	}
}

// A spinning disk (10.9): files are read in ascending device order of their
// first byte, and the head travels no more than 1.5 sweeps.
func TestSpinningDiskOrder(t *testing.T) {
	base := t.TempDir()
	root := filepath.Join(base, "tree")
	spinTree(t, root, 40)
	p := fastSpinning()
	// One piece a file: the scan reads a file whole, so a fragmented file
	// costs a seek per extra piece, which it accepts (5.7.4); the head's
	// travel is checked on files in one piece.
	p.FragEvery = 0
	probe := sim.NewHDD(p)
	log := &readLog{}
	d := recHDD{sim.NewHDD(p), "a", log}
	o := opts(newRecorder(t, root), t.TempDir(), root)
	o.Sim = map[int]sim.Drive{0: d}
	s, res, term, err := run(t, o)
	if err != nil || res.Code != 0 {
		t.Fatalf("%v, exit %d\n%s", err, res.Code, term)
	}
	if !s.groups[0].hdd {
		t.Fatal("the simulated spinning disk wasn't read as one")
	}
	firstAt := map[string]bool{}
	var starts []int64
	for _, r := range log.reads {
		if r.off != 0 || firstAt[r.key] {
			continue
		}
		firstAt[r.key] = true
		starts = append(starts, probe.Extents(r.key, sizeOf(t, r.key))[0].Physical)
	}
	if len(starts) != 40 {
		t.Errorf("%d files read, want 40", len(starts))
	}
	if !sort.SliceIsSorted(starts, func(i, j int) bool { return starts[i] < starts[j] }) {
		t.Errorf("files not read in disk order: %v", starts)
	}
	if _, travel := d.Seeks(); travel > p.Size*3/2 {
		t.Errorf("the head traveled %d, over 1.5 sweeps of %d", travel, p.Size)
	}
}

// A stall (a read past 500 ms) defers its file; the second pass, one read
// at a time with ordinary patience, reads it, and it's counted. Reads in
// flight behind the weak spot stall with it, as on a real drive, so their
// files are deferred too.
func TestSpinningStall(t *testing.T) {
	base := t.TempDir()
	root := filepath.Join(base, "tree")
	spinTree(t, root, 40)
	p := fastSpinning()
	probe := sim.NewHDD(p)
	stalled := filepath.Join(root, "d1", "f005.bin")
	es := probe.Extents(stalled, sizeOf(t, stalled))
	p.Weak = []sim.Weak{{At: es[0].Physical, Len: 8192, Stall: 100 * time.Second, Fails: 0}} // 1 s at this scale
	d := recHDD{sim.NewHDD(p), "a", &readLog{}}
	o := opts(newRecorder(t, root), t.TempDir(), root)
	o.Sim = map[int]sim.Drive{0: d}
	o.DupLog = filepath.Join(t.TempDir(), "dup.jsonl")
	s, res, term, err := run(t, o)
	if err != nil || res.Code != 0 {
		t.Fatalf("%v, exit %d\n%s", err, res.Code, term)
	}
	g := s.groups[0]
	if n := g.deferred.Load(); n < 1 || n > hddReaders || g.stalls.Load() < 1 {
		t.Errorf("%d deferred, %d stalls; want the stalled file (and at most the reads behind it)", n, g.stalls.Load())
	}
	if g.problemNow() == "" {
		t.Error("a stall didn't put the disk in the problem state")
	}
	if ft := footerCounts(t, o.DupLog); ft.Inodes != 40 {
		t.Errorf("%d files counted, want 40: the deferred ones too", ft.Inodes)
	}
}

func sizeOf(t *testing.T, p string) int64 {
	var st syscall.Stat_t
	if err := syscall.Stat(p, &st); err != nil {
		t.Fatal(err)
	}
	return st.Size
}

// A degraded SSD (10.9): the scan's reads go through copy mode's lanes (slow
// reads seen, the slow lane used), the hold never holds more than H, the
// files open never exceed N (4 with 64 MiB reads and a 1 GiB hold), and the
// counts are those of a plain read of the same files.
func TestDegradedSSD(t *testing.T) {
	base := t.TempDir()
	root := filepath.Join(base, "tree")
	for i := 0; i < 12; i++ {
		write(t, filepath.Join(root, "old", fmt.Sprintf("o%02d.bin", i)), gen(uint64(200+i), 300_000))
		write(t, filepath.Join(root, "new", fmt.Sprintf("n%02d.bin", i)), gen(uint64(200+i), 300_000)) // same bytes: copies
	}
	plainLog := filepath.Join(t.TempDir(), "plain.jsonl")
	o := opts(newRecorder(t, root), t.TempDir(), root)
	o.DupLog = plainLog
	if _, _, _, err := run(t, o); err != nil {
		t.Fatal(err)
	}
	log := &readLog{}
	dev := &recSSD{Device: sim.NewDevice(sim.Degraded()), log: log}
	o = opts(newRecorder(t, root), t.TempDir(), root)
	o.Sim = map[int]sim.Drive{0: dev}
	o.Chunk = 64 << 20
	o.DupLog = filepath.Join(t.TempDir(), "dup.jsonl")
	var maxOpen, maxSlow int
	var s *Scan
	o.Hooks = &Hooks{Tick: func(sc *Scan) {
		s = sc
		d := sc.groups[0].d
		st := d.Stats(time.Now())
		maxOpen = max(maxOpen, d.OpenFiles())
		maxSlow = max(maxSlow, st.InSlow+st.Stuck)
	}}
	_, res, term, err := run(t, o)
	if err != nil || res.Code != 0 {
		t.Fatalf("%v, exit %d\n%s", err, res.Code, term)
	}
	g := s.groups[0]
	if g.hdd || g.openCap != 4 {
		t.Errorf("hdd %v, open-files cap %d; want an SSD capped at 4", g.hdd, g.openCap)
	}
	if maxOpen > 4 {
		t.Errorf("%d files open at once, over N = 4", maxOpen)
	}
	if s.holdPeak.Load() > s.hold {
		t.Errorf("the hold peaked at %d, over H = %d", s.holdPeak.Load(), s.hold)
	}
	if maxSlow == 0 {
		t.Error("no read was ever slow or in the slow lane: the lanes didn't run")
	}
	if !sameContents(t, plainLog, o.DupLog) {
		t.Error("the degraded drive's counts differ from a plain read's")
	}
}

// sameContents: two dup logs hold the same entries and the same footer
// counts (times aside).
func sameContents(t *testing.T, a, b string) bool {
	la, lb := logLines(t, a), logLines(t, b)
	if len(la) != len(lb) {
		return false
	}
	for i := range la {
		for _, k := range []string{"started", "stopped", "roots"} {
			delete(la[i], k)
			delete(lb[i], k)
		}
	}
	return reflect.DeepEqual(la[1:], lb[1:])
}

// A sector that never reads is one error, with no narrowing down (10.9).
func TestUnreadableSector(t *testing.T) {
	base := t.TempDir()
	root := filepath.Join(base, "tree")
	write(t, filepath.Join(root, "bad.bin"), gen(300, 1<<20))
	write(t, filepath.Join(root, "good.bin"), gen(301, 1<<20))
	dev := &recSSD{Device: sim.NewDevice(sim.Degraded()), log: &readLog{}, fail: func(key string, off int64, n int) bool {
		return strings.HasSuffix(key, "bad.bin") && off <= 500_000 && 500_000 < off+int64(n)
	}}
	out := t.TempDir()
	o := opts(newRecorder(t, root), out, root)
	o.Sim = map[int]sim.Drive{0: dev}
	s, res, _, err := run(t, o)
	if err != nil {
		t.Fatal(err)
	}
	if res.Code != 1 || s.errs.Count() != 1 || s.c.unreadable.Load() != 1 {
		t.Errorf("exit %d, %d errors, %d unreadable; want 1, 1, 1", res.Code, s.errs.Count(), s.c.unreadable.Load())
	}
}

// Several roots (10.10): on two simulated disks they're read at the same
// time (their reads interleave); on one, one after the other. The counts
// are the same either way, and with one group delayed.
func TestSeveralRoots(t *testing.T) {
	base := t.TempDir()
	r1, r2 := filepath.Join(base, "one"), filepath.Join(base, "two")
	spinTree(t, r1, 16)
	spinTree(t, r2, 16)
	var logs []string
	for _, c := range []struct {
		name     string
		together bool
		delay    bool
	}{{"two disks", true, false}, {"one disk", false, false}, {"two disks, one delayed", true, true}} {
		rl := &readLog{}
		a := recHDD{sim.NewHDD(fastSpinning()), "a", rl}
		b := a
		if c.together {
			b = recHDD{sim.NewHDD(fastSpinning()), "b", rl}
		}
		o := opts(newRecorder(t, base), t.TempDir(), r1, r2)
		o.Sim = map[int]sim.Drive{0: a, 1: b}
		o.DupLog = filepath.Join(t.TempDir(), "dup.jsonl")
		if c.delay {
			o.Hooks = &Hooks{Delay: func(g int) {
				if g == 1 {
					time.Sleep(200 * time.Millisecond)
				}
			}}
		}
		s, res, term, err := run(t, o)
		if err != nil || res.Code != 0 {
			t.Fatalf("%s: %v, exit %d\n%s", c.name, err, res.Code, term)
		}
		if want := map[bool]int{true: 2, false: 1}[c.together]; len(s.groups) != want {
			t.Errorf("%s: %d disk groups, want %d", c.name, len(s.groups), want)
		}
		// Interleaving: a read of root 2 between the first and last of root 1.
		var first1, last1 time.Time
		inter := false
		for _, r := range rl.reads {
			if strings.HasPrefix(r.key, r1+"/") {
				if first1.IsZero() {
					first1 = r.at
				}
				last1 = r.at
			}
		}
		for _, r := range rl.reads {
			if strings.HasPrefix(r.key, r2+"/") && r.at.After(first1) && r.at.Before(last1) {
				inter = true
			}
		}
		if c.together && !c.delay && !inter {
			t.Errorf("%s: the two disks weren't read at the same time", c.name)
		}
		if !c.together && inter {
			t.Errorf("%s: two roots on one disk were read at the same time", c.name)
		}
		logs = append(logs, o.DupLog)
	}
	for _, l := range logs[1:] {
		if !sameContents(t, logs[0], l) {
			t.Error("the dup log differs between the arrangements")
		}
	}
}

var _ = errors.New
var _ extent.Extent
