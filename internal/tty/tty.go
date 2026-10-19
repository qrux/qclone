// Package tty opens the terminal that qclone writes its own output to. qclone
// never writes to standard output (spec qclone-v7.3 5.17.1, 8.5): its display,
// summaries and reports go to /dev/tty, and only when that's a terminal, so
// they reach a pair of eyes and never a pipe or a log. With no terminal (a
// script, cron, no controlling terminal) nothing is shown; the exit status
// and the error file say how it went.
package tty

import (
	"os"
	"syscall"

	"qclone/internal/ui"
)

// Open returns /dev/tty opened O_WRONLY | O_NOCTTY | O_CLOEXEC, if it opens
// and is a terminal; otherwise nil.
func Open() *os.File {
	f, err := os.OpenFile("/dev/tty", os.O_WRONLY|syscall.O_NOCTTY|syscall.O_CLOEXEC, 0)
	if err != nil {
		return nil
	}
	if !ui.IsTerminal(f) {
		f.Close()
		return nil
	}
	return f
}
