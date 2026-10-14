// Package copier is qclone's engine.
//
// One goroutine walks the sources and queues files (copying can start before
// the walk ends). A pool of workers goes through a gate; each worker that gets
// through asks a dispatcher for a chunk, reads it, and writes it at the same
// offset in a hidden temporary file beside the destination. So a big file is
// read by several workers at once and many small files are copied side by
// side. When a file's last chunk lands, the temporary file gets the source's
// mode and times and is renamed into place, so a destination file is either
// the old one or a complete new one, never half-written.
//
// Files are cut into regions (32 MiB), each judged on its own: unknown until a
// read of it comes back, then fresh while its reads take less than StuckAfter
// (50 ms), or slow, and quarantined, once one doesn't. A read is one command to
// the drive (the chunk is the largest read the disk takes at once), so reads in
// flight count what the drive counts, and never exceed the queue length Q,
// measured at the start (calibrate.go): nothing waits in macOS's queue, where a
// fresh read would sit behind slow ones and be judged by the wait. Slow files
// are quarantined: only R of them at a time (the slow lane, R measured, at most
// Q - 8), fewest bytes left first, get reads, one each; the rest are paused.
// The other slots explore: W flying reads of fresh regions (W tuned); when
// there's no fresh work, tries of unknown regions, breadth first; and with
// nothing to try, probes, which read slow regions again, stalest verdict first.
// 8 slots (the reserve) are never the slow lane's, and once slow work fills
// the queue, probes still come first on 8, so probing never stops.
package copier

import (
	"context"
	"errors"
	"fmt"
	"hash/fnv"
	"io"
	"io/fs"
	"math"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

	"qclone/internal/devstat"
	"qclone/internal/extent"
	"qclone/internal/plan"
	"qclone/internal/rate"
	"qclone/internal/revfs"
	"qclone/internal/sign"
	"qclone/internal/sim"
	"qclone/internal/tuner"
)

// Options configure a run.
type Options struct {
	Readers      int           // flying reads at the start (W)
	Tuner        tuner.Config  // for W; Tuner.MaxReaders is an optional limit
	SlowLane     int           // R at the start; R is measured unless SlowFixed
	SlowFixed    bool          // keep R at SlowLane (0: no slow lane)
	Queue        int           // Q, the most reads in flight; 0: measured at the start, else 32
	NoLanes      bool          // read every region alike, in order, Readers at a time (rclone's way, to compare)
	StuckAfter   time.Duration // a read in flight this long is slow (0: 50 ms)
	Chunk        int           // bytes per read (0: the largest read the source disk takes in one command, at most 256 KiB)
	RegionSize   int64         // 0: 32 MiB
	Fixed        bool          // never change W or R
	Cached       bool          // read and write through the OS cache
	ModifyWindow time.Duration // mtimes this close count as equal
	Retries      int           // read attempts per chunk
	Errors       *ErrorLog
	Sim          sim.Drive   // pretend the source is this drive
	Rescue       bool        // install files with unreadable ranges, zeros there
	Order        plan.Order  // the order files are copied in, to a solid-state destination
	Layout       plan.Layout // the order files land in, on a spinning destination

	Signer     sign.Signer   // signs each record (nil: records are unsigned)
	Mismatches *ErrorLog     // where source files that don't match their own records are listed
	Verify     bool          // read each file back from the destination and hash that (--verify)
	StallLine  time.Duration // a read this slow puts its disk in the problem state (0: 500 ms)

	SrcMedium, DstMedium string // "ssd" or "hdd" to override what the disk says (--medium-src, --medium-dst)
	Buffer               int64  // RAM for the reorder buffer (0: the smaller of free and half of available)
	Scratch              string // a folder on a spare SSD for what the buffer can't hold in RAM
	NoERC                bool   // don't cap a spinning source's error recovery (--no-erc)
}

// hashWindow is how many found files hash order chooses among.
const hashWindow = 1024

const (
	defaultStuckAfter = 50 * time.Millisecond
	defaultChunk      = 256 << 10
	defaultRegion     = 32 << 20
	defaultQueue      = 32                     // a SATA drive's command queue, when nothing better is known
	maxQueue          = 256                    // workers in the pool
	probeReserve      = 8                      // slots kept for probing (half a queue of 16 or less): R is at most Q - 8
	maxOpenFiles      = 1024                   // files open at once (two descriptors each): explored, paused, or being read
	controlTick       = 20 * time.Millisecond  // marking stuck reads, stepping the tuners
	dispatchTick      = 20 * time.Millisecond  // the dispatcher looks again at least this often
	starvedAfter      = 100 * time.Millisecond // a lane short of work this long: nothing to measure
)

// Lanes a read can go out in.
const (
	laneFly   = iota // a fresh region's chunk: one of W
	laneSlow         // a slow region's chunk: counted as stuck from the start
	laneTry          // the first read of an unknown region
	laneProbe        // a slow region read again, to see whether it's still slow
	nLanes
)

// Active is one file in flight.
type Active struct {
	Show        string
	Size        int64
	Done        int64
	Rate        float64
	RateOK      bool
	Age         time.Duration
	Reading     bool // a read of it is in flight now
	Quarantined bool // nothing fresh left in it, and some of it is slow: it moves only in the slow lane
	Recovered   bool // it has had slow reads, and now a fresh region of it is being read
	SlowLane    bool // it holds a place in the slow lane: its slow work is being read
}

// DeviceView is one disk as the display shows it.
type DeviceView struct {
	Role    string // "source", "dest" or "source+dest"
	Info    devstat.Info
	Rates   devstat.Rates
	OK      bool          // rates are from two good samples
	Idle    bool          // the disk did nothing qclone cares about for the whole history kept
	Window  time.Duration // what the rates are averaged over; when Idle, how long it has been idle
	Errors  uint64        // read+write errors since qclone started
	Retries uint64
}

// Snapshot is everything the display needs, taken at one moment.
type Snapshot struct {
	Now, Start                                       time.Time
	Scanning                                         bool
	FilesTotal, FilesDone, FilesSkipped, FilesFailed int64
	Links, Dirs                                      int64
	BytesTotal, BytesDone, BytesSkipped, BytesFailed int64
	Rate                                             float64
	RateOK                                           bool
	RateSettled                                      bool // the rate is measured between completions, not from the start (rate.Meter.Settled)
	Avg                                              float64
	Peak                                             float64
	Idle                                             time.Duration
	Active                                           []Active
	Tuner                                            tuner.Status
	Devices                                          []DeviceView
	Errors                                           int64
	ErrorFile                                        string
	LastError                                        string
	Retries                                          int64
	SlowTuner                                        tuner.Status // R; Mode "off" when there's no slow lane
	Queue                                            int          // Q
	QueueHow                                         string       // "measured", "set", or "default" (no fresh data to measure)
	SlowLane                                         int          // R
	InFly, InSlow, InTry, InProbe                    int          // reads in flight in each lane
	Reserve                                          int          // slots kept for probing: never the slow lane's, and probes first once slow work fills the queue
	Filling                                          bool         // everything explored and nothing fresh: slow work fills the queue, probes first on the reserve
	Probed, ProbedFresh                              int64        // probes finished, and of those, the ones that came back fresh
	Sweep                                            int          // the probes' current pass over the slow regions, from 1 (0: no probe yet)
	SweepDone, SweepOf                               int          // slow regions judged again this pass, of all of them
	ChunkHow                                         string       // "set", "disk" (the disk's largest read, or 256 KiB if it takes more), "measured" (the disk's counters showed reads cut up: measureSplit), or "default" (no limit known)
	Reading                                          int          // reads in flight now
	Stuck, PeakStuck                                 int          // reads in flight over StuckAfter (or in the slow lane), now and at most
	Quarantined                                      int          // slow regions with chunks waiting
	Chunk                                            int
	BytesResumed                                     int64 // carried over from earlier runs' partial files
	BytesZeroed                                      int64 // zeros written for unreadable ranges (--rescue)
	BadRanges, BadBytes, BadFiles, FilesRescued      int64 // unreadable ranges found, and files installed with zeros
	Rescue                                           bool
	Done, Canceled                                   bool

	// v6: records and the problem state.
	Signed, SigReused, SignFailed           int64         // signatures made, reused from the source, failed
	SignTime                                time.Duration // the enclave's time for the signatures made
	Signing                                 bool          // a key signs the records
	Mismatches                              int64         // source files that don't match their own records
	MismatchFile                            string
	HashDiffers                             int64  // files copied though size and time matched, because the hashes didn't
	ReadBack, Verified                      int64  // files hashed by reading the part back, and read back for --verify
	SrcRecords, SrcHad, SrcHeld, SrcRefused int64  // source records written, already there, held back, refused
	SrcProblem, DstProblem                  string // why each disk is in the problem state ("" when it isn't)

	// v6: profiles and the ordered writer.
	SrcProfile, DstProfile       string // "ssd" or "hdd"
	SrcProfileHow, DstProfileHow string // "from the disk", "set", or "not known"
	Ordered                      bool   // a spinning destination: one writer, in layout order
	Layout                       string
	BufferHeld, BufferPeak       int64 // bytes read ahead and waiting for the writer, now and at most
	BufferRAM                    int64 // the RAM budget
	ScratchHeld, ScratchCap      int64
	Batches                      int64
	FlushTime                    time.Duration
	WriterWaiting                bool  // the writer is waiting for the readers
	LandedAdjacent, LandedApart  int64 // files that landed right after the one before, or not
	LandedSplit                  int64 // files that landed in more than one piece

	// v6: a spinning source.
	Phase                       string // "sweep", "gentle return", "grind" ("" when the source isn't spinning)
	SkippedRanges, SkippedBytes int64  // skipped by skip-ahead (and read errors) in the sweep
	SkipSize                    int64  // skip-ahead's next jump
	Returned, Ground            int64  // bytes the gentle return and the grind got back
	Sweeps                      int    // the elevator's sweeps so far
	Units, UnitsIn              int64  // units planned, and admitted to the elevator
	UnitNow                     string // the unit admitted last
	ERC                         string // what came of capping the source drive's error recovery
}

