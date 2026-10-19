// Package scan is qclone --scan and --mask-study (spec qclone-v7.3 section
// 5): a strictly read-only pass over one or more trees that reports how much
// of their data is duplicated, by whole files and by the chunks RevFS would
// store, and, with --duplog, writes one log of every content and every path
// where it appeared.
//
// Nothing in a scanned tree changes: files and folders are opened for
// reading only, through the FS seam; no attribute's value is read, and none
// is written; no part, marker, probe or temporary file is made anywhere; no
// drive setting is touched. The only files a scan creates are the dup log,
// the mask study's numbers and the error file, all outside every scanned
// tree, all through createOutput. Its own output goes to the terminal only.
package scan

import (
	"io"
	"sync"
	"sync/atomic"
	"time"

	"qclone/internal/errlog"
	"qclone/internal/rate"
	"qclone/internal/sim"
	"qclone/internal/status"
	"qclone/internal/tuner"
)

// Mode is what the pass measures.
type Mode int

const (
	Full      Mode = iota // chunks and whole files (--scan)
	FilesOnly             // whole files only (--scan --files-only)
	Study                 // the mask study (--mask-study)
)

// Options configure a scan.
type Options struct {
	Roots     []string // the ROOTs as typed
	Mode      Mode
	DupLog    string // --duplog ("": none)
	MaskStats string // --create-fastcdc-mask-stats ("": none)
	Errors    string // --errors ("": <timestamp>-qclone-errors.txt here)
	Args      []string
	Started   time.Time
	Version   string // "qclone 0.3.0"

	CrossMounts, IgnoreNoatime, Cached bool
	MediumSrc                          string // "ssd" or "hdd" overrides what a disk says

	// Reading an SSD, as copy mode does (5.7).
	Readers, SlowLane, Queue  int
	SlowFixed, NoLanes, Fixed bool
	Tuner                     tuner.Config
	Chunk                     int
	Buffer                    int64 // the memory budget (0: half of available memory)

	Term io.Writer // the terminal (nil: none: nothing is shown)
	// BeforeSummary is called once reading is over, before anything is
	// written or the summary shown: the caller takes its display down.
	BeforeSummary func()

	FS    FS                // nil: the real file systems
	Sim   map[int]sim.Drive // tests only: ROOT index -> a simulated disk under it
	Hooks *Hooks            // tests only
}

// Hooks let tests reach inside a scan (10.1, 10.11, 10.13).
type Hooks struct {
	// AfterFiles, when > 0, calls Pause once that many files are done
	// (a test sends a signal there, or stops the scan).
	AfterFiles int
	Pause      func()
	// Shuffle delays each file's completion a little at random, so files
	// finish in another order (5.11.9).
	Shuffle bool
	// Delay is called before each read of a disk group's files.
	Delay func(group int)
	// Panic panics in the middle of the scan.
	Panic bool
	// SerialHash names chunks on the reading goroutine, one at a time.
	SerialHash bool
	// Tick is called by the control loop every 20 ms.
	Tick func(s *Scan)
	// Hold, when > 0, is the SSD hold's size, under the 1 GiB floor, so a
	// test can fill it without gigabytes of data.
	Hold int64
	// RegionSize, when > 0, is the dispatcher's region (32 MiB otherwise).
	RegionSize int64
	// NoMap makes the clone check find path's extents unreadable.
	NoMap func(path string) bool
}

// Scan is one scan, prepared: its refusals are behind it.
type Scan struct {
	opt  Options
	fsys FS
	verb string // "scan" or "study"

	roots   []*root
	groups  []*group
	budget  int64 // B
	hold    int64 // H, the SSD hold
	errPath string

	duplog, stats *output // the named outputs, created at start

	ft       fileTable // every file (inode) found, by id
	filesMu  sync.Mutex
	byInode  map[[2]uint64]*fileRec // files with more than one link, for their other paths
	dirs     []dirRec
	paths    []pathRec
	exts     map[string]int32
	extNames []string
	pathsMu  sync.Mutex

	idx      *index        // the chunk index (Full)
	studyIdx []*index      // one per candidate (Study)
	study    []*studyCount // the mask study's counts

	// Counters, as the display and the footer give them.
	c counters

	walkDone   atomic.Bool
	stopReason atomic.Value // "", "interrupt" or "memory"
	memPeak    atomic.Int64
	holdPeak   atomic.Int64
	held       atomic.Int64 // bytes in the hold now
	cpuBound   atomic.Bool

	errs *errlog.Log

	applyMu sync.RWMutex // applying a file's chunks (read) against freezing the counts (write)
	frozen  bool         // the counts are being written: nothing more is applied

	cancel     func()       // stops the reading
	namesBytes atomic.Int64 // bytes of folder and file names kept
	runCount   atomic.Int64 // duplicate runs kept
	setBytes   atomic.Int64 // the clone check's set S now
	started    time.Time
	readEnd    time.Time
	whole      *studyWhole
	abandoned  atomic.Bool // a second Ctrl-C: reads in flight are no longer waited for
	hooked     atomic.Bool // the test hook has run

	// The display's (snapshot.go).
	meter    *rate.Meter // bytes read, all disks
	peak     status.Peak
	activeMu sync.Mutex
	active   map[*reading]struct{} // files being read now
	finished atomic.Bool           // the reading is over
}

// counters are the scan's running totals.
type counters struct {
	dirs, links, others, fifos, sockets, devices atomic.Int64
	mountsNotEntered, mountsNoAtime              atomic.Int64
	regularPaths, inodes                         atomic.Int64
	bytesFound                                   atomic.Int64
	dataless                                     atomic.Int64
	filesRead, bytesRead                         atomic.Int64
	bytesSkipped                                 atomic.Int64 // files-only: unique sizes, not read
	unreadable, changed                          atomic.Int64
	recordFiles, recordDirs, recordLinks         atomic.Int64
	chunks, chunkBytes                           atomic.Int64
	applied                                      atomic.Int64 // files whose content is known
	xattrNotes                                   atomic.Int64
}

// root is one ROOT.
type root struct {
	n                           int    // 1-based
	arg                         string // as typed
	abs                         string // made absolute, not symlink-resolved: the dup log's
	vol                         Volume
	dev                         uint64
	atime                       string // "noatime", "read-only" or "ignored"
	group                       *group
	records                     atomic.Int64 // entries carrying a record under it
	recFiles, recDirs, recLinks atomic.Int64
	crossed                     atomic.Bool // records were found under a mount it entered
	fsCanClone                  bool
	cloneCheck                  string // "done", "skipped" or "not-run"
}

// dirRec is one folder: its parent and its name (the ROOT's absolute path
// for a top folder).
type dirRec struct {
	parent int32
	name   string
}

// pathRec is one name of a regular file.
type pathRec struct {
	file *fileRec
	ext  int32 // its extension's row
	dir  int32 // with --duplog (and a file's first path always): its folder
	name string
}
