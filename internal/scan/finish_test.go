package scan

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"

	"qclone/internal/cdc"
	"qclone/internal/sim"
)

// openFDs is how many descriptors the process has open.
func openFDs(t *testing.T) int {
	t.Helper()
	dir := "/dev/fd"
	if runtime.GOOS == "linux" {
		dir = "/proc/self/fd"
	}
	ents, err := os.ReadDir(dir)
	if err != nil {
		t.Skip("can't count descriptors here:", err)
	}
	return len(ents)
}

// chunkSizes are file sizes at and around the chunker's minimum, its normal
// and average sizes, its maximum, and a region's edge.
func chunkSizes() []int {
	var out []int
	for _, n := range []int{cdc.Min, cdc.Normal, 74_800, cdc.Max, 2 * cdc.Max, 32 << 20} {
		out = append(out, n-1, n, n+1)
	}
	return append(out, 0, 1, 4095, 4096, 4097, 5*cdc.Max+17)
}

// finishWithin runs a scan, failing with every goroutine's stack if it
// doesn't end within d (a file that never finishes hangs the scan).
func finishWithin(t *testing.T, o Options, d time.Duration) (*Scan, Result, string) {
	t.Helper()
	type out struct {
		s    *Scan
		res  Result
		term string
		err  error
	}
	done := make(chan out, 1)
	go func() {
		s, res, term, err := run(t, o)
		done <- out{s, res, term, err}
	}()
	select {
	case r := <-done:
		if r.err != nil {
			t.Fatal(r.err)
		}
		return r.s, r.res, r.term
	case <-time.After(d):
		buf := make([]byte, 1<<22)
		n := runtime.Stack(buf, true)
		t.Fatalf("the scan didn't finish within %v: a file never finished\n%s", d, buf[:n])
	}
	return nil, Result{}, ""
}

// checkFinished: every file reached done, nothing is held, nothing is being
// read, and the descriptors are back where they were.
func checkFinished(t *testing.T, what string, s *Scan, base int, files int64) {
	t.Helper()
	if n := s.c.applied.Load(); n != files {
		t.Errorf("%s: %d of %d files done", what, n, files)
	}
	for i := 0; i < s.ft.len(); i++ {
		if f := s.ft.get(uint32(i)); f.state.Load() == stFound {
			t.Errorf("%s: %s never finished", what, s.pathOf(f.open))
		}
	}
	if h := s.held.Load(); h != 0 {
		t.Errorf("%s: %d bytes still held", what, h)
	}
	if len(s.active) != 0 {
		t.Errorf("%s: %d files still being read", what, len(s.active))
	}
	if now := openFDs(t); now != base {
		t.Errorf("%s: %d descriptors open after the scan, %d before", what, now, base)
	}
}

// Every file reaches done, whatever its size against the chunk sizes, and
// the descriptors come back (Q, on a stalled real run). Through the SSD
// reader with a small hold and window, the spinning-disk reader, and the
// simulated spinning disk; with many more files than the window holds.
func TestEveryFileFinishes(t *testing.T) {
	root := filepath.Join(t.TempDir(), "tree")
	var files int64
	for i, n := range chunkSizes() {
		copies := 3 // copies, so the sizes come out as duplicates too
		if n > 1<<20 {
			copies = 1 // the region-sized ones: one is enough, and they're slow under -race
		}
		for c := 0; c < copies; c++ {
			write(t, filepath.Join(root, fmt.Sprintf("s%02d", i), fmt.Sprintf("%d-%d.bin", n, c)), gen(uint64(600+i*3+c), n))
			files++
		}
	}
	for i := 0; i < 600; i++ {
		write(t, filepath.Join(root, "many", fmt.Sprint(i/100), fmt.Sprintf("m%04d", i)), gen(uint64(9000+i), 100+i*37))
		files++
	}
	for _, c := range []struct {
		name   string
		medium string
		sim    bool
		mode   Mode
	}{{"ssd", "ssd", false, Full}, {"ssd, study", "ssd", false, Study}, {"ssd, files only", "ssd", false, FilesOnly}, {"hdd", "hdd", false, Full}, {"simulated hdd", "", true, Full}} {
		base := openFDs(t)
		o := opts(newRecorder(t, root), t.TempDir(), root)
		o.Mode, o.MediumSrc = c.mode, c.medium
		o.Chunk = 1 << 20
		o.Hooks = &Hooks{Hold: 64 << 20} // N = 16 files open at once
		if c.sim {
			o.Sim = map[int]sim.Drive{0: sim.NewHDD(fastSpinning())}
		}
		s, res, term := finishWithin(t, o, 2*time.Minute)
		if res.Code != 0 {
			t.Errorf("%s: exit %d\n%s", c.name, res.Code, term)
		}
		want := files
		if c.mode == FilesOnly {
			want = s.c.applied.Load() // unique sizes aren't read; every other file must be done
			for i := 0; i < s.ft.len(); i++ {
				if st := s.ft.get(uint32(i)).state.Load(); st != stDone && st != stUnique {
					t.Errorf("%s: a file in state %d", c.name, st)
				}
			}
		}
		checkFinished(t, c.name, s, base, want)
	}
}