type file struct {
	show, src, dst, tmp string
	size                int64
	mode                fs.FileMode
	mtime               time.Time
	started             time.Time
	meter               *rate.Meter
	done                atomic.Int64
	refs                atomic.Int64
	reads               atomic.Int64 // reads of it in flight now
	flying              atomic.Int64 // of those, flying reads (fresh regions)
	slowOut             atomic.Int64 // of those, slow-lane reads
	inLane              atomic.Bool  // it holds one of the slow lane's R places
	probing             atomic.Int64 // probes of it in flight now (at most one)
	everSlow            atomic.Bool  // a read of it has been slow
	regions             []*region    // set before the file is listed as active, then never changed
	regionsLeft         int          // regions still with chunks to hand out (the dispatcher's own count)
	key, seq            uint64       // the queue's order: path hash (or seq), then the order found

	once    sync.Once
	sf, df  *os.File
	openErr error

	errMu    sync.Mutex
	failOp   string
	failErr  error
	failed   atomic.Bool
	canceled atomic.Bool

	// Records (records.go).
	srcRec   *revfs.Record // the source's own record, when it describes the file as it is
	hash     *fileHash
	dir      *dirState // its destination directory
	mismatch bool      // what was read doesn't match srcRec
	attrs    *srcAttrs // its source's attributes, read in the walk (a spinning source)

	// The ordered writer's (ordered.go).
	rec        *revfs.Record // hashed, waiting for its batch
	signed     chan struct{} // closed once rec is signed (or signing failed)
	partTagged bool          // its part wears the yellow tag
	mapped     bool          // a .map was saved for it this run

	// A spinning source's (sweep.go).
	extents []extent.Extent // where it sits on the source disk
	pieces  []piece         // waiting to join the elevator
	todo    int64           // bytes to read this run
	skipSet ranges          // skipped, for the gentle return (rangeMu)

	// Rescue (rescue.go). base is the part's name without ".part" when it can
	// be resumed: the plain claim, not a numbered one.
	base     string
	patch    ranges // set when re-reading the zero-filled ranges of a rescued file
	resuming bool   // the part already holds doneSet from an earlier run
	rangeMu  sync.Mutex
	doneSet  ranges
	badSet   ranges
	dirty    bool
	ioMu     sync.Mutex // guards sf, df and closed against the map flusher
	closed   bool
	flushed  time.Time
}

func (f *file) fail(op string, err error) {
	f.errMu.Lock()
	if f.failErr == nil {
		f.failOp, f.failErr = op, err
	}
	f.errMu.Unlock()
	f.failed.Store(true)
}

type job struct {
	f    *file
	r    *region
	off  int64
	n    int
	lane int
}

// slot is one worker's read in flight, as the control loop sees it.
type slot struct {
	mu    sync.Mutex
	r     *region
	start time.Duration // from the run's start; < 0 when not reading
	lane  int           // the lane the read went out in
	stuck bool          // counted in Engine.stuck and r.stuck now
	was   bool          // counted as stuck at some point: not a flying read
}

type dirAttr struct {
	dst   string
	mode  fs.FileMode
	mtime time.Time
}

type devWatch struct {
	role      string
	src       devstat.Source
	first     devstat.Stats
	prevAt    time.Time
	view      DeviceView
	haveFirst bool
	hist      []devSample // one a second, newest last, up to devHistory
}

type devSample struct {
	at time.Time
	s  devstat.Stats
}

// devHistory is how far back a disk's rate may reach to find movement.
const devHistory = 120 * time.Second

// moved reports whether the counters qclone cares about for this role changed.
func (w *devWatch) moved(a, b devstat.Stats) bool {
	switch w.role {
	case "source":
		return b.ReadBytes != a.ReadBytes
	case "dest":
		return b.WriteBytes != a.WriteBytes
	}
	return b.ReadBytes != a.ReadBytes || b.WriteBytes != a.WriteBytes
}

// Engine runs one copy.
type Engine struct {
	plan  *plan.Plan
	opt   Options
	start time.Time

	tuner      *tuner.Tuner // W
	slowTuner  *tuner.Tuner // R; nil when there's no slow lane or it's fixed
	gate       *gate
	stuckAfter time.Duration
	queue      atomic.Int64 // Q
	queueHow   atomic.Value // string
	flying     atomic.Int64 // W
	slowLane   atomic.Int64 // R
	slowOn     atomic.Bool  // the slow tuner is in use (Q leaves room for a slow lane)
	inLane     [nLanes]atomic.Int64
	stuck      atomic.Int64 // reads in flight now that count as stuck
	reading    atomic.Int64 // reads in flight now
	peakStuck  atomic.Int64
	quarantine atomic.Int64  // slow regions with chunks waiting
	filling    atomic.Bool   // everything explored and nothing fresh: slow work fills the queue, probes first on the reserve
	chunk      atomic.Int64  // bytes per read now: Options.Chunk, the disk's largest read, or measured (measureSplit)
	chunkHow   atomic.Value  // string: where the chunk size came from (Snapshot.ChunkHow)
	readCalls  atomic.Int64  // reads of the source qclone has made (every readAt), and their bytes,
	readCallB  atomic.Int64  // for measureSplit to set against the disk's own counts
	split      splitSample   // measureSplit's last sample (the control loop's own)
	probed     atomic.Int64  // probes finished
	probeFresh atomic.Int64  // of those, the ones that came back fresh
	sweepFrom  atomic.Int64  // when the probes' current pass began (nanos from start + 1); 0: no probe yet
	sweeps     atomic.Int64  // passes finished
	sweepDone  atomic.Int64  // slow regions judged again this pass
	sweepOf    atomic.Int64  // slow regions in all
	flyShort   atomic.Int64  // since when W couldn't be filled for lack of fresh work (nanos from start + 1); 0: it could
	slowShort  atomic.Int64  // since when R wasn't in force or couldn't be filled; 0: it was
	nudge      chan struct{} // tells the dispatcher something changed
	seq        atomic.Uint64
	global     *rate.Meter
	peak       atomic.Uint64 // float64 bits

	filesTotal, filesDone, filesSkipped, filesFailed atomic.Int64
	links, dirsSeen                                  atomic.Int64
	bytesTotal, bytesDone, bytesSkipped, bytesFailed atomic.Int64
	readBytes, retries                               atomic.Int64
	bytesResumed, bytesZeroed, filesRescued          atomic.Int64
	badRanges, badBytes, badFiles                    atomic.Int64
	scanning, dispatchDone                           atomic.Bool
	canceled, done                                   atomic.Bool

	q         fileQueue
	want      chan chan job // a worker through the gate asks for a chunk
	quit      chan struct{} // closed when the dispatcher has nothing more
	workers   []slot
	rr        int     // the dispatcher's round-robin position
	lane      []*file // the files holding the slow lane's places (the dispatcher's own)
	filesOpen int     // files with regions still to hand out (the dispatcher's own count)

	mu      sync.Mutex
	active  map[*file]struct{}
	dirs    []dirAttr
	seen    map[string]struct{}
	fold    bool            // the destination ignores letter case
	tmps    map[string]bool // temporary names in use this run (folded)
	scanEnd chan struct{}
	devs    []*devWatch
	srcDev  *devWatch // the one source disk, when there is exactly one

	// Records and the problem state (records.go).
	stallLine                               time.Duration
	srcProblem, dstProblem                  problem
	stopRun                                 context.CancelFunc // stops the run (a destination with a problem)
	dstRes                                  time.Duration      // how finely the destination keeps times
	srcHDD                                  bool               // the source is a spinning disk: its records wait for the end
	held                                    atomic.Int64       // out-of-order chunk bytes held for hashing
	readBack, verified                      atomic.Int64
	signed, sigReused, signFailed, signTime atomic.Int64
	mismatches, hashDiffers                 atomic.Int64
	srcWritten, srcHad, srcHeld, srcRefused atomic.Int64
	srcLater                                []srcRecordJob // records for a spinning source, written at the end (e.mu)
	dirMu                                   sync.Mutex
	dirByDst                                map[string]*dirState
	walkOver                                bool // e.dirMu
	ordered                                 *orderedWriter
	sw                                      *sweeper    // a spinning source's state
	direct                                  atomic.Bool // write straight into parts, even with the ordered writer (it has finished)
	dstHDD                                  bool
	srcHow, dstHow                          string
	startErr                                error                 // why Run can't start (the scratch disk)
	srcResBy                                map[int]time.Duration // e.mu

	readFault func(show string, off int64, n int) error // tests only
}

// New prepares a run.
func New(p *plan.Plan, opt Options) *Engine {
	if opt.Retries < 1 {
		opt.Retries = 1
	}
	if opt.Tuner.MaxReaders < 1 {
		opt.Tuner = tuner.DefaultConfig()
	}
	if opt.RegionSize <= 0 {
		opt.RegionSize = defaultRegion
	}
	if opt.Queue > maxQueue {
		opt.Queue = maxQueue
	}
	if opt.SlowLane < 0 {
		opt.SlowLane = 0
	}
	now := time.Now()
	e := &Engine{
		plan:       p,
		opt:        opt,
		start:      now,
		tuner:      tuner.New(opt.Tuner, opt.Readers, opt.Fixed),
		stuckAfter: opt.StuckAfter,
		global:     rate.New(now),
		active:     map[*file]struct{}{},
		tmps:       map[string]bool{},
		fold:       !caseSensitive(existingAncestor(p.Dst)),
		nudge:      make(chan struct{}, 1),
		want:       make(chan chan job),
		quit:       make(chan struct{}),
		stallLine:  opt.StallLine,
		dirByDst:   map[string]*dirState{},
		dstRes:     revfs.Resolution(existingAncestor(p.Dst)),
	}
	if e.stuckAfter <= 0 {
		e.stuckAfter = defaultStuckAfter
	}
	if e.stallLine <= 0 {
		e.stallLine = defaultStallLine
	}
	if opt.Rescue {
		e.srcTrouble("--rescue: the source is being rescued")
	}
	e.workers = make([]slot, maxQueue)
	for i := range e.workers {
		e.workers[i].start = -1
	}
	e.gate = newGate(0)
	if !opt.NoLanes && !opt.Fixed && !opt.SlowFixed {
		start := opt.SlowLane
		if start < 1 {
			start = 4
		}
		e.slowTuner = tuner.New(slowTunerConfig(maxQueue), start, false)
	}
	switch {
	case opt.NoLanes:
		e.setQueue(e.tuner.Readers(), "set")
	case opt.Queue > 0:
		e.setQueue(opt.Queue, "set")
	default:
		e.setQueue(defaultQueue, "default") // until measured
	}
	if p.Overlap {
		e.seen = map[string]struct{}{}
	}
	e.scanning.Store(true)
	e.openDevices()
	e.setProfiles()
	window := 1
	if opt.Order == plan.OrderHash && e.ordered == nil {
		window = hashWindow
	}
	e.q.init(window)
	switch {
	case opt.Chunk > 0:
		e.chunk.Store(int64(opt.Chunk))
		e.chunkHow.Store("set")
	default:
		c, how := e.commandChunk()
		e.chunk.Store(int64(c))
		e.chunkHow.Store(how)
	}
	return e
}

