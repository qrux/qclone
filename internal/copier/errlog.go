package copier

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"
)

// ErrorLog collects errors in a file instead of on stderr. The file is only
// created when the first error arrives, so a clean run leaves nothing behind.
type ErrorLog struct {
	mu      sync.Mutex
	path    string
	header  string
	f       *os.File
	count   int64
	last    string
	openErr error
	closed  bool
}

// DefaultErrorPath is <timestamp>-qclone-errors.txt in the current directory.
func DefaultErrorPath(now time.Time) string {
	return now.Format("20060102-150405") + "-qclone-errors.txt"
}

// NewErrorLog prepares (but does not create) the error file.
func NewErrorLog(path string, args []string, started time.Time) *ErrorLog {
	return newLog("errors", path, args, started)
}

// MismatchPath is where source files that don't match their own hash
// records are listed: beside the error file, named like it.
func MismatchPath(errPath string, now time.Time) string {
	dir, base := filepath.Split(errPath)
	if strings.HasSuffix(base, "-qclone-errors.txt") {
		return filepath.Join(dir, strings.TrimSuffix(base, "-qclone-errors.txt")+"-qclone-mismatch.txt")
	}
	return filepath.Join(dir, now.Format("20060102-150405")+"-qclone-mismatch.txt")
}

// NewMismatchLog prepares (but does not create) the mismatch file.
func NewMismatchLog(path string, args []string, started time.Time) *ErrorLog {
	return newLog("hash mismatches", path, args, started)
}

func newLog(what, path string, args []string, started time.Time) *ErrorLog {
	return &ErrorLog{
		path:   path,
		header: fmt.Sprintf("# qclone %s\n# started %s\n# command: qclone %s\n", what, started.Format(time.RFC3339), strings.Join(args, " ")),
	}
}

// Log records one error: what qclone was doing, on which path, and why.
func (l *ErrorLog) Log(op, path string, err error) {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.count++
	l.last = fmt.Sprintf("%s %s: %v", op, path, err)
	l.write(fmt.Sprintf("%s  %-6s %s: %v\n", time.Now().Format(time.RFC3339), op, path, err))
}

// Note records something worth knowing that isn't an error: it isn't
// counted, and doesn't change the exit status.
func (l *ErrorLog) Note(op, path, msg string) {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.write(fmt.Sprintf("%s  %-6s %s: note: %s\n", time.Now().Format(time.RFC3339), op, path, msg))
}

// write appends line, creating the file first; the caller holds l.mu.
func (l *ErrorLog) write(line string) {
	if l.f == nil && l.openErr == nil && !l.closed {
		l.f, l.openErr = os.OpenFile(l.path, os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o644)
		if l.openErr == nil {
			l.f.WriteString(l.header)
		}
	}
	if l.f != nil {
		l.f.WriteString(line)
	}
}

// Count is how many errors were logged.
func (l *ErrorLog) Count() int64 {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.count
}

// Last is the most recent error, in one line.
func (l *ErrorLog) Last() string {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.last
}

// Path is where errors go.
func (l *ErrorLog) Path() string { return l.path }

// WriteErr is why the error file couldn't be written, if it couldn't.
func (l *ErrorLog) WriteErr() error {
	l.mu.Lock()
	defer l.mu.Unlock()
	return l.openErr
}

// Close finishes the file with the stop time.
func (l *ErrorLog) Close() {
	l.mu.Lock()
	defer l.mu.Unlock()
	l.closed = true
	if l.f != nil {
		fmt.Fprintf(l.f, "# stopped %s, %d errors\n", time.Now().Format(time.RFC3339), l.count)
		l.f.Close()
		l.f = nil
	}
}
