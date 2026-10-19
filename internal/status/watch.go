package status

import (
	"sync"
	"time"

	"qclone/internal/devstat"
)

// devHistory is how far back a disk's rate may reach to find movement.
const devHistory = 120 * time.Second

// Watcher follows one disk's counters for the display, as copy mode's engine
// does: polled about once a second, its rate measured back from now over the
// shortest span (at least a second) in which its counters moved, so a disk
// slowly grinding through error correction shows a small rate, not zero;
// only a disk idle for two minutes shows as idle.
type Watcher struct {
	mu        sync.Mutex
	src       devstat.Source
	first     devstat.Stats
	haveFirst bool
	prevAt    time.Time
	hist      []sample
	view      DeviceView
}

type sample struct {
	at time.Time
	s  devstat.Stats
}

// NewWatcher watches src in role ("source", "dest" or "source+dest").
func NewWatcher(role string, src devstat.Source) *Watcher {
	w := &Watcher{src: src, view: DeviceView{Role: role, Info: src.Info()}}
	w.Poll(time.Now(), true)
	return w
}

// Poll takes a sample, at most once a second unless force, and says whether
// the disk's own error or retry counters have moved since the first.
func (w *Watcher) Poll(now time.Time, force bool) (troubled bool) {
	w.mu.Lock()
	defer w.mu.Unlock()
	if !force && now.Sub(w.prevAt) < time.Second {
		return w.view.Errors > 0 || w.view.Retries > 0
	}
	st, err := w.src.Stats()
	if err != nil {
		w.view.OK = false
		return false
	}
	w.prevAt = now
	if !w.haveFirst {
		w.first, w.haveFirst = st, true
	}
	w.hist = append(w.hist, sample{now, st})
	for len(w.hist) > 2 && now.Sub(w.hist[1].at) > devHistory {
		w.hist = w.hist[1:]
	}
	w.view.Errors = (st.ReadErrors - w.first.ReadErrors) + (st.WriteErrors - w.first.WriteErrors)
	w.view.Retries = (st.ReadRetries - w.first.ReadRetries) + (st.WriteRetries - w.first.WriteRetries)
	if len(w.hist) >= 2 {
		w.view.OK, w.view.Idle = true, true
		w.view.Window = now.Sub(w.hist[0].at)
		for k := len(w.hist) - 2; k >= 0; k-- {
			a := w.hist[k]
			if now.Sub(a.at) >= time.Second && w.moved(a.s, st) {
				w.view.Rates = devstat.Diff(a.s, st, now.Sub(a.at))
				w.view.Window = now.Sub(a.at)
				w.view.Idle = false
				break
			}
		}
	}
	return w.view.Errors > 0 || w.view.Retries > 0
}

func (w *Watcher) moved(a, b devstat.Stats) bool {
	switch w.view.Role {
	case "source":
		return b.ReadBytes != a.ReadBytes
	case "dest":
		return b.WriteBytes != a.WriteBytes
	}
	return b.ReadBytes != a.ReadBytes || b.WriteBytes != a.WriteBytes
}

// View is the disk as the display shows it now.
func (w *Watcher) View() DeviceView {
	w.mu.Lock()
	defer w.mu.Unlock()
	return w.view
}

// Peak keeps the highest rate sampled, for the display's "peak".
type Peak struct {
	mu sync.Mutex
	v  float64
}

// See notes a rate.
func (p *Peak) See(r float64) {
	p.mu.Lock()
	p.v = max(p.v, r)
	p.mu.Unlock()
}

// Get is the highest rate seen.
func (p *Peak) Get() float64 {
	p.mu.Lock()
	defer p.mu.Unlock()
	return p.v
}

// Close lets the disk's counters go.
func (w *Watcher) Close() { w.src.Close() }