// commandChunk is the chunk size when none is set: the largest read the
// source disks take in one command, so each read is one command and Q counts
// what the drive counts. (On a bridge that takes 64 KiB, a 256 KiB read is
// four commands, so 32 reads would be 128 commands for a drive that holds 32;
// the rest wait in macOS, and a fresh read waiting behind slow ones takes as
// long as they do.) At most 256 KiB, in whole 4 KiB, and at least 16 KiB.
func (e *Engine) commandChunk() (int, string) {
	var most int64
	for _, w := range e.devs {
		if m := w.view.Info.MaxRead; w.role != "dest" && m > 0 && (most == 0 || m < most) {
			most = m
		}
	}
	if most == 0 {
		return defaultChunk, "default"
	}
	return int(min(max(most&^(4<<10-1), 16<<10), defaultChunk)), "disk"
}

// splitSample is the counters measureSplit compares, at one moment.
type splitSample struct {
	at           time.Time
	disk         devstat.Stats
	calls, bytes int64
}

const (
	splitWindow = 2 * time.Second // what measureSplit measures over
	splitReads  = 16              // the fewest of qclone's reads that make a measurement
)

// measureSplit checks, from the source disk's own counters, that each read is
// one command, for when the disk doesn't publish its limit (commandChunk
// found none, or one larger than what something below actually sends). Over
// each window: if the disk counted half again as many read ops as qclone made
// reads, and as many bytes give or take a fifth (so the traffic is qclone's),
// the reads are being cut up, and the chunk shrinks to the size of the ops:
// the largest power of two at most 1.25 times their average, at least
// 16 KiB. It only shrinks, and leaves a chunk set by --chunk alone.
func (e *Engine) measureSplit(now time.Time) {
	w := e.srcDev
	if w == nil || e.chunkHow.Load() == "set" {
		return
	}
	if !e.split.at.IsZero() && now.Sub(e.split.at) < splitWindow {
		return
	}
	st, err := w.src.Stats()
	if err != nil {
		return
	}
	prev := e.split
	e.split = splitSample{at: now, disk: st, calls: e.readCalls.Load(), bytes: e.readCallB.Load()}
	if prev.at.IsZero() || st.ReadOps < prev.disk.ReadOps || st.ReadBytes < prev.disk.ReadBytes {
		return
	}
	n, b := e.split.calls-prev.calls, e.split.bytes-prev.bytes
	ops, db := int64(st.ReadOps-prev.disk.ReadOps), int64(st.ReadBytes-prev.disk.ReadBytes)
	if n < splitReads || ops < n*3/2 || b <= 0 || db < b*4/5 || db > b*5/4 {
		return
	}
	size := int64(16 << 10)
	for size*2 <= db*5/4/ops {
		size *= 2
	}
	if size < e.chunk.Load() {
		e.chunk.Store(size)
		e.chunkHow.Store("measured")
	}
}

func (e *Engine) openDevices() {
	byName := map[string]*devWatch{}
	add := func(role string, src devstat.Source) {
		name := src.Info().Name
		if w, ok := byName[name]; ok {
			if w.role != role {
				w.role = "source+dest"
			}
			src.Close()
			return
		}
		w := &devWatch{role: role, src: src}
		byName[name] = w
		e.devs = append(e.devs, w)
	}
	if e.opt.Sim != nil {
		add("source", e.opt.Sim)
	} else {
		for _, r := range e.plan.Roots {
			if d, err := devstat.ForPath(r.Src); err == nil {
				add("source", d)
			}
		}
	}
	if d, err := devstat.ForPath(existingAncestor(e.plan.Dst)); err == nil {
		add("dest", d)
	}
	var srcs []*devWatch
	for _, w := range e.devs {
		if w.role != "dest" {
			srcs = append(srcs, w)
		}
	}
	if len(srcs) == 1 {
		e.srcDev = srcs[0]
	}
	for _, w := range e.devs {
		w.view = DeviceView{Role: w.role, Info: w.src.Info()}
	}
	e.pollDevices(time.Now(), true)
}

func existingAncestor(p string) string {
	for {
		if _, err := os.Stat(p); err == nil {
			return p
		}
		parent := filepath.Dir(p)
		if parent == p {
			return p
		}
		p = parent
	}
}

// Run copies everything and returns when done or canceled.
func (e *Engine) Run(ctx context.Context) error {
	defer func() {
		for _, w := range e.devs {
			w.src.Close()
		}
	}()
	if e.startErr != nil {
		return e.startErr
	}
	if err := os.MkdirAll(e.plan.Dst, 0o755); err != nil {
		return err
	}
	parent := ctx
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	e.stopRun = cancel
	e.dirFor(e.plan.Dst, "")
	go func() {
		<-ctx.Done()
		e.q.close()
		e.gate.openAll()
	}()

	var wg sync.WaitGroup // v5's workers
	e.scanEnd = make(chan struct{})
	go func() {
		defer close(e.scanEnd)
		e.scan(ctx)
	}()
	var writerDone chan struct{}
	if w := e.ordered; w != nil {
		writerDone = make(chan struct{})
		go func() {
			defer close(writerDone)
			w.run(ctx, e.scanEnd)
		}()
	}
	if e.sw == nil {
		go e.dispatch(ctx)
		for i := range e.workers {
			wg.Add(1)
			go func(id int) {
				defer wg.Done()
				e.worker(ctx, id)
			}(i)
		}
	}
	stop := make(chan struct{})
	ctlDone := make(chan struct{})
	go func() {
		defer close(ctlDone)
		e.control(stop)
	}()
	flushDone := make(chan struct{})
	go func() {
		defer close(flushDone)
		tick := time.NewTicker(flushEvery / 4)
		defer tick.Stop()
		for {
			select {
			case <-stop:
				return
			case now := <-tick.C:
				e.flushMaps(now)
			}
		}
	}()
	if e.sw != nil {
		e.sweepAll(ctx, writerDone) // a spinning source: it closes the writer itself
	} else {
		wg.Wait()
		if w := e.ordered; w != nil {
			w.close()
			<-writerDone
		}
	}
	<-e.scanEnd // nothing may log after Run returns
	if w := e.ordered; w != nil && w.scratch != nil {
		w.scratch.close()
	}
	close(stop)
	<-ctlDone
	<-flushDone
	if parent.Err() != nil || e.dstProblem.on.Load() {
		e.canceled.Store(true)
	} else {
		e.fixDirs()
	}
	e.writeSourceRecordsLater() // records of files that were installed, even on a stop
	e.pollDevices(time.Now(), true)
	e.done.Store(true)
	return nil
}

func (e *Engine) scan(ctx context.Context) {
	defer func() {
		e.walkEnded()
		e.scanning.Store(false)
		e.q.close()
	}()
	plan.Walk(ctx, e.plan, e.walkSort(), func(en plan.Entry) bool {
		if en.Err != nil {
			e.logErr("scan", en.Src, en.Err)
			return false
		}
		m := en.Info.Mode()
		switch {
		case m.IsDir():
			if !e.prepareDir(en) {
				return false
			}
			e.dirFor(en.Dst, en.Src)
			e.dirsSeen.Add(1)
			e.mu.Lock()
			e.dirs = append(e.dirs, dirAttr{dst: en.Dst, mode: m, mtime: en.Info.ModTime()})
			e.mu.Unlock()
		case m.IsRegular():
			if e.seen != nil {
				key := e.key(en.Dst)
				e.mu.Lock()
				_, dup := e.seen[key]
				e.seen[key] = struct{}{}
				e.mu.Unlock()
				if dup {
					e.logErr("skip", en.Src, fmt.Errorf("an earlier source already copies to %s", en.Dst))
					return true
				}
			}
			size := en.Info.Size()
			f := &file{show: en.Show, src: en.Src, dst: en.Dst, size: size, mode: m, mtime: en.Info.ModTime()}
			f.srcRec = e.readSourceRecord(en.Src, size, f.mtime, e.srcRes(en.Root))
			if fi, err := os.Lstat(en.Dst); err == nil && fi.Mode().IsRegular() && fi.Size() == size && near(fi.ModTime(), en.Info.ModTime(), e.opt.ModifyWindow) && e.unchangedByHash(f, en.Dst, fi) {
				// Unchanged, unless an earlier --rescue installed it with zeros.
				if f.patch = e.loadMarker(f); f.patch == nil {
					e.filesSkipped.Add(1)
					e.bytesSkipped.Add(size)
					return true
				}
			}
			f.dir = e.dirFor(filepath.Dir(en.Dst), "")
			e.pendingUp(f.dir)
			if e.sw != nil {
				e.cacheSourceXattrs(f) // now, while the walk is in the catalog
			}
			e.filesTotal.Add(1)
			e.bytesTotal.Add(size)
			f.seq = e.seq.Add(1)
			f.key = f.seq
			if e.opt.Order == plan.OrderHash {
				h := fnv.New64a()
				io.WriteString(h, en.Show)
				f.key = h.Sum64()
			}
			e.q.push(f)
		case m&fs.ModeSymlink != 0:
			e.copyLink(en)
			return true
		default:
			e.logErr("skip", en.Src, fmt.Errorf("not copied: %s", kindOf(m)))
		}
		return true
	})
}

