package copier

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"strings"
	"testing"
	"time"

	"qclone/internal/extent"
	"qclone/internal/plan"
	"qclone/internal/sim"
	"qclone/internal/tag"
	"qclone/internal/xattr"
)

func TestElevatorOneWay(t *testing.T) {
	el := newElevator()
	ctx := context.Background()
	p := func(key int64) piece { return piece{off: key, n: 10, key: key} }
	el.add([]piece{p(40), p(10), p(70), p(20)})
	var got []int64
	take := func(k int) {
		for i := 0; i < k; i++ {
			q, ok := el.take(ctx)
			if !ok {
				t.Fatal("ran dry")
			}
			got = append(got, q.key)
		}
	}
	take(2)                             // 10, 20; the head is at 30
	el.add([]piece{p(5), p(60), p(30)}) // 5 is behind: next sweep; 30 and 60 join this one
	take(4)                             // 30, 40, 60, 70
	take(1)                             // back to the lowest: 5
	if want := []int64{10, 20, 30, 40, 60, 70, 5}; !reflect.DeepEqual(got, want) {
		t.Fatalf("served %v, want %v", got, want)
	}
	if el.sweepCount() != 2 {
		t.Fatalf("%d sweeps", el.sweepCount())
	}
	// Skip-ahead drops what's within the jump, and nothing past it.
	el.add([]piece{p(100), p(120), p(200)})
	got = got[:0]
	take(1) // 100; the head is at 110
	skipped := el.skip(50)
	if len(skipped) != 1 || skipped[0].key != 120 {
		t.Fatalf("skipped %v", skipped)
	}
	take(1)
	if got[1] != 200 {
		t.Fatalf("after the skip: %v", got)
	}
}

func TestPlanUnits(t *testing.T) {
	mk := func(show string, n int64) *file { return &file{show: show, todo: n} }
	fs := []*file{
		mk("r/a/1", 30), mk("r/a/2", 30), // a: 60, fits
		mk("r/b/x/1", 50), mk("r/b/x/2", 50), mk("r/b/3", 20), mk("r/b/huge", 500), // b doesn't: descend
		mk("r/c", 10),
	}
	var got []string
	for _, u := range planUnits(fs, 100) {
		var names []string
		for _, f := range u.files {
			names = append(names, f.show)
		}
		s := u.name + ":" + strings.Join(names, ",")
		if u.stream {
			s += " (stream)"
		}
		got = append(got, s)
	}
	want := []string{
		"r/a/:r/a/1,r/a/2",
		"r/b/x/:r/b/x/1,r/b/x/2",
		"r/b/:r/b/3",
		"r/b/:r/b/huge (stream)",
		"r/:r/c",
	}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("units:\n%s\nwant:\n%s", strings.Join(got, "\n"), strings.Join(want, "\n"))
	}
}

// spinning is a fast simulated disk for the tests: 1/100th of real time.
func spinning() sim.HDDProfile {
	p := sim.Spinning()
	p.Size = 8 << 30
	p.Scale = 0.01
	return p
}

func spinningTree(t *testing.T, src string) []spec {
	var files []spec
	for i := 0; i < 40; i++ {
		files = append(files, spec{fmt.Sprintf("d%d/f%02d.bin", i%4, i), 200000 + i*30011, 0})
	}
	files = append(files, spec{"big/one.bin", 5 << 20, 0}, spec{"empty", 0, 0})
	makeTree(t, src, files)
	return files
}

func runSpinning(t *testing.T, args []string, o Options, hook func(*Engine)) *Engine {
	t.Helper()
	p, err := plan.Resolve(args)
	if err != nil {
		t.Fatal(err)
	}
	e := New(p, o)
	if e.sw == nil {
		t.Fatal("no sweeper for a spinning source")
	}
	if hook != nil {
		hook(e)
	}
	if err := e.Run(context.Background()); err != nil {
		t.Fatal(err)
	}
	o.Errors.Close()
	return e
}

// travelInOrder is how far the head would go reading every file in S
// order, by the simulator's own map.
func travelInOrder(d *sim.HDD, src string, files []spec) int64 {
	var shows []string
	for _, f := range files {
		shows = append(shows, f.path)
	}
	sort.Strings(shows)
	var travel, head int64
	for _, s := range shows {
		fi, _ := os.Stat(filepath.Join(src, s))
		for _, x := range d.Extents(s, fi.Size()) {
			if x.Physical > head {
				travel += x.Physical - head
			} else {
				travel += head - x.Physical
			}
			head = x.Physical + x.Length
		}
	}
	return travel
}