// failSSD is a simulated SSD whose reads of some files fail, or come up
// short (the file seems to have shrunk), at their first byte.
type failSSD struct {
	*sim.Device
	fail, short func(key string) bool
}

func (d *failSSD) ReadAt(key string, size int64, f io.ReaderAt, b []byte, off int64) (int, error) {
	switch {
	case off == 0 && d.fail(key):
		return 0, os.ErrInvalid
	case off == 0 && d.short(key):
		return 0, io.EOF
	}
	return d.Device.ReadAt(key, size, f, b, off)
}

// A read that never delivers its bytes (it failed, or came up short) leaves
// a hole before the rest of its file. The file must still finish (as
// unreadable, or changed), give back what it held and its descriptor, and
// not stall the others behind a full hold.
func TestHoleDoesntStall(t *testing.T) {
	root := filepath.Join(t.TempDir(), "tree")
	for i := 0; i < 6; i++ {
		write(t, filepath.Join(root, fmt.Sprintf("big%d.bin", i)), gen(uint64(700+i), 40<<20)) // two regions
	}
	for i := 0; i < 300; i++ {
		write(t, filepath.Join(root, "small", fmt.Sprintf("s%03d", i)), gen(uint64(800+i), 70_000))
	}
	base := openFDs(t)
	dev := &failSSD{Device: sim.NewDevice(sim.Degraded()),
		fail:  func(k string) bool { return strings.HasSuffix(k, "big1.bin") || strings.HasSuffix(k, "big3.bin") },
		short: func(k string) bool { return strings.HasSuffix(k, "big5.bin") }}
	o := opts(newRecorder(t, root), t.TempDir(), root)
	o.Sim = map[int]sim.Drive{0: dev}
	// 64 KiB reads in a 64 MiB hold: with 256 files open their near reads
	// reserve all of it, so a read far from its file's cursor never goes:
	// the state of Q's run, where 1,024 files reserved 1 GiB of 4.
	o.Chunk = 64 << 10
	o.Hooks = &Hooks{Hold: 64 << 20}
	s, res, term := finishWithin(t, o, 2*time.Minute)
	if res.Code != 1 || s.c.unreadable.Load() != 2 || s.c.changed.Load() != 1 {
		t.Errorf("exit %d, %d unreadable, %d changed; want 1, 2, 1\n%s", res.Code, s.c.unreadable.Load(), s.c.changed.Load(), term)
	}
	checkFinished(t, "holes", s, base, 303) // 300 small and 3 big; 3 big ones failed
}

// Many files stuck behind holes at once, as on Q's run: the window full of
// them, their near reads reserving all of the hold. Scaled down: 256 KiB
// regions, 1 MiB files, an 8 MiB hold, 64 KiB reads (N = 32).
func TestManyHolesDontStall(t *testing.T) {
	root := filepath.Join(t.TempDir(), "tree")
	for i := 0; i < 80; i++ {
		write(t, filepath.Join(root, fmt.Sprintf("f%02d.bin", i)), gen(uint64(900+i), 1<<20))
	}
	base := openFDs(t)
	dev := &failSSD{Device: sim.NewDevice(sim.Degraded()),
		fail: func(k string) bool {
			return strings.HasSuffix(k, "0.bin") || strings.HasSuffix(k, "2.bin") || strings.HasSuffix(k, "4.bin")
		},
		short: func(k string) bool { return strings.HasSuffix(k, "6.bin") || strings.HasSuffix(k, "8.bin") }}
	o := opts(newRecorder(t, root), t.TempDir(), root)
	o.Sim = map[int]sim.Drive{0: dev}
	o.Chunk = 64 << 10
	o.Hooks = &Hooks{Hold: 8 << 20, RegionSize: 256 << 10}
	s, res, term := finishWithin(t, o, 2*time.Minute)
	if res.Code != 1 || s.c.unreadable.Load() != 24 || s.c.changed.Load() != 16 {
		t.Errorf("exit %d, %d unreadable, %d changed; want 1, 24, 16\n%s", res.Code, s.c.unreadable.Load(), s.c.changed.Load(), term)
	}
	checkFinished(t, "many holes", s, base, 40)
}

// The same tight hold with no holes at all: every file finishes.
func TestTightHoldNoHoles(t *testing.T) {
	root := filepath.Join(t.TempDir(), "tree")
	var files int64
	for i := 0; i < 200; i++ {
		write(t, filepath.Join(root, fmt.Sprintf("f%03d.bin", i)), gen(uint64(1100+i), (1<<20)+i*4099))
		files++
	}
	base := openFDs(t)
	o := opts(newRecorder(t, root), t.TempDir(), root)
	o.Sim = map[int]sim.Drive{0: sim.NewDevice(sim.Degraded())}
	o.Chunk = 64 << 10
	o.Hooks = &Hooks{Hold: 8 << 20, RegionSize: 256 << 10}
	s, res, term := finishWithin(t, o, 2*time.Minute)
	if res.Code != 0 {
		t.Errorf("exit %d\n%s", res.Code, term)
	}
	checkFinished(t, "tight hold", s, base, files)
	if s.holdPeak.Load() > s.hold {
		t.Errorf("the hold peaked at %d, over its %d", s.holdPeak.Load(), s.hold)
	}
}