// prepareDir makes the destination directory for en, or checks the one that's
// there. Below the destination root it must be a real directory: a symlink
// there (say, from an earlier copy of a link) would lead writes outside the
// destination, so that subtree is skipped. It is made writable for the run;
// fixDirs gives it the source's mode at the end, so a read-only source
// directory doesn't block a rerun from retrying files that failed.
func (e *Engine) prepareDir(en plan.Entry) bool {
	if en.Rel != "" {
		if fi, err := os.Lstat(en.Dst); err == nil && !fi.IsDir() {
			e.logErr("mkdir", en.Dst, fmt.Errorf("exists and is not a directory (%s); not copying into it", fi.Mode().Type()))
			return false
		}
	}
	if err := os.MkdirAll(en.Dst, 0o755); err != nil {
		e.logErr("mkdir", en.Dst, err)
		return false
	}
	if fi, err := os.Stat(en.Dst); err == nil && fi.Mode().Perm()&0o700 != 0o700 {
		if err := os.Chmod(en.Dst, fi.Mode().Perm()|0o700); err != nil {
			e.logErr("chmod", en.Dst, err)
		}
	}
	if err := syncXattrs(en.Src, en.Dst); err != nil {
		e.logErr("xattr", en.Dst, fmt.Errorf("extended attributes not all copied: %v", err))
	}
	return true
}

// key is how a destination path is compared with others: folded on a disk
// that ignores letter case.
func (e *Engine) key(p string) string {
	if e.fold {
		return strings.ToLower(p)
	}
	return p
}

func near(a, b time.Time, window time.Duration) bool {
	d := a.Sub(b)
	if d < 0 {
		d = -d
	}
	return d <= window
}

func kindOf(m fs.FileMode) string {
	switch {
	case m&fs.ModeNamedPipe != 0:
		return "named pipe"
	case m&fs.ModeSocket != 0:
		return "socket"
	case m&fs.ModeDevice != 0:
		return "device"
	}
	return "special file"
}

// tmpBase is .qclone-<hash of the name> beside the destination; the part,
// its map and a rescue marker are this plus .part, .map and .bad.
func (e *Engine) tmpBase(dst string) string {
	h := fnv.New64a()
	io.WriteString(h, filepath.Base(dst))
	return filepath.Join(filepath.Dir(dst), fmt.Sprintf(".qclone-%012x", h.Sum64()&0xffffffffffff))
}

// claimTmp picks the hidden file a copy is written to before it's renamed
// into place. The plain name (base + ".part") is the same from run to run, so
// a rerun can resume from it or replace it. Within one run each claim is
// unique: if another file in flight already holds that name (two names that
// differ only by case, on a disk that ignores case), a numbered one is used,
// and base comes back empty: that copy can't be resumed.
func (e *Engine) claimTmp(dst string) (name, base string) {
	b := e.tmpBase(dst)
	e.mu.Lock()
	defer e.mu.Unlock()
	name = partPath(b)
	if !e.tmps[strings.ToLower(name)] {
		e.tmps[strings.ToLower(name)] = true
		return name, b
	}
	for n := 2; ; n++ {
		name = fmt.Sprintf("%s-%d.part", b, n)
		if !e.tmps[strings.ToLower(name)] {
			e.tmps[strings.ToLower(name)] = true
			return name, ""
		}
	}
}

func (e *Engine) releaseTmp(name string) {
	e.mu.Lock()
	delete(e.tmps, strings.ToLower(name))
	e.mu.Unlock()
}

func (e *Engine) copyLink(en plan.Entry) {
	target, err := os.Readlink(en.Src)
	if err != nil {
		e.logErr("link", en.Src, err)
		return
	}
	if have, err := os.Readlink(en.Dst); err == nil && have == target {
		e.filesSkipped.Add(1)
		return
	}
	tmp, _ := e.claimTmp(en.Dst)
	defer e.releaseTmp(tmp)
	os.Remove(tmp) // a leftover of qclone's own, from an earlier run
	if err := os.Symlink(target, tmp); err != nil {
		e.logErr("link", en.Dst, err)
		return
	}
	if err := os.Rename(tmp, en.Dst); err != nil {
		os.Remove(tmp)
		e.logErr("link", en.Dst, err)
		return
	}
	e.links.Add(1)
}

// region is a stretch of a file, at most RegionSize long, that the dispatcher
// hands out chunk by chunk and judges on its own: unknown until a read of it
// has finished, then fresh while its reads come back fast, or slow
// (quarantined) once one doesn't. Data written together sits together and ages
// together, so one read is a good guess for the rest of a region, while a big
// file can hold old and fresh stretches side by side.
type region struct {
	f        *file
	todo     ranges       // what's left to hand out
	zero     bool         // nothing to read, but one empty job must still go, so the file is opened and finished
	rank     int          // its place in the file's breadth-first descent: 0 is its start, then its middle, its quarters, ...
	left     atomic.Int64 // bytes not yet handed out (todo's total, for readers other than the dispatcher)
	inflight atomic.Int64
	stuck    atomic.Int64 // reads of it in flight now that count as stuck
	lastSlow atomic.Bool  // its last finished read took longer than StuckAfter
	proven   atomic.Bool  // a read of it has finished
	judged   atomic.Int64 // when its last read finished (nanos from start + 1): the verdict's age
}

func (r *region) next(chunk int64) job {
	if r.zero {
		r.zero = false
		return job{f: r.f, r: r}
	}
	g := &r.todo[0]
	n := chunk
	if n > g.Len {
		n = g.Len
	}
	j := job{f: r.f, r: r, off: g.Off, n: int(n)}
	g.Off += n
	g.Len -= n
	if g.Len == 0 {
		r.todo = r.todo[1:]
	}
	return j
}

func (r *region) exhausted() bool { return !r.zero && len(r.todo) == 0 }

// slow: a read of it is stuck now, or its last one took too long.
func (r *region) slow() bool { return r.stuck.Load() > 0 || r.lastSlow.Load() }

func slowRegion(r *region) bool  { return !r.exhausted() && r.slow() }
func freshRegion(r *region) bool { return !r.exhausted() && r.proven.Load() && !r.slow() }

// untried: no read of it has come back, and none is out now.
func untried(r *region) bool {
	return !r.exhausted() && !r.proven.Load() && r.inflight.Load() == 0 && r.stuck.Load() == 0
}

// startFile opens f for the dispatcher and cuts what's left of it into regions.
func (e *Engine) startFile(f *file) []*region {
	f.started = time.Now()
	f.meter = rate.New(f.started)
	f.refs.Store(1) // the dispatcher's own reference, until its last region is handed out
	e.prepare(f)
	if err := e.startHash(f); err != nil {
		f.fail("hash", err)
	}
	todo := ranges{{0, f.size}}
	if f.resuming {
		f.rangeMu.Lock()
		todo = f.doneSet.gaps(f.size)
		f.rangeMu.Unlock()
	}
	var rs []*region
	if todo.total() == 0 {
		rs = []*region{{f: f, zero: true}}
	} else {
		size := e.opt.RegionSize
		byIndex := map[int64]*region{}
		for _, g := range todo {
			for off, end := g.Off, g.Off+g.Len; off < end; {
				i := off / size
				stop := min((i+1)*size, end)
				r := byIndex[i]
				if r == nil {
					r = &region{f: f}
					byIndex[i] = r
					rs = append(rs, r) // in offset order: todo is sorted
				}
				r.todo = append(r.todo, span{off, stop - off})
				off = stop
			}
		}
		for k, pos := range breadthFirst(len(rs)) {
			rs[pos].rank = k
		}
		for _, r := range rs {
			r.left.Store(r.todo.total())
		}
	}
	f.regionsLeft = len(rs)
	e.filesOpen++
	e.mu.Lock()
	f.regions = rs
	e.active[f] = struct{}{}
	e.mu.Unlock()
	if w := e.ordered; w != nil {
		w.enqueue(f)
	}
	return rs
}

// quarantined: f is paused. Nothing fresh is left in it, some of it is slow
// (stuck reads out, or slow regions waiting), and it doesn't hold a place in
// the slow lane, so qclone sends it no reads.
func quarantined(f *file) bool {
	if f.inLane.Load() {
		return false
	}
	slow := false
	for _, r := range f.regions {
		left := r.left.Load() > 0
		switch {
		case r.slow() && (left || r.stuck.Load() > 0):
			slow = true
		case left:
			return false // fresh or untried work left
		}
	}
	return slow
}

// breadthFirst lists 0..n-1 in a breadth-first descent: the start, then the
// middle, then the quarters, and so on, so the first few tries sample a whole
// file before any part of it is looked at closely.
func breadthFirst(n int) []int {
	if n == 0 {
		return nil
	}
	order := []int{0}
	seen := make([]bool, n)
	seen[0] = true
	queue := [][2]int{{0, n}}
	for len(queue) > 0 {
		lo, hi := queue[0][0], queue[0][1]
		queue = queue[1:]
		if hi-lo < 2 {
			continue
		}
		mid := (lo + hi) / 2
		if !seen[mid] {
			seen[mid] = true
			order = append(order, mid)
		}
		queue = append(queue, [2]int{lo, mid}, [2]int{mid, hi})
	}
	return order
}

// dispatch hands each worker that asks the chunk pick chooses at that moment.
func (e *Engine) dispatch(ctx context.Context) {
	var open []*region
	var waiting []chan job
	walkDone := false
	defer func() {
		released := map[*file]bool{}
		for _, r := range open {
			if !released[r.f] {
				released[r.f] = true
				r.f.canceled.Store(true)
				e.release(r.f)
			}
		}
		e.dispatchDone.Store(true)
		close(e.quit)
		for _, c := range waiting {
			close(c)
		}
	}()
	if e.queueHow.Load() == "default" {
		e.measureQueue(ctx, &open, &walkDone)
	}
	t := time.NewTimer(dispatchTick)
	defer t.Stop()
	var noted time.Time
	for {
		if ctx.Err() != nil {
			return
		}
		for len(waiting) > 0 {
			j, ok := e.pick(&open, &walkDone)
			if !ok {
				break
			}
			waiting[0] <- j
			waiting = waiting[1:]
		}
		if now := time.Now(); now.Sub(noted) >= dispatchTick/2 {
			noted = now
			e.note(open)
		}
		if walkDone && len(open) == 0 {
			return
		}
		t.Reset(dispatchTick)
		select {
		case <-ctx.Done():
		case r := <-e.want:
			waiting = append(waiting, r)
		case <-e.q.kick:
		case <-e.nudge:
		case <-t.C:
		}
	}
}

