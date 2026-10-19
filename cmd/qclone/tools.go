package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"os/signal"
	"path/filepath"
	"sync/atomic"
	"syscall"
	"time"

	"qclone/internal/devstat"
	"qclone/internal/exit"
	"qclone/internal/plan"
	"qclone/internal/rate"
	"qclone/internal/status"
	"qclone/internal/survey"
	"qclone/internal/ui"
)

// runSurvey is --survey PATH: how the files under PATH sit on their disk
// (spec v6.2 5.2). Read-only; numbers only, never a name. Everything it shows
// goes to the terminal; with no terminal it shows nothing (qclone-v7.3 6.10).
func runSurvey(tty *os.File, fl *flags, pos []string, layoutFlag string) int {
	var term io.Writer
	if tty != nil {
		term = tty
	}
	if len(pos) != 1 {
		return refuse(term, exit.New(exit.Usage, "--survey takes one folder"))
	}
	root := filepath.Clean(pos[0])
	if fi, err := os.Stat(root); err != nil || !fi.IsDir() {
		r := exit.New(exit.NotDir, "the folder given to --survey isn't a folder, or can't be opened")
		return refuse(term, r.Name("the folder given", quote(pos[0])))
	}
	fstype := plan.FSType(root)
	layout := plan.DefaultLayout(fstype)
	if layoutFlag != "" {
		layout, _ = plan.ParseLayout(layoutFlag) // checked with the other flags
	}
	disk := "disk not known"
	if d, err := devstat.ForPath(root); err == nil {
		i := d.Info()
		disk = orUnknown(i.Medium) + ", " + orUnknown(i.Interconnect)
		d.Close()
	}
	// The display: files surveyed and their rate, the disk, what it is.
	start := time.Now()
	meter := rate.New(start)
	var files, nbytes atomic.Int64
	var finished atomic.Bool
	var watch *status.Watcher
	if src, err := devstat.ForPath(root); err == nil {
		watch = status.NewWatcher("source", src)
		defer watch.Close()
	}
	what := fmt.Sprintf("file system %s, on a disk that says: %s", orUnknown(fstype), disk)
	snap := func() status.Snapshot {
		now := time.Now()
		s := status.Snapshot{Now: now, Start: start, Mode: "survey", Unit: "entries", Scanning: !finished.Load(),
			FilesDone: files.Load(), Done: finished.Load(), Extra: []string{what, ui.Bytes(nbytes.Load()) + " in the files surveyed; metadata only, no data read"}}
		if s.Done {
			s.FilesTotal = s.FilesDone
		}
		s.Rate, s.RateOK = meter.Rate(now)
		s.RateSettled = meter.Settled()
		s.Avg, _ = meter.Average(now)
		s.Peak = max(s.Rate, s.Avg)
		if watch != nil {
			watch.Poll(now, false)
			s.Devices = []status.DeviceView{watch.View()}
		}
		return s
	}
	disp := startDisplay(tty, fl, []string{pos[0]}, start, snap)
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM, syscall.SIGHUP)
	defer cancel()
	r, err := survey.Run(ctx, root, layout, func(n, b int64) {
		files.Store(n)
		nbytes.Store(b)
		meter.Add(1, time.Now())
	})
	finished.Store(true)
	disp.stop()
	if err != nil {
		why := err
		var pe *fs.PathError
		if errors.As(err, &pe) {
			why = pe.Err // the reason, not the path
		}
		say(term, "qclone: survey stopped: %v\n", why)
		if ctx.Err() != nil {
			return exit.Stopped
		}
		return exit.Errors
	}
	say(term, "survey: %s\n", what)
	for _, l := range r.Lines() {
		say(term, "%s\n", l)
	}
	return exit.OK
}

func orUnknown(s string) string {
	if s == "" {
		return "unknown"
	}
	return s
}
