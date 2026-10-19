package main

import (
	"fmt"
	"io"
	"os"
	"os/signal"
	"runtime/debug"
	"syscall"
	"time"

	"qclone/internal/cleanup"
	"qclone/internal/exit"
)

// removeHooks reach inside a run from this package's tests.
var removeHooks func(*cleanup.Options)

// runRemove is --remove-revfs-xattrs (spec qclone-v7.3 section 7).
func runRemove(t *os.File, f *flags, pos, args []string, started time.Time) (code int) {
	var term io.Writer
	if t != nil {
		term = t
	}
	var disp *display
	opt := cleanup.Options{Roots: pos, Apply: f.apply, CrossMounts: f.crossMounts, Errors: f.errors,
		Args: args, Started: started, Term: term, Panic: testHook == "panic", BeforeReport: func() { disp.stop() }}
	if removeHooks != nil {
		removeHooks(&opt)
	}
	r, err := cleanup.Prepare(opt)
	if err != nil {
		if ref, ok := err.(*exit.Refusal); ok {
			return refuse(term, ref)
		}
		return refuse(term, exit.New(exit.Internal, "the run couldn't start"))
	}
	crashTo(f.errors, r.ErrorFile)
	disp = startDisplay(t, f, pos, started, r.Snapshot)
	defer func() {
		if p := recover(); p != nil {
			disp.restore()
			r.LogPanic(fmt.Errorf("%v\n%s", p, debug.Stack()))
			say(term, "qclone: stopped by an internal error; details in the error file (exit %d)\n", exit.Internal)
			code = exit.Internal
		}
	}()
	sigs := make(chan os.Signal, 2)
	signal.Notify(sigs, os.Interrupt, syscall.SIGTERM, syscall.SIGHUP)
	defer signal.Stop(sigs)
	go func() {
		if _, ok := <-sigs; ok {
			r.Stop()
		}
	}()
	return r.Do()
}