// pick chooses the next chunk for a worker that's ready, within Q reads in
// flight, in this order:
//
//  1. The slow lane: while fewer than R slow reads are out, the next slow
//     chunk of a file in the lane (laneRegion). These R slots are kept for
//     slow work whenever there is any.
//  2. Flying reads: while fewer than W are out, a fresh region's next chunk.
//     While fresh work waits, nothing else goes out ahead of it.
//  3. With no fresh work: a try, the first read of a region nobody has read
//     yet, breadth first (nextTry).
//  4. With nothing to try: a probe, a slow region read again to see whether
//     it's still slow, stalest verdict first (nextProbe); at most the
//     reserve's 8 at once. Once slow work fills the queue, probes come
//     before it.
//
// Flying reads, tries and probes share the Q - R slots the slow lane doesn't
// keep (all Q when there's no slow work), and those slots stay theirs while
// anything is left to explore, even when there's nothing to try this moment. A
// try that turns out slow keeps its slot until its read is done; its file then
// waits in quarantine. Once the whole source has been explored and nothing is
// fresh, slow work fills the queue, but probes come first on the reserve's 8
// slots, so probing never stops: a verdict is one read at one moment, and a
// region judged slow may read fast now. With no slow lane (R = 0), slow work
// fills the queue that way whenever there's nothing else to do.
func (e *Engine) pick(open *[]*region, walkDone *bool) (job, bool) {
	inFly, inSlow, inTry, inProbe := e.inLane[laneFly].Load(), e.inLane[laneSlow].Load(), e.inLane[laneTry].Load(), e.inLane[laneProbe].Load()
	q := e.queue.Load()
	if inFly+inSlow+inTry+inProbe >= q {
		return job{}, false
	}
	if e.opt.NoLanes {
		return e.pickInOrder(open, walkDone)
	}
	if w := e.ordered; w != nil {
		// Destination order wins: the writer's next bytes go ahead of every
		// lane, and the rest is read ahead only while the buffer has room.
		c := e.chunk.Load()
		room := w.room((inFly+inSlow+inTry+inProbe)*c, c)
		if h := w.headRegion(c, room); h != nil {
			return e.take(open, h, laneOf(h)), true
		}
		if !room {
			return job{}, false
		}
	}
	r, keep := e.slowLane.Load(), reserve(q)
	fresh := e.choose(*open, freshRegion)
	fill := false
	if fresh == nil && inFly == 0 && inTry == 0 {
		untriedLeft := e.choose(*open, untried) != nil
		explorable := untriedLeft || !*walkDone                          // more to look at, now or later
		now := untriedLeft || (!*walkDone && e.filesOpen < maxOpenFiles) // more to look at now
		fill = !explorable || r == 0 && !now
	}
	e.filling.Store(fill)
	slots := r // the slow lane's
	if fill {
		// The reserve's slots go to probes first. What they can't use
		// (nothing left to probe that hasn't a read out) slow work may
		// have, so no slot sits idle at the end of a run; a probe that
		// turns up waits only for the next read to finish.
		if inProbe < keep {
			if p := e.nextProbe(*open); p != nil {
				return e.take(open, p, laneProbe), true
			}
		}
		slots = q - inProbe
	}
	if inSlow < slots {
		if s := e.laneRegion(*open, slots); s != nil {
			return e.take(open, s, laneSlow), true
		}
	}
	room := q
	if fill || e.choose(*open, slowRegion) != nil {
		room = q - slots
	}
	if inFly+inTry+inProbe >= room {
		return job{}, false
	}
	if fresh != nil {
		if inFly < e.flying.Load() {
			return e.take(open, fresh, laneFly), true
		}
		return job{}, false
	}
	if t := e.nextTry(open, walkDone); t != nil {
		return e.take(open, t, laneTry), true
	}
	if inProbe < keep {
		if p := e.nextProbe(*open); p != nil {
			return e.take(open, p, laneProbe), true
		}
	}
	return job{}, false
}

// reserve is how many of q slots the slow lane never gets, and probes come
// first on once slow work fills the queue: probeReserve, or half a queue of
// 16 or less, so a short queue still has a slow lane.
func reserve(q int64) int64 { return min(probeReserve, q/2) }

// nextProbe picks a slow region to read again: the one whose verdict is
// oldest, with no read of it out now, in a file with no other probe out. A
// probe is judged like any read, so a region found slow while the drive was
// busy, or that reads fast now, turns fresh. It copies what it reads, like
// every read, so probing costs no bytes.
func (e *Engine) nextProbe(open []*region) *region {
	var best *region
	for _, r := range open {
		if r.inflight.Load() == 0 && r.f.probing.Load() == 0 && slowRegion(r) && (best == nil || r.judged.Load() < best.judged.Load()) {
			best = r
		}
	}
	return best
}

// laneRegion picks the slow lane's next read. The lane holds up to R slow
// files, chosen by fewest bytes left to copy, and each keeps its place until it
// has no slow work left, so files get finished rather than all read a little.
// Every other slow file is paused. Each file in the lane gets one read at a
// time; only when fewer than R files have slow work does one get more, so the
// lane stays full to the end.
func (e *Engine) laneRegion(open []*region, r int64) *region {
	keep := e.lane[:0]
	for _, f := range e.lane {
		if slowWork(f) {
			keep = append(keep, f)
		} else {
			f.inLane.Store(false)
		}
	}
	e.lane = keep
	if int64(len(e.lane)) > r { // the lane shrank (R measured lower, or filling ended): keep the files nearest done
		sort.SliceStable(e.lane, func(i, j int) bool { return bytesLeft(e.lane[i]) < bytesLeft(e.lane[j]) })
		for _, f := range e.lane[r:] {
			f.inLane.Store(false)
		}
		e.lane = e.lane[:r]
	}
	for int64(len(e.lane)) < r {
		var best *file
		for _, g := range open {
			if f := g.f; !f.inLane.Load() && slowRegion(g) && (best == nil || bytesLeft(f) < bytesLeft(best)) {
				best = f
			}
		}
		if best == nil {
			break
		}
		best.inLane.Store(true)
		e.lane = append(e.lane, best)
	}
	for _, f := range e.lane {
		if f.slowOut.Load() == 0 {
			if g := slowChunk(f); g != nil {
				return g
			}
		}
	}
	if int64(len(e.lane)) < r {
		for _, f := range e.lane {
			if g := slowChunk(f); g != nil {
				return g
			}
		}
	}
	return nil
}

// slowChunk returns a region of f with slow work to hand out, or nil.
func slowChunk(f *file) *region {
	for _, g := range f.regions {
		if slowRegion(g) {
			return g
		}
	}
	return nil
}

func slowWork(f *file) bool { return slowChunk(f) != nil }

// bytesLeft is how much of f is still to be copied.
func bytesLeft(f *file) int64 { return f.size - f.done.Load() }

// nextTry picks a region nobody has read yet, breadth first across files and
// within them: every open file's first region, then a new file's, then the
// next level down in the open files (their middles, then their quarters, ...).
// A region gets one try at a time. New files open while fewer than
// maxOpenFiles are open.
func (e *Engine) nextTry(open *[]*region, walkDone *bool) *region {
	var best *region
	for _, r := range *open {
		if untried(r) && (best == nil || r.rank < best.rank) {
			best = r
			if r.rank == 0 {
				break
			}
		}
	}
	if (best == nil || best.rank > 0) && !*walkDone && e.filesOpen < maxOpenFiles {
		f, done := e.q.tryPop(time.Now())
		if f != nil {
			rs := e.startFile(f)
			*open = append(*open, rs...)
			return rs[0]
		}
		*walkDone = done
	}
	return best
}

// pickInOrder reads the way rclone does, to compare: up to W files at once,
// each read one chunk at a time from start to end, in the walk's order.
func (e *Engine) pickInOrder(open *[]*region, walkDone *bool) (job, bool) {
	busy := map[*file]bool{}
	for _, r := range *open {
		if busy[r.f] {
			continue
		}
		busy[r.f] = true
		if r.inflight.Load() == 0 && !r.exhausted() {
			return e.take(open, r, laneFly), true
		}
	}
	if !*walkDone && e.filesOpen < int(e.flying.Load()) {
		f, done := e.q.tryPop(time.Now())
		if f != nil {
			rs := e.startFile(f)
			*open = append(*open, rs...)
			return e.take(open, rs[0], laneFly), true
		}
		*walkDone = done
	}
	return job{}, false
}

// note records, for the tuners and the display, whether each lane could be
// kept full and how many slow regions wait.
func (e *Engine) note(open []*region) {
	now := int64(time.Since(e.start)) + 1
	from := e.sweepFrom.Load()
	fresh, slow, again := false, 0, 0
	for _, r := range open {
		switch {
		case freshRegion(r):
			fresh = true
		case slowRegion(r):
			slow++
			if from != 0 && r.judged.Load() >= from {
				again++
			}
		}
	}
	e.quarantine.Store(int64(slow))
	// A pass of the probes ends when every slow region has been judged again
	// since it began, by a probe or by the slow lane.
	if from != 0 && slow > 0 && again == slow {
		e.sweeps.Add(1)
		e.sweepFrom.Store(now)
		again = 0
	}
	e.sweepDone.Store(int64(again))
	e.sweepOf.Store(int64(slow))
	set := func(a *atomic.Int64, short bool) {
		if !short {
			a.Store(0)
		} else if a.Load() == 0 {
			a.Store(now)
		}
	}
	set(&e.flyShort, !fresh && e.inLane[laneFly].Load() < e.flying.Load())
	set(&e.slowShort, slow == 0 || e.filling.Load())
}

// choose returns the next open region, in turn, that ok accepts.
func (e *Engine) choose(open []*region, ok func(*region) bool) *region {
	for i := range open {
		k := (e.rr + i) % len(open)
		if ok(open[k]) {
			e.rr = k + 1
			return open[k]
		}
	}
	return nil
}

