package ui

import (
	"math"
	"sort"
	"time"

	"qclone/internal/copier"
)

// sinkAfter is how many frames in a row a file must be quarantined before the
// file list moves it to the bottom (two seconds at four frames a second).
const sinkAfter = 8

// History keeps one sample per second of the run: the rate shown and the
// reads in flight, for the chart. The chart starts at the first second with a
// rate: time spent before anything was copied (scanning, skipping unchanged
// files, measuring the queue) isn't drawn.
type History struct {
	start   time.Time
	secs    []sample
	pending sample
	n       int

	chartRoom int // the most rows the chart (and readers strip) has had: it keeps them
	first     int // the first second with a rate; -1 until there is one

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
func NewHistory(start time.Time) *History { return &History{start: start, first: -1} }

// Record notes what one frame showed.
func (h *History) Record(now time.Time, rate float64, ok bool, readers int) {
	sec := int(now.Sub(h.start) / time.Second)
	for len(h.secs) < sec {
		h.flush()
	}
	if ok && rate > 0 {
		h.pending.rate += rate
		h.n++
		if h.first < 0 {
			h.first = sec
		}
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

// chartSpan is the most the chart shows: the last 30 minutes.
const chartSpan = 1800

// column is one chart column's worth of seconds.
type column struct {
	rate    float64 // 0 when there was no rate
	readers int
}

// window returns n columns covering the copy so far (from the first second
// with a rate, at most the last chartSpan seconds), newest last, and the
// seconds each column covers and in all. Once there are more seconds than
// columns, every column is used: each covers span/n seconds (a fraction is
// fine; a second straddling two columns counts in each by its share). Before
// that, a column is one second, right-aligned.
func (h *History) window(n int) (cols []column, per float64, span int) {
	cols = make([]column, n)
	secs := h.secs
	if h.n > 0 {
		// Include the second in progress, so the newest data shows at once.
		cur := h.pending
		cur.rate /= float64(h.n)
		secs = append(secs[:len(secs):len(secs)], cur)
	}
	if h.first < 0 || n < 1 {
		return cols, 1, 0
	}
	end := len(secs)
	first := max(h.first, end-chartSpan)
	span = end - first
	if span <= n {
		for i := 0; i < span; i++ {
			s := secs[end-span+i]
			cols[n-span+i] = column{rate: s.rate, readers: s.readers}
		}
		return cols, 1, span
	}
	per = float64(span) / float64(n)
	for i := range cols {
		lo := float64(first) + float64(i)*per
		hi := lo + per
		var sum, w float64
		for k := int(lo); k < end && float64(k) < hi; k++ {
			part := math.Min(hi, float64(k+1)) - math.Max(lo, float64(k))
			if s := secs[k]; s.rate > 0 && part > 0 {
				sum += s.rate * part
				w += part
			}
			cols[i].readers = max(cols[i].readers, secs[k].readers)
		}
		if w > 0 {
			cols[i].rate = sum / w
		}
	}
	return cols, per, span
}
