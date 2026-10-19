package main

import (
	"context"
	"errors"
	"io"
	"io/fs"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"

	"qclone/internal/devstat"
	"qclone/internal/exit"
	"qclone/internal/plan"
	"qclone/internal/survey"
)

// runSurvey is --survey PATH: how the files under PATH sit on their disk
// (spec v6.2 5.2). Read-only; numbers only, never a name. Everything it shows
// goes to the terminal; with no terminal it shows nothing (qclone-v7.3 6.10).
func runSurvey(term io.Writer, pos []string, layoutFlag string) int {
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
	say(term, "survey: file system %s, on a disk that says: %s\n", orUnknown(fstype), disk)
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM, syscall.SIGHUP)
	defer cancel()
	r, err := survey.Run(ctx, root, layout, func(n int64) { say(term, "survey: %d files so far\n", n) })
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