// take cuts r's next chunk and hands it out in lane.
func (e *Engine) take(open *[]*region, r *region, lane int) job {
	j := r.next(e.chunk.Load())
	j.lane = lane
	r.left.Store(r.todo.total())
	r.f.refs.Add(1)
	r.f.reads.Add(1)
	if lane == laneFly {
		r.f.flying.Add(1)
	}
	r.inflight.Add(1)
	e.inLane[lane].Add(1)
	switch lane {
	case laneSlow:
		e.stick(r)
		r.f.slowOut.Add(1)
	case laneProbe:
		r.f.probing.Add(1)
		e.sweepFrom.CompareAndSwap(0, int64(time.Since(e.start))+1) // the first probe starts the first pass
	}
	if r.exhausted() || r.f.failed.Load() || r.f.canceled.Load() {
		for k := range *open {
			if (*open)[k] == r {
				*open = append((*open)[:k], (*open)[k+1:]...)
				break
			}
		}
		if r.f.regionsLeft--; r.f.regionsLeft == 0 {
			e.filesOpen--
			e.release(r.f)
		}
	}
	return j
}

// setQueue sets Q, and with it the slow lane's ceiling, Q less the reserve,
// so some slots are always left to explore and probe. A queue of 1 has no slow
// lane.
func (e *Engine) setQueue(q int, how string) {
	q = max(1, min(q, maxQueue))
	e.queue.Store(int64(q))
	e.queueHow.Store(how)
	e.gate.setLimit(q)
	e.tuner.SetMax(min(e.opt.Tuner.MaxReaders, q))
	e.flying.Store(int64(e.tuner.Readers()))
	rmax := q - int(reserve(int64(q)))
	switch {
	case e.opt.NoLanes || q < 2:
		e.slowOn.Store(false)
		e.slowLane.Store(0)
	case e.slowTuner == nil:
		e.slowOn.Store(false)
		e.slowLane.Store(int64(min(e.opt.SlowLane, rmax)))
	default:
		e.slowTuner.SetMax(rmax)
		e.slowOn.Store(true)
		e.slowLane.Store(int64(e.slowTuner.Readers()))
	}
	e.poke()
}

// slowTunerConfig: R is judged on every read, slow ones among them, which
// finish in lumps seconds apart, so each measurement needs longer and more of
// them. A measurement counts only reads begun after the change, so it waits
// out the reads already in flight (Settle): with a full queue of slow reads
// that's most of a second, and any of it left in the window would read as a
// loss for every change tried.
func slowTunerConfig(max int) tuner.Config {
	return tuner.Config{
		MinReaders: 1, MaxReaders: max, Step: 4,
		Window:    3 * time.Second,
		MaxWindow: 30 * time.Second,
		MinOps:    20,
		Settle:    2 * time.Second,
		Gain:      0.05,
		Recheck:   60 * time.Second,
	}
}

// stick counts one more read of r as stuck.
func (e *Engine) stick(r *region) {
	r.f.everSlow.Store(true)
	r.stuck.Add(1)
	n := e.stuck.Add(1)
	for {
		p := e.peakStuck.Load()
		if n <= p || e.peakStuck.CompareAndSwap(p, n) {
			break
		}
	}
	e.poke()
}

// unstick counts one read of r as no longer stuck: it ended.
func (e *Engine) unstick(r *region) {
	r.stuck.Add(-1)
	e.stuck.Add(-1)
	e.poke()
}

// poke tells the dispatcher to look again.
func (e *Engine) poke() {
	select {
	case e.nudge <- struct{}{}:
	default:
	}
}

// beginRead notes that worker id started reading a chunk of r at now;
// counted means the dispatcher already counts it as stuck.
func (e *Engine) beginRead(id int, r *region, lane int, now time.Duration) {
	counted := lane == laneSlow
	s := &e.workers[id]
	s.mu.Lock()
	s.r, s.start, s.stuck, s.was, s.lane = r, now, counted, counted, lane
	s.mu.Unlock()
	e.reading.Add(1)
}

// endRead notes that worker id's read is over, and reports whether it ever
// counted as stuck. Calling it again before the next beginRead changes nothing.
func (e *Engine) endRead(id int, now time.Duration) (wasStuck bool) {
	s := &e.workers[id]
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.start < 0 {
		return s.was
	}
	slow := now-s.start > e.stuckAfter
	if now-s.start > e.stallLine {
		e.srcTrouble(fmt.Sprintf("a read took %s", (now - s.start).Round(time.Millisecond)))
	}
	s.r.lastSlow.Store(slow)
	s.r.judged.Store(int64(now) + 1)
	if slow {
		s.r.f.everSlow.Store(true)
	}
	s.r.proven.Store(true)
	if s.lane == laneProbe {
		e.probed.Add(1)
		if !slow {
			e.probeFresh.Add(1)
		}
	}
	if s.stuck {
		e.unstick(s.r)
	}
	s.start, s.stuck = -1, false
	e.reading.Add(-1)
	return s.was
}

// markStuck counts every read that has now been in flight longer than
// StuckAfter as stuck.
func (e *Engine) markStuck(now time.Duration) {
	for i := range e.workers {
		s := &e.workers[i]
		s.mu.Lock()
		if s.start >= 0 && !s.stuck && now-s.start > e.stuckAfter {
			s.stuck, s.was = true, true
			e.stick(s.r)
		}
		s.mu.Unlock()
	}
}

// finished tells the dispatcher a chunk is done.
func (e *Engine) finished(j job) {
	j.f.reads.Add(-1)
	switch j.lane {
	case laneFly:
		j.f.flying.Add(-1)
	case laneSlow:
		j.f.slowOut.Add(-1)
	case laneProbe:
		j.f.probing.Add(-1)
	}
	j.r.inflight.Add(-1)
	e.inLane[j.lane].Add(-1)
	e.poke()
}

func (e *Engine) worker(ctx context.Context, id int) {
	var buf []byte
	reply := make(chan job, 1)
	for {
		e.gate.acquire()
		select {
		case e.want <- reply:
		case <-e.quit:
			e.gate.release()
			return
		}
		j, ok := <-reply
		if !ok {
			e.gate.release()
			return
		}
		// Monotonic, from the run's start: the wall clock can jump, and
		// stands still neither while the Mac sleeps.
		t0 := time.Now()
		e.beginRead(id, j.r, j.lane, t0.Sub(e.start))
		if ctx.Err() != nil {
			e.endRead(id, t0.Sub(e.start))
			e.gate.release()
			j.f.canceled.Store(true)
			e.finished(j)
			e.release(j.f)
			continue
		}
		n, clean := e.copyChunk(ctx, j, &buf, id)
		t1 := time.Now()
		stuck := e.endRead(id, t1.Sub(e.start))
		// W's tuner sees only the flying reads that stayed fast. R's sees
		// every read: the slow lane's slots come out of the other lanes', so
		// judged on its own reads it would always find more slots pay (it
		// takes the drive's time from the tries); only the drive's total
		// says whether they do. A chunk that hit unreadable sectors tells
		// neither anything.
		op := tuner.Op{Start: t0.Sub(e.start), End: t1.Sub(e.start), Bytes: int64(n)}
		if clean {
			if j.lane == laneFly && !stuck {
				e.tuner.Record(op)
			}
			if e.slowTuner != nil {
				e.slowTuner.Record(op)
			}
		}
		e.gate.release()
		e.finished(j)
		e.release(j.f)
	}
}

func (e *Engine) open(f *file) error {
	f.once.Do(func() {
		sf, err := os.Open(f.src)
		if err != nil {
			f.openErr = err
			return
		}
		if !e.opt.Cached {
			noCache(sf)
		}
		var df *os.File
		if e.ordered == nil { // the ordered writer opens parts itself, in S order
			if df, err = e.openPartFile(f); err != nil {
				sf.Close()
				f.openErr = err
				return
			}
			e.tagAdd(f.tmp)
			if !e.opt.Cached {
				noCache(df)
			}
		}
		f.ioMu.Lock()
		f.sf, f.df = sf, df
		f.ioMu.Unlock()
	})
	return f.openErr
}

// openPartFile opens f's part, read and write (it may be read back to finish
// its hashes): the one an earlier run left, when resuming, or a new one.
func (e *Engine) openPartFile(f *file) (*os.File, error) {
	if f.resuming {
		return os.OpenFile(f.tmp, os.O_RDWR, 0)
	}
	df, err := os.OpenFile(f.tmp, os.O_RDWR|os.O_CREATE|os.O_EXCL, 0o600)
	if errors.Is(err, fs.ErrExist) {
		// Not in use this run (the claim says so): qclone's own leftover.
		os.Remove(f.tmp)
		df, err = os.OpenFile(f.tmp, os.O_RDWR|os.O_CREATE|os.O_EXCL, 0o600)
	}
	return df, err
}

// store puts a chunk that was read where it goes: at its offset in the part
// (a solid-state destination), or in the ordered writer's buffer.
func (e *Engine) store(f *file, off int64, b []byte) error {
	if w := e.ordered; w != nil && !e.direct.Load() {
		if err := w.put(f, off, b); err != nil {
			f.fail("buffer", err)
			return err
		}
		return nil
	}
	if _, err := f.df.WriteAt(b, off); err != nil {
		e.writeFailed(f, err)
		return err
	}
	e.feed(f, off, b)
	e.addDone(f, off, int64(len(b)))
	e.counted(f, len(b))
	return nil
}

// laneOf is the lane a read of r counts in when it goes out ahead of the
// lanes (the ordered writer's next region).
func laneOf(r *region) int {
	switch {
	case freshRegion(r):
		return laneFly
	case slowRegion(r):
		return laneSlow
	}
	return laneTry
}

// copyChunk copies one chunk for worker id. clean is false when it ran into
// unreadable sectors (and was salvaged piece by piece). The read counts as
// over (endRead) before the write, so a slow destination doesn't make reads
// look stuck.
func (e *Engine) copyChunk(ctx context.Context, j job, buf *[]byte, id int) (n int, clean bool) {
	f := j.f
	if f.failed.Load() || f.canceled.Load() {
		return 0, true
	}
	if err := e.open(f); err != nil {
		f.fail("open", err)
		return 0, true
	}
	if j.n == 0 {
		return 0, true
	}
	b := alignedBuf(buf, j.n)
	var err error
	shrank := false
	for attempt := 1; ; attempt++ {
		n, err = e.readAt(f, b, j.off)
		if n == j.n {
			err = nil
			break
		}
		if err == nil || errors.Is(err, io.EOF) {
			shrank = true
			err = fmt.Errorf("file shrank to %d bytes while being copied (was %d)", j.off+int64(n), f.size)
			break
		}
		if ctx.Err() != nil {
			f.canceled.Store(true)
			return 0, true
		}
		if attempt >= e.opt.Retries {
			break
		}
		e.retries.Add(1)
		select {
		case <-time.After(time.Duration(attempt) * 250 * time.Millisecond):
		case <-ctx.Done():
			f.canceled.Store(true)
			return 0, true
		}
	}
	e.readBytes.Add(int64(n))
	if shrank {
		f.fail(fmt.Sprintf("read at byte %d", j.off), err)
		return 0, true
	}
	if err != nil {
		e.srcTrouble("a read failed")
		return e.salvage(f, func() bool { return ctx.Err() != nil }, b, j.off), false
	}
	e.endRead(id, time.Since(e.start))
	if e.store(f, j.off, b) != nil {
		return 0, true
	}
	return n, true
}