// The sweep reads in disk order: the head crosses the disk about once,
// against back and forth for every file in S order. (The files sit at random
// places, so each is a seek either way; what disk order saves is travel.)
func TestSweepReadsInDiskOrder(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	files := spinningTree(t, src)
	xattr.Set(filepath.Join(src, "d1/f05.bin"), "user.qrux.test.walk", []byte("read in the walk"))
	tag.Add(filepath.Join(src, "d2/f10.bin")) // its own yellow, which the copy keeps
	d := sim.NewHDD(spinning())
	o := opts(filepath.Join(base, "e.txt"))
	o.Sim = d
	e := runSpinning(t, []string{src + "/", dst}, o, nil)
	if v, _ := xattr.Get(filepath.Join(dst, "d1/f05.bin"), "user.qrux.test.walk"); string(v) != "read in the walk" {
		t.Errorf("attribute: %q", v)
	}
	if tag.Enabled && (!yellow(filepath.Join(dst, "d2/f10.bin")) || yellow(filepath.Join(dst, "d1/f05.bin"))) {
		t.Error("yellow tags: the source's own should stay, ours should go")
	}
	s := e.Snapshot()
	if s.Errors != 0 || s.FilesDone != int64(len(files)) {
		t.Fatalf("done %d of %d, errors %d (%s)", s.FilesDone, len(files), s.Errors, s.LastError)
	}
	sameTree(t, src, dst)
	noPartials(t, dst)
	if s.SrcProfile != "hdd" || s.Phase != phaseSweep || s.Sweeps != 1 || s.SkippedRanges != 0 {
		t.Errorf("profile %s, phase %q, %d sweeps, %d skipped", s.SrcProfile, s.Phase, s.Sweeps, s.SkippedRanges)
	}
	seeks, travel := d.Seeks()
	inS := travelInOrder(d, src, files)
	t.Logf("%d seeks; the head travels %.1f GB in disk order, %.1f GB reading S in order", seeks, float64(travel)/1e9, float64(inS)/1e9)
	// About one crossing: a read that reaches the drive behind one issued
	// after it (three are in flight) costs a short seek back.
	if travel*5 > inS || travel > 12<<30 {
		t.Errorf("travel %d: not about one crossing of the 8 GiB disk, against S order's %d", travel, inS)
	}
	checkRecord(t, filepath.Join(dst, "big/one.bin"), nil)
	// A spinning source's records wait for the end of the run, then go on.
	checkRecord(t, filepath.Join(src, "big/one.bin"), nil)
}

// weakAt puts a weak stretch inside the file named show, at its byte off.
func weakAt(d *sim.HDD, p *sim.HDDProfile, src, show string, off int64, fails int) {
	fi, _ := os.Stat(filepath.Join(src, show))
	lba, _ := locate(d.Extents(show, fi.Size()), off)
	p.Weak = append(p.Weak, sim.Weak{At: lba, Len: 8192, Stall: 20 * time.Second, Fails: fails})
}

// A weak spot that reads on a later try is skipped in the sweep and picked up
// by the gentle return; one that never reads goes through the grind, which
// narrows it to 4 KiB; the file keeps its part, as in v5 without --rescue.
func TestSkipAheadAndPhases(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	files := spinningTree(t, src)
	p := spinning()
	probe := sim.NewHDD(p)
	weakAt(probe, &p, src, "d1/f05.bin", 100000, 1)  // fails once, then reads
	weakAt(probe, &p, src, "d2/f10.bin", 150000, -1) // never reads
	d := sim.NewHDD(p)
	o := opts(filepath.Join(base, "e.txt"))
	o.Sim = d
	o.StallLine = 50 * time.Millisecond // the weak spots stall 200 ms at this scale
	e := runSpinning(t, []string{src + "/", dst}, o, nil)
	s := e.Snapshot()
	t.Logf("skipped %d ranges (%d bytes), returned %d, ground %d, bad %d ranges (%d bytes); phase %s; problem %q",
		s.SkippedRanges, s.SkippedBytes, s.Returned, s.Ground, s.BadRanges, s.BadBytes, s.Phase, s.SrcProblem)
	if s.SkippedRanges == 0 || s.Returned == 0 || s.Phase != phaseGrind {
		t.Fatal("skip-ahead or the gentle return didn't happen")
	}
	// 8 KiB from byte 100,000 of the file touches three of its 4 KiB sectors.
	if s.BadRanges != 1 || s.BadBytes != 3*4096 || s.FilesFailed != 1 || s.FilesDone != int64(len(files)-1) {
		t.Fatalf("bad %d ranges of %d bytes, failed %d, done %d", s.BadRanges, s.BadBytes, s.FilesFailed, s.FilesDone)
	}
	if s.SrcProblem == "" || s.SrcRecords != 0 {
		t.Fatalf("a source that stalled must be in the problem state, with no records written (%d)", s.SrcRecords)
	}
	if sum(t, filepath.Join(src, "d1/f05.bin")) != sum(t, filepath.Join(dst, "d1/f05.bin")) {
		t.Fatal("the file with the flaky spot wasn't copied whole")
	}
	if _, err := os.Stat(filepath.Join(dst, "d2/f10.bin")); err == nil {
		t.Fatal("the file with the dead spot was installed without --rescue")
	}
	if partials(dst) == 0 {
		t.Fatal("the dead spot's part wasn't kept")
	}
}

