package main

import (
	"os"
	"time"

	"qclone/internal/exit"
	"qclone/internal/ui"
)

var quote = ui.ShellQuote

func runScan(t *os.File, mode string, f *flags, rd *reading, pos, args []string, started time.Time) int {
	return exit.Internal
}

func runRemove(t *os.File, f *flags, pos, args []string, started time.Time) int {
	return exit.Internal
}