// counted adds n freshly copied bytes to the meters and totals.
func (e *Engine) counted(f *file, n int) {
	if n <= 0 {
		return
	}
	now := time.Now()
	f.meter.Add(int64(n), now)
	e.global.Add(int64(n), now)
	f.done.Add(int64(n))
	e.bytesDone.Add(int64(n))
}

func (e *Engine) readAt(f *file, b []byte, off int64) (n int, err error) {
	defer func() {
		e.readCalls.Add(1)
		e.readCallB.Add(int64(n))
	}()
	if e.readFault != nil {
		if err := e.readFault(f.show, off, len(b)); err != nil {
			return 0, err
		}
	}
	if e.opt.Sim != nil {
		return e.opt.Sim.ReadAt(f.show, f.size, f.sf, b, off)
	}
	return f.sf.ReadAt(b, off)
}

// alignedBuf returns n bytes of *buf, growing it as needed, starting on a
// 16 KiB boundary so uncached I/O can go straight to the disk.
func alignedBuf(buf *[]byte, n int) []byte {
	const align = 16 << 10
	if cap(*buf) < n {
		size := 1 << 16
		for size < n {
			size <<= 1
		}
		raw := make([]byte, size+align)
		off := 0
		if r := int(uintptr(unsafePointer(raw)) % align); r != 0 {
			off = align - r
		}
		*buf = raw[off : off+size]
	}
	return (*buf)[:n]
}

func (e *Engine) release(f *file) {
	if f.refs.Add(-1) == 0 {
		e.finish(f)
	}
}

func (e *Engine) finish(f *file) {
	if w := e.ordered; w != nil && !e.direct.Load() {
		w.readerDone(f) // the writer finishes it, in S order
		return
	}
	if e.sw != nil {
		if !f.failed.Load() && (!f.canceled.Load() || f.resuming) {
			e.ensureOpen(f, true) // the sweep may have closed it, or never needed to open it
		}
		// Installed beside the sweep, a few at a time, so a signature or a
		// read-back never holds up one of its three readers.
		e.forget(f) // nothing closes it now
		e.sw.settleSlots <- struct{}{}
		e.sw.settling.Add(1)
		go func() {
			defer func() {
				<-e.sw.settleSlots
				e.sw.settling.Done()
			}()
			e.settle(f)
		}()
		return
	}
	e.settle(f)
}

// settle finishes a file: installs it, keeps its part for a rerun, or
// discards it, and keeps the books.
func (e *Engine) settle(f *file) {
	defer func() {
		e.mu.Lock()
		delete(e.active, f)
		e.mu.Unlock()
	}()
	f.ioMu.Lock()
	defer f.ioMu.Unlock()
	f.closed = true
	if f.sf != nil {
		f.sf.Close()
		f.sf = nil
	}
	e.forget(f)
	f.rangeMu.Lock()
	bad := f.badSet.clone()
	skipped := len(f.skipSet) > 0
	f.rangeMu.Unlock()
	failed, canceled := f.failed.Load(), f.canceled.Load()
	// A file re-reading the holes of an earlier rescue is installed whatever
	// it found: it can only have fewer holes than the one it replaces.
	rescue := len(bad) > 0 && (e.opt.Rescue || f.patch != nil)
	kept := false
	var rec *revfs.Record
	deferred := !failed && !canceled && skipped
	switch {
	case !failed && canceled && f.df == nil && f.resuming:
		// Stopped before the writer reached it: an earlier run's part and
		// map stay as they were.
	case failed || f.df == nil:
		e.discard(f)
	case deferred:
		kept = e.keepPart(f) // the later phases come back for the skipped ranges
	case canceled || (len(bad) > 0 && !rescue):
		kept = e.keepPart(f)
	default:
		var err error
		if rec, err = e.install(f, bad); err != nil {
			f.fail("finish", err)
			failed = true
		}
	}
	if f.hash != nil {
		f.hash.mu.Lock()
		e.dropHeld(f.hash)
		f.hash.mu.Unlock()
	}
	if f.tmp != "" {
		e.releaseTmp(f.tmp)
	}
	switch {
	case deferred && kept:
		e.deferFile(f)
	case deferred:
		f.fail("keep", fmt.Errorf("its part couldn't be kept for the skipped ranges"))
		failed = true
		fallthrough
	case failed:
		f.errMu.Lock()
		e.logErr(f.failOp, f.src, f.failErr)
		f.errMu.Unlock()
		e.filesFailed.Add(1)
		e.bytesDone.Add(-f.done.Load())
		e.bytesFailed.Add(f.size)
	case canceled:
		e.bytesDone.Add(-f.done.Load())
	case len(bad) > 0 && !rescue:
		next := "rerun to retry them"
		if kept {
			next = "the bytes that read fine are kept for the next run, which retries only these ranges"
		}
		e.logErr("read", f.src, fmt.Errorf("unreadable: %s (%s, %d bytes); not copied: %s, or add --rescue to finish the file with zeros there", bad.describe(32), count(len(bad), "range"), bad.total(), next))
		e.filesFailed.Add(1)
		e.bytesDone.Add(-f.done.Load())
		e.bytesFailed.Add(f.size)
	case len(bad) > 0:
		e.logErr("read", f.src, fmt.Errorf("unreadable: %s (%s, %d bytes); installed with zeros there (--rescue); a later run tries these ranges again", bad.describe(32), count(len(bad), "range"), bad.total()))
		e.filesDone.Add(1)
		e.filesRescued.Add(1)
		e.bytesDone.Add(bad.total()) // the file is finished, holes and all
		e.bytesZeroed.Add(bad.total())
		e.afterInstall(f, nil, false) // still yellow: zeros stand in for what couldn't be read
	default:
		e.filesDone.Add(1)
		e.afterInstall(f, rec, true)
	}
}

// discard removes a part that can't be used, and its map.
func (e *Engine) discard(f *file) {
	if f.df != nil {
		f.df.Close()
	}
	if f.tmp != "" {
		os.Remove(f.tmp) // qclone's own partial file
	}
	if f.base != "" {
		os.Remove(mapPath(f.base))
	}
}

// keepPart saves a stopped file's progress for the next run, when there is
// any worth keeping and the part can be found again; otherwise it discards it.
func (e *Engine) keepPart(f *file) bool {
	f.rangeMu.Lock()
	have := f.doneSet.total() + f.skipSet.total() // skipped ranges are worth a map too: the next run starts there
	f.rangeMu.Unlock()
	if f.base == "" || have == 0 || f.df == nil {
		e.discard(f)
		return false
	}
	if err := e.saveProgress(f); err != nil {
		e.discard(f)
		return false
	}
	f.df.Close()
	return true
}

// install gives the finished temporary file its mode and times and renames
// it into place. With unreadable ranges (--rescue), it zero-fills them and
// leaves a .bad marker naming them, written before the rename so the file is
// never in place without it.
func (e *Engine) install(f *file, bad ranges) (*revfs.Record, error) {
	marker := markerPath(e.tmpBase(f.dst))
	err := zeroFill(f.df, bad)
	if err == nil {
		if fi, serr := f.df.Stat(); serr == nil && fi.Size() != f.size {
			err = f.df.Truncate(f.size)
		}
	}
	if err == nil {
		// Data reaches the disk before the name does, so a crash can't leave a
		// complete-looking file (right size and time, so skipped next run)
		// with missing data. Plain fsync, not F_FULLFSYNC: the cost stays small.
		err = syscall.Fsync(int(f.df.Fd()))
	}
	var rec *revfs.Record
	if err == nil {
		// Attributes while the part is still writable: a read-only source
		// file makes a read-only copy.
		rec, err = e.finishRecord(f, f.df, bad)
	}
	if err == nil {
		err = f.df.Chmod(f.mode.Perm() | f.mode&(fs.ModeSetuid|fs.ModeSetgid|fs.ModeSticky))
	}
	if cerr := f.df.Close(); err == nil {
		err = cerr
	}
	if err == nil {
		err = os.Chtimes(f.tmp, f.mtime, f.mtime)
	}
	if err == nil && len(bad) > 0 {
		err = saveMap(marker, &mapFile{V: 1, Name: filepath.Base(f.dst), Size: f.size, MTime: f.mtime.UnixNano(), Done: bad.gaps(f.size).pairs(), Bad: bad.pairs()})
	}
	if err == nil {
		err = os.Rename(f.tmp, f.dst)
	}
	if err != nil {
		os.Remove(f.tmp)
		if f.base != "" {
			os.Remove(mapPath(f.base))
		}
		return nil, err
	}
	if len(bad) == 0 {
		os.Remove(marker) // whole now
	}
	if f.base != "" {
		os.Remove(mapPath(f.base))
	}
	return rec, nil
}

// fixDirs gives directories their source modes and times, deepest first, once
// nothing more will be written inside them.
func (e *Engine) fixDirs() {
	e.mu.Lock()
	dirs := e.dirs
	e.mu.Unlock()
	for i := len(dirs) - 1; i >= 0; i-- {
		d := dirs[i]
		if err := os.Chmod(d.dst, d.mode.Perm()); err != nil {
			e.logErr("chmod", d.dst, err)
		}
		if err := os.Chtimes(d.dst, d.mtime, d.mtime); err != nil {
			e.logErr("times", d.dst, err)
		}
	}
}

func (e *Engine) logErr(op, path string, err error) {
	if e.opt.Errors != nil {
		e.opt.Errors.Log(op, path, err)
	}
}

