package scan

import (
	"strings"
	"sync"
	"sync/atomic"

	"qclone/internal/devstat"
	"qclone/internal/dispatch"
	"qclone/internal/extent"
	"qclone/internal/rate"
	"qclone/internal/sim"
	"qclone/internal/status"
)

// A file's state.
const (
	stFound      uint32 = iota // found by the walk, not read (yet)
	stDone                     // read to the end, checked, and counted
	stUnique                   // files-only: its size is unique, so it wasn't read
	stUnreadable               // couldn't be opened or read
	stChanged                  // changed while it was read
)

// fileRec is one regular file (an inode), as the scan keeps it: about 110
// bytes, and a path reference (5.13.5).
type fileRec struct {
	id    uint32 // its number in the file table
	key   uint64 // canonical key: root number in the top 16 bits, position in the root's walk below
	root  *root
	group *group
	m     meta
	clone bool // its file system can clone (5.10.6)

	open    int32 // the path it's read by: its first in walk order
	min     int32 // its first path in byte order: the one its rows and waste go to
	npaths  int32
	hashKey uint64 // the SSD's order in: a hash of its path

	state  atomic.Uint32
	cid    [16]byte // its content id (5.10.2), in memory only
	record bool     // it carries a user.qrux.revfs.* attribute

	dupBytes  atomic.Int64 // its duplicate chunk bytes (5.11.6)
	involved  atomic.Bool  // shares a chunk with something (5.10.7)
	shared    int64        // bytes whose blocks back an earlier file (5.10.10)
	unknown   bool         // its sharing couldn't be seen (5.10.12)
	sharedDup int64        // of its duplicate chunk bytes, those whose blocks are shared
	runs      []span       // its duplicate runs (cloning file systems only), under runLock

	extents []extent.Extent // a spinning source's: where it sits on the disk
	dp      *dispatch.File  // an SSD's: the dispatcher's view of it
}

// span is a byte range of a file.
type span struct{ off, n int64 }

// runLocks guard files' duplicate runs, striped by file.
var runLocks [256]sync.Mutex

// runsAdded counts duplicate runs kept, for the memory budget.
var runsAdded atomic.Int64

func (f *fileRec) addRun(off, n int64) {
	if !f.clone {
		return
	}
	l := &runLocks[(f.key*0x9E3779B97F4A7C15)>>56]
	l.Lock()
	f.runs = append(f.runs, span{off, n})
	l.Unlock()
	runsAdded.Add(1)
}

// group is a disk and the ROOTs on it (5.6): read with its own profile,
// readers and walk, and at the same time as the other groups.
type group struct {
	n     int
	name  string // the disk's name, or "unknown"
	hdd   bool
	how   string // "disk" or "flag"
	roots []*root
	src   devstat.Source // its counters (nil when the disk isn't known)
	drive sim.Drive      // tests only: a simulated disk
	files []*fileRec     // in walk order (a spinning source's, and files-only's)
	d     *dispatch.Dispatcher

	filesRead, bytesRead         atomic.Int64
	filesFound, bytesFound       atomic.Int64
	stalls, deferred, fragmented atomic.Int64
	problem                      atomic.Value // string: why the disk is in the problem state
	meter                        *rate.Meter
	watch                        *status.Watcher // its counters, for the display
	walked                       atomic.Bool     // its walk has stopped
	walkComplete                 atomic.Bool     // its walk got to the end
	sweeping                     atomic.Bool     // a spinning disk's reads have begun: its totals are known
	openCap                      int             // N, the open-files cap (an SSD's)
	pending                      atomic.Int64    // files pushed to the dispatcher and not yet done with
	capWhy                       string
}

func (g *group) trouble(why string) { g.problem.CompareAndSwap(nil, why) }

func (g *group) problemNow() string {
	if s, ok := g.problem.Load().(string); ok {
		return s
	}
	return ""
}

// extOf is a path's extension (5.11.2): after the last dot of its last
// component, 1 to 12 ASCII letters, digits, _, - or +, lowercased; "(none)"
// when there's no dot, it's the first byte, or nothing follows it;
// "(other)" for anything else.
func extOf(name string) string {
	i := strings.LastIndexByte(name, '.')
	if i <= 0 || i == len(name)-1 {
		return "(none)"
	}
	e := name[i+1:]
	if len(e) > 12 {
		return "(other)"
	}
	b := []byte(e)
	for k, c := range b {
		switch {
		case c >= 'A' && c <= 'Z':
			b[k] = c + 'a' - 'A'
		case c >= 'a' && c <= 'z', c >= '0' && c <= '9', c == '_', c == '-', c == '+':
		default:
			return "(other)"
		}
	}
	return string(b)
}

// The size buckets (5.11.3).
var bucketNames = []string{"0", "1B-4KiB", "4KiB-64KiB", "64KiB-1MiB", "1MiB-16MiB", "16MiB-256MiB", "256MiB-4GiB", "4GiB+"}

func bucketOf(size int64) int {
	switch {
	case size == 0:
		return 0
	case size < 4<<10:
		return 1
	case size < 64<<10:
		return 2
	case size < 1<<20:
		return 3
	case size < 16<<20:
		return 4
	case size < 256<<20:
		return 5
	case size < 4<<30:
		return 6
	}
	return 7
}
