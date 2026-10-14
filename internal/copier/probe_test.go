package copier

import (
	"context"
	"fmt"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"qclone/internal/plan"
	"qclone/internal/sim"
	"qclone/internal/tuner"
)

// With no --chunk, a read is the largest the source disk takes in one
// command: at most 256 KiB, in whole 4 KiB, at least 16 KiB.
func TestChunkIsOneCommand(t *testing.T) {
	base := t.TempDir()
	src := filepath.Join(base, "s")
	makeTree(t, src, []spec{{"f.bin", 100, 0}})
	withMax := func(n int64) *sim.Device {
		p := sim.Degraded()
		p.MaxTransfer = n
		return sim.NewDevice(p)
	}
	for _, c := range []struct {
		name  string
		chunk int
		dev   *sim.Device
		want  int
		how   string
	}{
		{"bridge of 64K", 0, sim.NewDevice(sim.Bridged()), 64 << 10, "disk"},
		{"no limit known", 0, sim.NewDevice(sim.Degraded()), 256 << 10, "default"},
		{"disk takes 1M", 0, withMax(1 << 20), 256 << 10, "disk"},
		{"odd limit", 0, withMax(100<<10 + 3), 100 << 10, "disk"},
		{"tiny limit", 0, withMax(6000), 16 << 10, "disk"},
		{"--chunk given", 1 << 20, sim.NewDevice(sim.Bridged()), 1 << 20, "set"},
	} {
		o := opts(filepath.Join(base, "e.txt"))
		o.Chunk, o.Sim = c.chunk, c.dev
		p, err := plan.Resolve([]string{src + "/", filepath.Join(base, "d")})
		if err != nil {
			t.Fatal(err)
		}
		s := New(p, o).Snapshot()
		if s.Chunk != c.want || s.ChunkHow != c.how {
			t.Errorf("%s: chunk %d (%s); want %d (%s)", c.name, s.Chunk, s.ChunkHow, c.want, c.how)
		}
	}
}

// Slow work never gets the reserve: 8 slots, or half a queue of 16 or less.
func TestReserve(t *testing.T) {
	for q, want := range map[int64]int64{1: 0, 2: 1, 5: 2, 8: 4, 12: 6, 16: 8, 17: 8, 32: 8, 256: 8} {
		if got := reserve(q); got != want {
			t.Errorf("reserve(%d) = %d; want %d", q, got, want)
		}
	}
	base := t.TempDir()
	src := filepath.Join(base, "s")
	makeTree(t, src, []spec{{"f.bin", 100, 0}})
	p, err := plan.Resolve([]string{src + "/", filepath.Join(base, "d")})
	if err != nil {
		t.Fatal(err)
	}
	o := opts(filepath.Join(base, "e.txt"))
	o.SlowLane = 64
	e := New(p, o)
	for q, want := range map[int]int64{32: 24, 16: 8, 8: 4, 2: 1, 1: 0} {
		e.setQueue(q, "set")
		if r := e.slowLane.Load(); r > want {
			t.Errorf("queue %d: slow lane up to %d; want at most %d", q, r, want)
		}
	}
}

