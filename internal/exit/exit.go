// Package exit holds qclone's exit statuses (spec qclone-v7.3 5.20) and the
// refusal that carries one: one code per outcome and per kind of refusal, so
// a script tells them apart by the status alone, since with no terminal
// qclone prints nothing.
package exit

import (
	"fmt"
	"strings"
)

// The codes. 5 to 9 and 23 to 129 are unused, so later refusals can be added
// without renumbering.
const (
	OK       = 0   // done
	Errors   = 1   // done, with errors (the error file lists them)
	Usage    = 2   // bad usage: an unknown flag, a bad value, a missing or extra argument
	Memory   = 3   // --scan or --mask-study stopped at its memory budget
	Internal = 4   // stopped by an internal error (a panic)
	NoAtime  = 10  // a ROOT's volume isn't mounted noatime or read-only
	Inside   = 11  // an output would be inside a folder given
	Exists   = 12  // --duplog or --create-fastcdc-mask-stats names something that exists
	Create   = 13  // an output can't be created
	Nested   = 14  // one ROOT is inside another
	NotDir   = 15  // a ROOT (or --survey's folder) isn't a folder, or can't be opened
	Flags    = 16  // flags that don't go together
	Hold     = 17  // --buffer leaves no room for the SSD hold
	ReadOnly = 18  // --remove-revfs-xattrs on a volume mounted read-only
	Source   = 19  // a source doesn't exist, or isn't a file, folder or link
	DstFile  = 20  // the destination exists and isn't a folder
	Into     = 21  // copying into itself
	Collide  = 22  // two sources would be copied to the same place
	Stopped  = 130 // Ctrl-C, SIGTERM or SIGHUP
)

// Refusal is why qclone won't start. It changes nothing and creates nothing.
// Lines name flags, arguments by number, and at most a volume's mount point,
// never anything inside a volume, so they may go to stderr when there's no
// terminal; the last ends with the code in parentheses. Paths are lines for
// the terminal only, naming the arguments the reason names ("qclone: root 2
// is '/Volumes/Old/Backup'").
type Refusal struct {
	Code  int
	Lines []string
	Paths []string
}

func (r *Refusal) Error() string { return strings.Join(r.Lines, "\n") }

// New is a one-line refusal: "qclone: " + the reason + " (exit N)".
func New(code int, format string, a ...interface{}) *Refusal {
	return &Refusal{Code: code, Lines: []string{fmt.Sprintf("qclone: "+format+" (exit %d)", append(a, code)...)}}
}

// Block is a refusal of several lines, given whole (each with its own
// "qclone: " where it wants one); " (exit N)" is added to the last.
func Block(code int, lines ...string) *Refusal {
	l := append([]string(nil), lines...)
	l[len(l)-1] += fmt.Sprintf(" (exit %d)", code)
	return &Refusal{Code: code, Lines: l}
}

// Name adds a terminal-only line naming one argument by its path, quoted.
func (r *Refusal) Name(what, quoted string) *Refusal {
	r.Paths = append(r.Paths, fmt.Sprintf("qclone: %s is %s", what, quoted))
	return r
}

// HelpLine follows every refusal: the usage text isn't printed after one.
const HelpLine = "qclone --help lists the exit codes"
