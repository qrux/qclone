package sim

import (
	"testing"
	"time"
)

// On the bridged drive, what a fresh read's time measures depends on how many
// commands are ahead of it. 32 slow reads of 256 KiB are 128 commands: 96 wait
// in the host's queue, and a fresh read behind them takes over a second, far
// past the 50 ms that marks a read slow. 31 slow reads of 64 KiB leave a slot
// free, and the fresh read takes well under a millisecond.
func TestBridgedFreshWaitsOnlyInTheHostQueue(t *testing.T) {
	p := Bridged()
	for _, c := range []struct {
		name      string
		slow, n   int
		least, at time.Duration
	}{
		{"32 slow reads of 256K", 32, 256 << 10, 500 * time.Millisecond, 0},
		{"31 slow reads of 64K", 31, 64 << 10, 0, time.Millisecond},
	} {
		var m Model
		for i := 0; i < c.slow; i++ {
			m.read(p, 0, p.Slow, c.n)
		}
		start := time.Millisecond
		took := m.read(p, start, p.Fast, 64<<10) - start
		t.Logf("%s: a fresh 64K read behind them takes %v", c.name, took)
		if c.least > 0 && took < c.least {
			t.Errorf("%s: fresh read took %v; it should wait in the host's queue", c.name, took)
		}
		if c.at > 0 && took > c.at {
			t.Errorf("%s: fresh read took %v; with a slot free it should be served at once", c.name, took)
		}
	}
}

// Old data on the bridged drive comes at about 4 MB/s however many commands
// are out, and one old command alone still takes over 50 ms.
func TestBridgedOldData(t *testing.T) {
	p := Bridged()
	var m Model
	if alone := m.read(p, 0, p.Slow, 64<<10); alone <= 50*time.Millisecond {
		t.Errorf("one old command alone took %v; it should read as slow", alone)
	}
	m = Model{}
	var end time.Duration
	for i := 0; i < 64; i++ {
		end = max(end, m.read(p, 0, p.Slow, 64<<10))
	}
	rate := float64(64*64<<10) / end.Seconds()
	t.Logf("64 old commands: %.1f MB/s", rate/1e6)
	if rate < 3e6 || rate > 4.5e6 {
		t.Errorf("old data at %.1f MB/s; want about 4", rate/1e6)
	}
}
