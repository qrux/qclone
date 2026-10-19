package dispatch

import (
	"fmt"
	"testing"
)

func TestBreadthFirst(t *testing.T) {
	if got := fmt.Sprint(breadthFirst(8)); got != "[0 4 2 6 1 3 5 7]" {
		t.Errorf("breadthFirst(8) = %s", got)
	}
	if got := fmt.Sprint(breadthFirst(5)); got != "[0 2 1 3 4]" {
		t.Errorf("breadthFirst(5) = %s", got)
	}
	for n := 0; n < 200; n++ {
		seen := map[int]bool{}
		for _, i := range breadthFirst(n) {
			if i < 0 || i >= n || seen[i] {
				t.Fatalf("breadthFirst(%d) has %d out of range or twice", n, i)
			}
			seen[i] = true
		}
		if len(seen) != n {
			t.Fatalf("breadthFirst(%d) lists %d", n, len(seen))
		}
	}
}

// Slow work never gets the reserve: 8 slots, or half a queue of 16 or less.
func TestReserve(t *testing.T) {
	for q, want := range map[int64]int64{1: 0, 2: 1, 5: 2, 8: 4, 12: 6, 16: 8, 17: 8, 32: 8, 256: 8} {
		if got := Reserve(q); got != want {
			t.Errorf("Reserve(%d) = %d; want %d", q, got, want)
		}
	}
}

// The lane's choice: up to r slow files, fewest bytes left first, each kept
// until its slow work is done; one read each, unless fewer than r files have
// slow work.
func TestLanePicksFewestBytesLeft(t *testing.T) {
	d := &Dispatcher{}
	var open []*Region
	mk := func(size, done int64) *File {
		f := &File{Size: size}
		f.done.Store(done)
		r := &Region{f: f, todo: []Span{{done, size - done}}}
		r.lastSlow.Store(true)
		r.proven.Store(true)
		f.regions = []*Region{r}
		open = append(open, r)
		return f
	}
	big, small, mid := mk(100, 0), mk(30, 10), mk(60, 20) // 100, 20 and 40 bytes left
	next := func() *File {
		if r := d.laneRegion(open, 2); r != nil {
			r.f.slowOut.Add(1)
			return r.f
		}
		return nil
	}
	if f := next(); f != small {
		t.Fatalf("first pick has %d bytes left; want the file with the fewest (20)", bytesLeft(f))
	}
	if f := next(); f != mid {
		t.Fatalf("second pick has %d bytes left; want 40", bytesLeft(f))
	}
	if f := next(); f != nil {
		t.Fatalf("a third read went out (%d bytes left) with both lane files' reads still out", bytesLeft(f))
	}
	small.regions[0].todo = nil // small's slow work is done
	small.slowOut.Store(0)
	if f := next(); f != big || small.inLane.Load() || !big.inLane.Load() {
		t.Fatalf("after the smallest finished, the lane took %v; want the remaining file", f)
	}
	mid.regions[0].todo, big.regions[0].todo = nil, []Span{{0, 100}}
	mid.slowOut.Store(0)
	if f := next(); f != big {
		t.Fatalf("with fewer slow files than the lane, the one left should get another read")
	}
}