// Every file is judged slow at first: for the first 400 ms the drive takes
// 100 ms a read (as a busy drive does, whatever the data). After that, the
// b- files read in 2 ms; the a- files stay old. Everything is explored early,
// so slow work fills the queue but for the reserve, whose probes find the b-
// files fresh again: they're done long before the slow lane would have
// reached them (without probes, about 1.8 s), while the a- files are still
// grinding.
func TestProbesFindMisjudgedFiles(t *testing.T) {
	base := t.TempDir()
	src := filepath.Join(base, "s")
	var specs []spec
	for i := 0; i < 6; i++ {
		specs = append(specs, spec{fmt.Sprintf("a-%d.bin", i), 16 << 16, 0}, spec{fmt.Sprintf("b-%d.bin", i), 16 << 16, 0})
	}
	makeTree(t, src, specs)
	const busy = 400 * time.Millisecond
	var t0 time.Time
	d := newDrive(func(s string, _ int64) bool { return strings.HasPrefix(s, "a-") || time.Since(t0) < busy },
		100*time.Millisecond, 2*time.Millisecond, 0)
	var mu sync.Mutex
	var bDone, aDone time.Duration
	var fresh int64
	dst := filepath.Join(base, "d")
	t0 = time.Now()
	e := runPolled(t, []string{src + "/", dst}, lanes(filepath.Join(base, "e.txt"), 4, 2, 8, plan.OrderDFS), d.read, func(at time.Time, s Snapshot) {
		mu.Lock()
		defer mu.Unlock()
		aLeft, bLeft := false, false
		for _, a := range s.Active {
			aLeft = aLeft || strings.HasPrefix(a.Show, "a-")
			bLeft = bLeft || strings.HasPrefix(a.Show, "b-")
		}
		if !bLeft && bDone == 0 {
			bDone = at.Sub(t0)
		}
		if !aLeft && aDone == 0 && s.FilesDone > 0 {
			aDone = at.Sub(t0)
		}
		fresh = max(fresh, s.ProbedFresh)
	})
	checkRun(t, e, 12, src, dst)
	if aDone == 0 { // the run ended between polls
		aDone = time.Since(t0)
	}
	t.Logf("b- files done at %v, a- files at %v; %d probes came back fresh", bDone.Round(time.Millisecond), aDone.Round(time.Millisecond), fresh)
	if fresh < 1 {
		t.Error("no probe came back fresh")
	}
	if bDone == 0 || bDone > busy+900*time.Millisecond {
		t.Errorf("the b- files were done at %v; probes should have found them fresh soon after %v", bDone, busy)
	}
	if aDone < bDone+400*time.Millisecond {
		t.Errorf("the a- files were done at %v, too soon after the b- files (%v) for this to show anything", aDone, bDone)
	}
}

// On the bridged drive (64 KiB commands, 32 in the drive, macOS's queue in
// front), reads of one command each never queue in macOS, so fresh files are
// judged by the drive, not by the wait behind old reads: none is ever
// quarantined, while every old one is.
func TestBridgedDriveKeepsFreshFresh(t *testing.T) {
	base := t.TempDir()
	src := filepath.Join(base, "s")
	var specs []spec
	for i := 0; i < 12; i++ {
		specs = append(specs, spec{fmt.Sprintf("old/%02d.bin", i), 8 << 16, 0})
	}
	for i := 0; i < 16; i++ {
		specs = append(specs, spec{fmt.Sprintf("new/%02d.bin", i), 32 << 16, 0})
	}
	makeTree(t, src, specs)
	o := opts(filepath.Join(base, "e.txt"))
	o.Chunk, o.Sim, o.Order = 0, sim.NewDevice(sim.Bridged()), plan.OrderHash
	var mu sync.Mutex
	marked := map[string]bool{}
	dst := filepath.Join(base, "d")
	e := runPolled(t, []string{src + "/", dst}, o, nil, func(_ time.Time, s Snapshot) {
		mu.Lock()
		defer mu.Unlock()
		for _, a := range s.Active {
			if a.Quarantined {
				marked[a.Show] = true
			}
		}
	})
	checkRun(t, e, 28, src, dst)
	s := e.Snapshot()
	var old, fresh []string
	for name := range marked {
		if strings.HasPrefix(name, "old/") {
			old = append(old, name)
		} else {
			fresh = append(fresh, name)
		}
	}
	t.Logf("chunk %d (%s); quarantined: %d old, %d fresh", s.Chunk, s.ChunkHow, len(old), len(fresh))
	if s.Chunk != 64<<10 {
		t.Errorf("chunk %d; want the bridge's 64K", s.Chunk)
	}
	if len(fresh) > 0 {
		t.Errorf("fresh files quarantined: %v", fresh)
	}
	if len(old) < 6 {
		t.Errorf("only %d of 12 old files were quarantined", len(old))
	}
}

