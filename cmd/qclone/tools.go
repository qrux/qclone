package main

import (
	"context"
	"fmt"
	"os"
	"os/signal"
	"path/filepath"
	"time"

	"qclone/internal/devstat"
	"qclone/internal/plan"
	"qclone/internal/survey"
)

// runSurvey is --survey PATH: how the files under PATH sit on their disk
// (spec v6.2 5.2). Read-only; numbers only, never a name.
func runSurvey(pos []string, layoutFlag string) int {
	if len(pos) != 1 {
		fmt.Fprintf(os.Stderr, "qclone: --survey takes one folder\n")
		return 2
	}
	root := filepath.Clean(pos[0])
	if fi, err := os.Stat(root); err != nil || !fi.IsDir() {
		fmt.Fprintf(os.Stderr, "qclone: --survey: not a folder\n")
		return 2
	}
	fstype := plan.FSType(root)
	layout := plan.DefaultLayout(fstype)
	if layoutFlag != "" {
		l, err := plan.ParseLayout(layoutFlag)
		if err != nil {
			fmt.Fprintf(os.Stderr, "qclone: %v\n", err)
			return 2
		}
		layout = l
	}
	disk := "disk not known"
	if d, err := devstat.ForPath(root); err == nil {
		i := d.Info()
		disk = fmt.Sprintf("%s, %s", orUnknown(i.Medium), orUnknown(i.Interconnect))
		d.Close()
	}
	fmt.Printf("survey: file system %s, on a disk that says: %s\n", orUnknown(fstype), disk)
	ctx, cancel := signal.NotifyContext(context.Background(), os.Interrupt)
	defer cancel()
	r, err := survey.Run(ctx, root, layout, func(n int64) { fmt.Printf("survey: %d files so far\n", n) })
	if err != nil {
		fmt.Fprintf(os.Stderr, "qclone: survey stopped: %v\n", err)
		return 1
	}
	for _, l := range r.Lines() {
		fmt.Println(l)
	}
	return 0
}

func orUnknown(s string) string {
	if s == "" {
		return "unknown"
	}
	return s
}

// runMtimeProbe is --mtime-probe DIR: how the file system holding DIR keeps
// a modification time it's given in nanoseconds (spec v6.2 5.11.1 item 35:
// HFS+ keeps whole seconds; does it drop the fraction or round it?). It
// makes one hidden file in DIR, sets its time three ways, reads each back,
// and removes the file. It prints no path.
func runMtimeProbe(pos []string) int {
	if len(pos) != 1 {
		fmt.Fprintf(os.Stderr, "qclone: --mtime-probe takes one folder\n")
		return 2
	}
	dir := pos[0]
	p := filepath.Join(dir, fmt.Sprintf(".qclone-mtime-probe-%d", os.Getpid()))
	f, err := os.OpenFile(p, os.O_WRONLY|os.O_CREATE|os.O_EXCL, 0o600)
	if err != nil {
		fmt.Fprintf(os.Stderr, "qclone: can't make the probe file: %v\n", err)
		return 1
	}
	f.Close()
	defer os.Remove(p) // qclone's own probe file
	fmt.Printf("mtime-probe: file system %s\n", orUnknown(plan.FSType(dir)))
	base := time.Date(2026, 10, 14, 10, 2, 40, 0, time.UTC)
	verdicts := map[string]int{}
	for _, frac := range []int{123456789, 499999999, 500000000, 700000000, 999999999} {
		want := base.Add(time.Duration(frac))
		if err := os.Chtimes(p, want, want); err != nil {
			fmt.Fprintf(os.Stderr, "qclone: setting the time: %v\n", err)
			return 1
		}
		fi, err := os.Stat(p)
		if err != nil {
			fmt.Fprintf(os.Stderr, "qclone: reading it back: %v\n", err)
			return 1
		}
		got := fi.ModTime().UTC()
		v := "something else"
		switch {
		case got.Equal(want):
			v = "kept"
		case got.Equal(want.Truncate(time.Second)) && !want.Round(time.Second).Equal(got):
			v = "dropped"
		case got.Equal(want.Round(time.Second)) && !want.Truncate(time.Second).Equal(got):
			v = "rounded"
		case got.Equal(want.Truncate(time.Second)):
			v = "dropped or rounded"
		}
		verdicts[v]++
		fmt.Printf("mtime-probe: set .%09d, read back .%09d (whole second %+d): %s\n", frac, got.Nanosecond(), got.Unix()-want.Unix(), v)
	}
	switch {
	case verdicts["kept"] == 5:
		fmt.Println("mtime-probe: this file system keeps nanoseconds")
	case verdicts["dropped"] > 0 && verdicts["rounded"] == 0 && verdicts["something else"] == 0:
		fmt.Println("mtime-probe: this file system DROPS the fraction (truncates to the second)")
	case verdicts["rounded"] > 0 && verdicts["dropped"] == 0 && verdicts["something else"] == 0:
		fmt.Println("mtime-probe: this file system ROUNDS to the nearest second")
	default:
		fmt.Println("mtime-probe: no single rule fits; see the lines above")
	}
	return 0
}
