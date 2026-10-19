package main

import (
	"context"
	"fmt"
	"io"
	"os"
	"os/signal"
	"runtime/debug"
	"syscall"
	"time"

	"qclone/internal/exit"
	"qclone/internal/scan"
)

// testHook is set only by tests' builds (-ldflags "-X main.testHook=panic"):
// "panic" makes a scan or a copy panic part way, to test exit 4.
var testHook = ""

// scanHooks reach inside a scan from this package's tests.
var scanHooks *scan.Hooks

// runScan is --scan and --mask-study (spec qclone-v7.3 5.1, 5.21).
func runScan(t *os.File, mode string, f *flags, rd *reading, pos, args []string, started time.Time) (code int) {
	var term io.Writer
	if t != nil {
		term = t
	}
	m := scan.Full
	switch {
	case mode == "mask-study":
		m = scan.Study
	case f.filesOnly:
		m = scan.FilesOnly
	}
	hooks := scanHooks
	if testHook == "panic" {
		hooks = &scan.Hooks{Panic: true}
	}
	var disp *display
	s, err := scan.Prepare(scan.Options{
		Roots: pos, Mode: m, DupLog: f.duplog, MaskStats: f.maskStats, Errors: f.errors,
		Args: args, Started: started, Version: versionString(),
		CrossMounts: f.crossMounts, IgnoreNoatime: f.ignoreNoatime, Cached: f.cached, MediumSrc: f.mediumSrc,
		Readers: rd.readers, SlowLane: rd.slowLane, Queue: rd.queue, SlowFixed: rd.slowFixed,
		NoLanes: f.noLanes, Fixed: f.fixed, Tuner: rd.tuner, Chunk: rd.chunk, Buffer: rd.buffer,
		Term: term, Hooks: hooks, BeforeSummary: func() { disp.stop() },
	})
	if err != nil {
		if r, ok := err.(*exit.Refusal); ok {
			return refuse(term, r)
		}
		return refuse(term, exit.New(exit.Internal, "the scan couldn't start"))
	}
	// A panic: the trace to the error file, which is kept; the dup log is
	// left as it is, empty, since the scan's state can't be trusted (5.18.8).
	crashTo(f.errors, s.ErrorFile)
	disp = startDisplay(t, f, pos, started, s.Snapshot)
	defer func() {
		if r := recover(); r != nil {
			disp.restore()
			s.LogPanic(fmt.Errorf("%v\n%s", r, debug.Stack()))
			say(term, "qclone: stopped by an internal error; details in the error file (exit %d)\n", exit.Internal)
			code = exit.Internal
		}
	}()
	// Ctrl-C (or SIGTERM, SIGHUP): the first stops cleanly and writes what
	// the scan has, marked partial; the second stops waiting for reads in
	// flight; the third stops at once, leaving the dup log without its
	// footer (5.18.5).
	sigs := make(chan os.Signal, 3)
	signal.Notify(sigs, os.Interrupt, syscall.SIGTERM, syscall.SIGHUP)
	defer signal.Stop(sigs)
	done := make(chan struct{})
	defer close(done)
	go func() {
		n := 0
		for {
			select {
			case <-done:
				return
			case <-sigs:
				n++
				switch n {
				case 1:
					s.Stop("interrupt")
				case 2:
					s.Abandon()
				default:
					disp.restore()
					os.Exit(exit.Stopped)
				}
			}
		}
	}()
	return s.Run(context.Background()).Code
}