// A drive that serves one read at a time, 20 ms each: its total is fixed, so
// giving the slow lane more slots only takes them from the tries. R's tuner
// is judged on every read, so it sees no gain and keeps R at 4; judged on the
// slow lane's reads alone it took the tries' share and called it a gain
// (4 -> 8 here, about +100%). The copy (60 MiB, over 10 s of work, so the
// tuners don't hold for the end) stops once R's first test is decided.
func TestSlowLaneCantWinByStarvingTries(t *testing.T) {
	base := t.TempDir()
	src := filepath.Join(base, "s")
	var specs []spec
	for i := 0; i < 60; i++ {
		specs = append(specs, spec{fmt.Sprintf("a-%02d.bin", i), 16 << 16, 0})
	}
	makeTree(t, src, specs)
	o := opts(filepath.Join(base, "e.txt"))
	o.Queue, o.Chunk, o.RegionSize, o.Order = 16, 64<<10, 256<<10, plan.OrderDFS // 4 regions a file, 4 chunks a region
	p, err := plan.Resolve([]string{src + "/", filepath.Join(base, "d")})
	if err != nil {
		t.Fatal(err)
	}
	e := New(p, o)
	cfg := slowTunerConfig(maxQueue)
	// Settle past a read's wait (16 x 20 ms); after a start with nothing slow
	// yet ("starved"), back in 0.5 s.
	cfg.Window, cfg.Settle, cfg.Recheck = time.Second, 500*time.Millisecond, 3*time.Second
	e.slowTuner = tuner.New(cfg, 4, false)
	e.setQueue(16, "set")
	one := make(chan struct{}, 1)
	e.readFault = func(string, int64, int) error {
		one <- struct{}{}
		time.Sleep(20 * time.Millisecond)
		<-one
		return nil
	}
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	var decided []tuner.Decision
	done := make(chan struct{})
	go func() {
		defer close(done)
		for ctx.Err() == nil {
			for _, d := range e.slowTuner.Status(0).History {
				if d.Note == "kept" || d.Note == "not kept" {
					decided = append(decided, d)
					cancel()
					break
				}
			}
			time.Sleep(5 * time.Millisecond)
		}
	}()
	if err := e.Run(ctx); err != nil {
		t.Fatal(err)
	}
	cancel()
	<-done
	o.Errors.Close()
	for _, d := range e.slowTuner.Status(0).History {
		t.Logf("%5.1fs R %d -> %d: %+.0f%% %s", d.At.Seconds(), d.From, d.To, d.Gain*100, d.Note)
	}
	if len(decided) == 0 {
		t.Fatal("R's first test wasn't decided within 10 s")
	}
	if d := decided[0]; d.Kept {
		t.Errorf("R %d -> %d kept (%+.0f%%); the drive's total can't grow, so it should have stayed at 4", d.From, d.To, d.Gain*100)
	}
}

// A drive that cuts reads into 64 KiB commands without saying so (as the
// real one v5 ran on did): the chunk starts at 256 KiB, the disk's counters
// show four ops a read, and it shrinks to 64 KiB. A drive that doesn't cut
// reads up keeps 256 KiB.
func TestSplitMeasured(t *testing.T) {
	quiet := sim.Bridged()
	quiet.Unpublished = true
	for _, c := range []struct {
		name string
		p    sim.Profile
		want int
		how  string
	}{
		{"cut into 64K, unpublished", quiet, 64 << 10, "measured"},
		{"not cut up", sim.Degraded(), 256 << 10, "default"},
	} {
		base := t.TempDir()
		src := filepath.Join(base, "s")
		var specs []spec
		for i := 0; i < 12; i++ {
			specs = append(specs, spec{fmt.Sprintf("old/%02d.bin", i), 16 << 16, 0})
		}
		makeTree(t, src, specs)
		o := opts(filepath.Join(base, "e.txt"))
		o.Chunk, o.Sim = 0, sim.NewDevice(c.p)
		var mu sync.Mutex
		var first Snapshot
		var shrunk time.Duration
		dst := filepath.Join(base, "d")
		t0 := time.Now()
		e := runPolled(t, []string{src + "/", dst}, o, nil, func(at time.Time, s Snapshot) {
			mu.Lock()
			defer mu.Unlock()
			if first.Chunk == 0 {
				first = s
			}
			if shrunk == 0 && s.Chunk < first.Chunk {
				shrunk = at.Sub(t0)
			}
		})
		checkRun(t, e, 12, src, dst)
		s := e.Snapshot()
		t.Logf("%s: chunk %dK (%s) at first, %dK (%s) at the end, shrunk at %v", c.name, first.Chunk>>10, first.ChunkHow, s.Chunk>>10, s.ChunkHow, shrunk.Round(time.Millisecond))
		if first.Chunk != 256<<10 || s.Chunk != c.want || s.ChunkHow != c.how {
			t.Errorf("%s: chunk %d (%s) at first, %d (%s) at the end; want 256K, then %d (%s)", c.name, first.Chunk, first.ChunkHow, s.Chunk, s.ChunkHow, c.want, c.how)
		}
	}
}
