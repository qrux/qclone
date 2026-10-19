// Package errlog is qclone's error file: one line per error with the
// operation, the path and the reason, created only at the first error, so a
// clean run leaves nothing behind. Errors never go to the terminal or stderr.
package errlog

import (
	"fmt"
	"os"
	"strings"
	"sync"
	"time"
)

// Log collects errors in a file instead of on stderr. The file is only
// created when the first error arrives, so a clean run leaves nothing behind.
type Log struct {
	mu      sync.Mutex
	path    string
	header  string
	f       *os.File
	count   int64
	last    string
	openErr error
	closed  bool
	open    func(path string) (*os.File, error) // creates the file; nil: copy mode's way
	wrote   bool                                // the file was created
}

// DefaultPath is <timestamp>-qclone-errors.txt in the current directory.
func DefaultPath(now time.Time) string {
	return now.Format("20060102-150405") + "-qclone-errors.txt"
}

// New prepares (but does not create) the error file.
func New(path string, args []string, started time.Time) *Log {
	return newLog("errors", path, args, started)
}

func newLog(what, path string, args []string, started time.Time) *Log {
	return &Log{
		path:   path,
		header: fmt.Sprintf("# qclone %s\n# started %s\n# command: qclone %s\n", what, started.Format(time.RFC3339), strings.Join(args, " ")),
	}
}

// Log records one error: what qclone was doing, on which path, and why.
func (l *Log) Log(op, path string, err error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.count++
	l.last = fmt.Sprintf("%s %s: %v", op, path, err)
	l.write(fmt.Sprintf("%s  %-6s %s: %v\n", time.Now().Format(time.RFC3339), op, path, err))
}

// Note records something worth knowing that isn't an error: it isn't
// counted, and doesn't change the exit status.
func (l *Log) Note(op, path, msg string) {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.write(fmt.Sprintf("%s  %-6s %s: note: %s\n", time.Now().Format(time.RFC3339), op, path, msg))
}

// SetOpener makes the file, at the first error, with open instead of copy
// mode's way (appending, mode 0644). The scan's opener checks the path again
// and creates it exclusively, never through a symlink (spec qclone-v7.3
// 5.4.5-6). Call it before anything is logged.
func (l *Log) SetOpener(open func(path string) (*os.File, error)) {
	l.mu.Lock()
	l.open = open
	l.mu.Unlock()
}

// OpenNow creates the file now, with its header, instead of at the first
// error, and returns it: qclone hands it to debug.SetCrashOutput when the
// user names an error file, so a crash's traceback (a panic, a fatal error,
// SIGQUIT) lands there too, not only on stderr, which the terminal display
// can hide.
func (l *Log) OpenNow() (*os.File, error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.f == nil && l.openErr == nil && !l.closed {
		if l.open != nil {
			l.f, l.openErr = l.open(l.path)
		} else {
			l.f, l.openErr = os.OpenFile(l.path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644)
		}
		l.wrote = l.openErr == nil
		if l.openErr == nil {
			l.f.WriteString(l.header)
		}
	}
	return l.f, l.openErr
}

// Written: the file exists (an error or a note was logged and it opened).
func (l *Log) Written() bool {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.f != nil || (l.closed && l.wrote)
}

// write appends line, creating the file first; the caller holds l.mu.
func (l *Log) write(line string) {
	if l.f == nil && l.openErr == nil && !l.closed {
		if l.open != nil {
			l.f, l.openErr = l.open(l.path)
		} else {
			l.f, l.openErr = os.OpenFile(l.path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644)
		}
		l.wrote = l.openErr == nil
		if l.openErr == nil {
			l.f.WriteString(l.header)
		}
	}
	if l.f != nil {
		l.f.WriteString(line)
	}
}

// Count is how many errors were logged.
func (l *Log) Count() int64 {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.count
}

// Last is the most recent error, in one line.
func (l *Log) Last() string {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.last
}

// Path is where errors go.
func (l *Log) Path() string { return l.path }

// WriteErr is why the error file couldn't be written, if it couldn't.
func (l *Log) WriteErr() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.openErr
}

// Close finishes the file with the stop time.
func (l *Log) Close() {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.closed = true
	if l.f != nil {
		fmt.Fprintf(l.f, "# stopped %s, %d errors\n", time.Now().Format(time.RFC3339), l.count)
		l.f.Close()
		l.f = nil
	}
}