// Stopped during the gentle return, a rerun starts at the gentle return for
// what was skipped: the map keeps the skipped ranges.
func TestSkippedRangesSurviveAStop(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	spinningTree(t, src)
	p := spinning()
	probe := sim.NewHDD(p)
	weakAt(probe, &p, src, "d1/f05.bin", 100000, 1)
	o := opts(filepath.Join(base, "e.txt"))
	o.Sim = sim.NewHDD(p)
	o.StallLine = 50 * time.Millisecond
	pl, _ := plan.Resolve([]string{src + "/", dst})
	e := New(pl, o)
	ctx, cancel := context.WithCancel(context.Background())
	e.readFault = func(show string, off int64, n int) error {
		if ph, _ := e.sw.phase.Load().(string); ph == phaseReturn {
			cancel()
			return context.Canceled
		}
		return nil
	}
	e.Run(ctx)
	o.Errors.Close()
	if s := e.Snapshot(); s.SkippedRanges == 0 || !s.Canceled {
		t.Fatalf("skipped %d, canceled %v", s.SkippedRanges, s.Canceled)
	}
	o2 := opts(filepath.Join(base, "e2.txt"))
	p.Weak = nil // the drive's own retries got it, since
	o2.Sim = sim.NewHDD(p)
	o2.StallLine = 50 * time.Millisecond
	e2 := runSpinning(t, []string{src + "/", dst}, o2, nil)
	s := e2.Snapshot()
	if s.SkippedRanges != 0 || s.Returned == 0 || s.Errors != 0 {
		t.Fatalf("rerun: skipped %d, returned %d, errors %d (%s)", s.SkippedRanges, s.Returned, s.Errors, s.LastError)
	}
	sameTree(t, src, dst)
	noPartials(t, dst)
}

// hdd -> hdd: units that fit the buffer, read in disk order into it, written
// in the layout's order; a file bigger than the buffer streams by offset.
func TestSpinningToSpinning(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	files := spinningTree(t, src)
	o := opts(filepath.Join(base, "e.txt"))
	o.Sim = sim.NewHDD(spinning())
	o.DstMedium = "hdd"
	o.Layout = plan.LayoutUnix
	o.Buffer = 3 << 20
	var l writeLog
	e := runSpinning(t, []string{src + "/", dst}, o, func(e *Engine) { e.ordered.onWrite = l.hook })
	s := e.Snapshot()
	if s.Errors != 0 || s.FilesDone != int64(len(files)) {
		t.Fatalf("done %d of %d, errors %d (%s)", s.FilesDone, len(files), s.Errors, s.LastError)
	}
	sameTree(t, src, dst)
	noPartials(t, dst)
	if len(l.back) > 0 {
		t.Errorf("the writer went back: %q", l.back)
	}
	var want []string
	for _, f := range files {
		if f.size > 0 {
			want = append(want, f.path)
		}
	}
	sort.Strings(want)
	if !reflect.DeepEqual(l.files, want) {
		t.Errorf("written in the order %q", l.files)
	}
	if s.Units < 5 || s.UnitsIn != s.Units {
		t.Errorf("%d units, %d admitted", s.Units, s.UnitsIn)
	}
	if most := o.Buffer + int64(sweepReaders)*sweepChunk; s.BufferPeak > most {
		t.Errorf("buffer peaked at %d, budget %d", s.BufferPeak, o.Buffer)
	}
}

// The simulator's map is what qclone reads: a check that locate agrees with it.
func TestLocate(t *testing.T) {
	es := []extent.Extent{{Logical: 0, Physical: 1000, Length: 10}, {Logical: 10, Physical: 5000, Length: 5}}
	for _, c := range []struct{ off, lba, run int64 }{{0, 1000, 10}, {9, 1009, 1}, {10, 5000, 5}, {14, 5004, 1}} {
		if lba, run := locate(es, c.off); lba != c.lba || run != c.run {
			t.Errorf("locate(%d) = %d, %d; want %d, %d", c.off, lba, run, c.lba, c.run)
		}
	}
	if lba, _ := locate(es, 15); lba != -1 {
		t.Error("past the end")
	}
}