// control marks stuck reads and steps the tuners every controlTick, samples
// the peak rate, and polls the disks.
func (e *Engine) control(stop <-chan struct{}) {
	tick := time.NewTicker(controlTick)
	defer tick.Stop()
	for i := 0; ; i++ {
		select {
		case <-stop:
			return
		case now := <-tick.C:
			at := now.Sub(e.start)
			e.markStuck(at)
			e.watchStalls(now)
			e.pollDevices(now, false)
			e.measureSplit(now)
			end := e.nearEnd(now)
			// The tuners take turns: R is judged on every read, flying ones
			// among them, so a change of W in the middle of R's test would
			// be taken for R's doing, and the other way round.
			wait := e.slowOn.Load() && e.slowTuner.Busy()
			if w := e.tuner.Step(tuner.Probe{Now: at, Starved: end || e.short(&e.flyShort, at), Wait: wait}); int64(w) != e.flying.Load() {
				e.flying.Store(int64(w))
				e.poke()
			}
			if e.slowOn.Load() {
				if r := e.slowTuner.Step(tuner.Probe{Now: at, Starved: end || e.short(&e.slowShort, at), Wait: e.tuner.Busy()}); int64(r) != e.slowLane.Load() {
					e.slowLane.Store(int64(r))
					e.poke()
				}
			}
			if i%5 != 0 {
				continue
			}
			if r, ok := e.global.Rate(now); ok {
				for {
					old := e.peak.Load()
					if r <= float64frombits(old) || e.peak.CompareAndSwap(old, float64bits(r)) {
						break
					}
				}
			}
		}
	}
}

// short: a lane has been short of work (since, from note) for starvedAfter.
func (e *Engine) short(since *atomic.Int64, at time.Duration) bool {
	s := since.Load()
	return s != 0 && at-time.Duration(s-1) >= starvedAfter
}

// nearEnd: less than 10 s of work left, too little to measure anything by.
func (e *Engine) nearEnd(now time.Time) bool {
	if e.scanning.Load() {
		return false
	}
	left := e.bytesTotal.Load() - e.bytesDone.Load() - e.bytesFailed.Load()
	r, ok := e.global.Rate(now)
	return ok && float64(left) < r*10
}

// pollDevices refreshes each disk's rates about once a second. Like the main
// rate, a disk's rate is measured back from now over the shortest span (at
// least a second) in which its counters moved, so a disk that is slowly
// grinding through error correction shows a small rate, not zero. Only a disk
// that did nothing for two minutes shows as idle.
func (e *Engine) pollDevices(now time.Time, force bool) {
	e.mu.Lock()
	defer e.mu.Unlock()
	for _, w := range e.devs {
		if !force && now.Sub(w.prevAt) < time.Second {
			continue
		}
		s, err := w.src.Stats()
		if err != nil {
			w.view.OK = false
			continue
		}
		w.prevAt = now
		if !w.haveFirst {
			w.first, w.haveFirst = s, true
		}
		w.hist = append(w.hist, devSample{at: now, s: s})
		for len(w.hist) > 2 && now.Sub(w.hist[1].at) > devHistory {
			w.hist = w.hist[1:]
		}
		w.view.Errors = (s.ReadErrors - w.first.ReadErrors) + (s.WriteErrors - w.first.WriteErrors)
		w.view.Retries = (s.ReadRetries - w.first.ReadRetries) + (s.WriteRetries - w.first.WriteRetries)
		if w.view.Errors > 0 || w.view.Retries > 0 {
			why := fmt.Sprintf("%s counted %d errors and %d retries", w.view.Info.Name, w.view.Errors, w.view.Retries)
			if w.role != "dest" {
				e.srcTrouble(why)
			}
			if w.role != "source" {
				e.dstTrouble(why) // takes none of the engine's locks: safe under e.mu
			}
		}
		if len(w.hist) < 2 {
			continue
		}
		w.view.OK = true
		w.view.Idle = true
		w.view.Window = now.Sub(w.hist[0].at) // idle this long, unless movement is found below
		for k := len(w.hist) - 2; k >= 0; k-- {
			a := w.hist[k]
			if now.Sub(a.at) >= time.Second && w.moved(a.s, s) {
				w.view.Rates = devstat.Diff(a.s, s, now.Sub(a.at))
				w.view.Window = now.Sub(a.at)
				w.view.Idle = false
				break
			}
		}
	}
}

// Snapshot returns the current state for the display.
func (e *Engine) Snapshot() Snapshot {
	now := time.Now()
	s := Snapshot{
		Now: now, Start: e.start,
		Scanning:     e.scanning.Load(),
		FilesTotal:   e.filesTotal.Load(),
		FilesDone:    e.filesDone.Load(),
		FilesSkipped: e.filesSkipped.Load(),
		FilesFailed:  e.filesFailed.Load(),
		Links:        e.links.Load(),
		Dirs:         e.dirsSeen.Load(),
		BytesTotal:   e.bytesTotal.Load(),
		BytesDone:    e.bytesDone.Load(),
		BytesSkipped: e.bytesSkipped.Load(),
		BytesFailed:  e.bytesFailed.Load(),
		Retries:      e.retries.Load(),
		Tuner:        e.tuner.Status(now.Sub(e.start)),
		Queue:        int(e.queue.Load()),
		QueueHow:     e.queueHow.Load().(string),
		SlowLane:     int(e.slowLane.Load()),
		InFly:        int(e.inLane[laneFly].Load()),
		InSlow:       int(e.inLane[laneSlow].Load()),
		InTry:        int(e.inLane[laneTry].Load()),
		InProbe:      int(e.inLane[laneProbe].Load()),
		Reserve:      int(reserve(e.queue.Load())),
		Filling:      e.filling.Load(),
		Probed:       e.probed.Load(),
		ProbedFresh:  e.probeFresh.Load(),
		SweepDone:    int(e.sweepDone.Load()),
		SweepOf:      int(e.sweepOf.Load()),
		ChunkHow:     e.chunkHow.Load().(string),
		Reading:      int(e.reading.Load()),
		Stuck:        int(e.stuck.Load()),
		PeakStuck:    int(e.peakStuck.Load()),
		Quarantined:  int(e.quarantine.Load()),
		Chunk:        int(e.chunk.Load()),
		Canceled:     e.canceled.Load(),
		Done:         e.done.Load(),
		BytesResumed: e.bytesResumed.Load(),
		BytesZeroed:  e.bytesZeroed.Load(),
		BadRanges:    e.badRanges.Load(),
		BadBytes:     e.badBytes.Load(),
		BadFiles:     e.badFiles.Load(),
		FilesRescued: e.filesRescued.Load(),
		Rescue:       e.opt.Rescue,
		Peak:         float64frombits(e.peak.Load()),
		Signed:       e.signed.Load(),
		SigReused:    e.sigReused.Load(),
		SignFailed:   e.signFailed.Load(),
		SignTime:     time.Duration(e.signTime.Load()),
		Signing:      e.opt.Signer != nil,
		Mismatches:   e.mismatches.Load(),
		HashDiffers:  e.hashDiffers.Load(),
		ReadBack:     e.readBack.Load(),
		Verified:     e.verified.Load(),
		SrcRecords:   e.srcWritten.Load(),
		SrcHad:       e.srcHad.Load(),
		SrcHeld:      e.srcHeld.Load(),
		SrcRefused:   e.srcRefused.Load(),
		SrcProblem:   e.srcProblem.reason(),
		DstProblem:   e.dstProblem.reason(),
	}
	if e.opt.Mismatches != nil {
		s.MismatchFile = e.opt.Mismatches.Path()
	}
	e.sweepSnapshot(&s)
	s.SrcProfile, s.DstProfile = profileName(e.srcHDD), profileName(e.dstHDD)
	s.SrcProfileHow, s.DstProfileHow = e.srcHow, e.dstHow
	if w := e.ordered; w != nil {
		s.Ordered = true
		s.Layout = e.opt.Layout.String()
		s.BufferHeld, s.BufferPeak, s.BufferRAM = w.heldNow.Load(), w.heldPeak.Load(), w.ram
		s.ScratchHeld = w.scratchNow.Load()
		if w.scratch != nil {
			s.ScratchCap = w.scratch.cap
		}
		s.Batches, s.FlushTime, s.WriterWaiting = w.batches.Load(), time.Duration(w.flushTime.Load()), w.waiting.Load()
		s.LandedAdjacent, s.LandedApart, s.LandedSplit = w.adjacent.Load(), w.apart.Load(), w.split.Load()
	}
	if e.sweepFrom.Load() != 0 {
		s.Sweep = int(e.sweeps.Load()) + 1
	}
	switch {
	case e.slowOn.Load():
		s.SlowTuner = e.slowTuner.Status(now.Sub(e.start))
	case s.SlowLane > 0:
		s.SlowTuner = tuner.Status{Mode: "fixed", Readers: s.SlowLane}
	default:
		s.SlowTuner = tuner.Status{Mode: "off"}
	}
	s.Rate, s.RateOK = e.global.Rate(now)
	s.RateSettled = e.global.Settled()
	s.Avg, _ = e.global.Average(now)
	// The peak is sampled ten times a second; a run shorter than that, or the
	// moment now, may be higher.
	s.Peak = math.Max(s.Peak, math.Max(s.Rate, s.Avg))
	s.Idle = e.global.Idle(now)
	if e.opt.Errors != nil {
		s.Errors = e.opt.Errors.Count()
		s.ErrorFile = e.opt.Errors.Path()
		s.LastError = e.opt.Errors.Last()
	}
	e.mu.Lock()
	for f := range e.active {
		a := Active{Show: f.show, Size: f.size, Done: f.done.Load(), Age: now.Sub(f.started),
			Reading: f.reads.Load() > 0, Quarantined: quarantined(f)}
		a.Recovered = !a.Quarantined && f.everSlow.Load() && f.flying.Load() > 0
		a.SlowLane = f.inLane.Load()
		if f.meter != nil {
			a.Rate, a.RateOK = f.meter.Rate(now)
		}
		s.Active = append(s.Active, a)
	}
	for _, w := range e.devs {
		s.Devices = append(s.Devices, w.view)
	}
	e.mu.Unlock()
	sort.Slice(s.Active, func(i, j int) bool { return s.Active[i].Age > s.Active[j].Age })
	return s
}
