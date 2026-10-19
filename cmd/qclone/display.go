package main

import (
	"os"
	"sync"
	"time"

	"qclone/internal/status"
	"qclone/internal/ui"
)

// display runs copy mode's full-screen display (or with --plain a status
// line every 10 seconds) for a mode that walks folders without copying:
// --scan, --mask-study, --remove-revfs-xattrs, --survey. It draws on the
// terminal only; with none it does nothing.
type display struct {
	tui   *ui.TUI
	plain *ui.Plain
	hist  *ui.History
	snap  func() status.Snapshot
	quit  chan struct{}
	done  chan struct{}
	once  sync.Once
}

// startDisplay draws snap's snapshots, four times a second, until stop.
// roots are the folders as typed, for the header.
func startDisplay(t *os.File, f *flags, roots []string, start time.Time, snap func() status.Snapshot) *display {
	d := &display{snap: snap, quit: make(chan struct{}), done: make(chan struct{}), hist: ui.NewHistory(start)}
	if t == nil {
		close(d.done)
		return d
	}
	if f.plain {
		d.plain = ui.NewPlain(t, 10*time.Second)
	} else {
		color := !f.noColor && os.Getenv("NO_COLOR") == "" && os.Getenv("TERM") != "dumb"
		d.tui = ui.NewTUI(t, ui.Frame{Color: color, Sources: roots}, d.hist)
		d.tui.Start()
	}
	go func() {
		defer close(d.done)
		tick := time.NewTicker(250 * time.Millisecond)
		defer tick.Stop()
		for {
			select {
			case <-d.quit:
				return
			case <-tick.C:
				s := d.snap()
				d.hist.Record(s.Now, s.Rate, s.RateOK && s.RateSettled, s.Reading)
				if d.tui != nil {
					d.tui.Draw(s)
				}
				if d.plain != nil {
					d.plain.Maybe(s)
				}
			}
		}
	}()
	return d
}

// stop takes the display down, leaving its last frame on screen (the
// full-screen display) so what's printed next follows it. Safe to call more
// than once.
func (d *display) stop() {
	d.once.Do(func() {
		close(d.quit)
		<-d.done
		if d.tui != nil {
			s := d.snap()
			d.hist.Record(s.Now, s.Rate, s.RateOK && s.RateSettled, s.Reading)
			d.tui.Stop(s)
		}
	})
}

// restore puts the terminal back without a last frame (after a panic).
func (d *display) restore() {
	if d.tui != nil {
		d.tui.Restore()
	}
}
