package ui

import (
	"sort"
	"time"

	"qclone/internal/copier"
)

// sinkAfter is how many frames in a row a file must be quarantined before the
// file list moves it to the bottom (two seconds at four frames a second).
const sinkAfter = 8

// History keeps one sample per second of the run: the rate shown and the
// readers in use, for the chart.
type History struct {
	start   time.Time
	secs    []sample
	pending sample
	n       int

	// The widest the chart's scale has been: it never narrows again.
	yLo, yHi float64
	rMax     int

	quarantined map[string]int // frames in a row each file in flight has been quarantined
}

// sortFiles orders the files in flight for the list and counts each one's
// frames in quarantine: furthest along first, so the progress bars step down,
// except that a file quarantined for sinkAfter frames in a row goes below all
// the others (in the same order among themselves). Ties go to the older file.
func (h *History) sortFiles(active []copier.Active) []copier.Active {
	streak := map[string]int{}
	for _, a := range active {
		if a.Quarantined {
			streak[a.Show] = h.quarantined[a.Show] + 1
		}
	}
	h.quarantined = streak
	out := append([]copier.Active(nil), active...)
	frac := func(a copier.Active) float64 {
		if a.Size <= 0 {
			return 0
		}
		return float64(a.Done) / float64(a.Size)
	}
	sort.SliceStable(out, func(i, j int) bool {
		si, sj := streak[out[i].Show] >= sinkAfter, streak[out[j].Show] >= sinkAfter
		if si != sj {
			return sj
		}
		if fi, fj := frac(out[i]), frac(out[j]); fi != fj {
			return fi > fj
		}
		return out[i].Age > out[j].Age
	})
	return out
}

type sample struct {
	rate    float64 // mean of the positive rates shown during that second
	readers int     // most readers in use during that second
}

// NewHistory starts the clock.
func NewHistory(start time.Time) *History { return &History{start: start} }

// Record notes what one frame showed.
func (h *History) Record(now time.Time, rate float64, ok bool, readers int) {
	sec := int(now.Sub(h.start) / time.Second)
	for len(h.secs) < sec {
		h.flush()
	}
	if ok && rate > 0 {
		h.pending.rate += rate
		h.n++
	}
	if readers > h.pending.readers {
		h.pending.readers = readers
	}
}

func (h *History) flush() {
	s := h.pending
	if h.n > 0 {
		s.rate /= float64(h.n)
	}
	if s.readers == 0 && len(h.secs) > 0 {
		s.readers = h.secs[len(h.secs)-1].readers
	}
	h.secs = append(h.secs, s)
	h.pending, h.n = sample{}, 0
}

// Seconds is how many whole seconds are recorded.
func (h *History) Seconds() int { return len(h.secs) }

// column is one chart column's worth of seconds.
type column struct {
	rate    float64 // 0 when there was no rate yet
	readers int
}

// columns returns n columns of spc seconds each, newest last, right-aligned;
// columns before the run started are empty.
func (h *History) columns(n, spc int) []column {
	out := make([]column, n)
	secs := h.secs
	if h.n > 0 {
		// Include the second in progress, so the newest data shows at once.
		cur := h.pending
		cur.rate /= float64(h.n)
		secs = append(secs[:len(secs):len(secs)], cur)
	}
	end := len(secs)
	for i := n - 1; i >= 0; i-- {
		hi := end - (n-1-i)*spc
		lo := hi - spc
		if hi <= 0 {
			break
		}
		if lo < 0 {
			lo = 0
		}
		var sum float64
		var k, r int
		for _, s := range secs[lo:hi] {
			if s.rate > 0 {
				sum += s.rate
				k++
			}
			if s.readers > r {
				r = s.readers
			}
		}
		if k > 0 {
			out[i].rate = sum / float64(k)
		}
		out[i].readers = r
	}
	return out
}
