// Package copier is qclone's engine.
//
// One goroutine walks the sources and queues files (copying can start before
// the walk ends). From an SSD, the dispatcher (internal/dispatch) hands each
// of a pool of workers a chunk to read, and the worker writes it at the same
// offset in a hidden temporary file beside the destination. So a big file is
// read by several workers at once and many small files are copied side by
// side. When a file's last chunk lands, the temporary file gets the source's
// mode and times and is renamed into place, so a destination file is either
// the old one or a complete new one, never half-written. How the dispatcher
// chooses (regions, lanes, tries, probes, the tuners) is in its package; a
// spinning source is read in disk order instead (sweep.go).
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
	"qclone/internal/dispatch"
	"qclone/internal/errlog"
	"qclone/internal/extent"
	"qclone/internal/nocache"
	"qclone/internal/plan"
	"qclone/internal/rate"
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
	Errors       *errlog.Log
	Sim          sim.Drive   // pretend the source is this drive
	Rescue       bool        // install files with unreadable ranges, zeros there
	Order        plan.Order  // the order files are copied in, to a solid-state destination
	Layout       plan.Layout // the order files land in, on a spinning destination

	Verify    bool          // read each file back from the destination and compare (--verify)
	StallLine time.Duration // a read this slow puts its disk in the problem state (0: 500 ms)

	SrcMedium, DstMedium string // "ssd" or "hdd" to override what the disk says (--medium-src, --medium-dst)
	Buffer               int64  // RAM for the reorder buffer (0: the smaller of free and half of available)
	Scratch              string // a folder on a spare SSD for what the buffer can't hold in RAM
	NoERC                bool   // don't cap a spinning source's error recovery (--no-erc)

	slowTuner *tuner.Config // tests only: R's tuner configuration
}

const controlTick = 20 * time.Millisecond // marking stuck reads, stepping the tuners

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

	// v6: --verify and the problem state.
	Verified               int64  // files read back and checked (--verify)
	SrcProblem, DstProblem string // why each disk is in the problem state ("" when it isn't)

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
	reads               atomic.Int64   // the sweep's reads of it in flight now (a spinning source)
	dp                  *dispatch.File // the dispatcher's view of it

	once    sync.Once
	sf, df  *os.File
	openErr error

	errMu    sync.Mutex
	failOp   string
	failErr  error
	failed   atomic.Bool
	canceled atomic.Bool

	// Attributes (records.go).
	hash  *fileHash // --verify's, from the stream
	dir   *dirState // its destination directory
	attrs *srcAttrs // its source's attributes, read in the walk (a spinning source)

	// The ordered writer's (ordered.go).
	partTagged bool // its part wears the yellow tag
	mapped     bool // a .map was saved for it this run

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

	d      *dispatch.Dispatcher
	seq    atomic.Uint64
	global *rate.Meter
	peak   atomic.Uint64 // float64 bits

	filesTotal, filesDone, filesSkipped, filesFailed atomic.Int64
	links, dirsSeen                                  atomic.Int64
	bytesTotal, bytesDone, bytesSkipped, bytesFailed atomic.Int64
	readBytes, retries                               atomic.Int64
	bytesResumed, bytesZeroed, filesRescued          atomic.Int64
	badRanges, badBytes, badFiles                    atomic.Int64
	scanning, dispatchDone                           atomic.Bool
	canceled, done                                   atomic.Bool

	mu      sync.Mutex
	active  map[*file]struct{}
	dirs    []dirAttr
	seen    map[string]struct{}
	fold    bool            // the destination ignores letter case
	tmps    map[string]bool // temporary names in use this run (folded)
	scanEnd chan struct{}
	devs    []*devWatch
	srcDev  *devWatch // the one source disk, when there is exactly one

	// Attributes and the problem state (records.go).
	stallLine              time.Duration
	srcProblem, dstProblem problem
	stopRun                context.CancelFunc // stops the run (a destination with a problem)
	srcHDD                 bool               // the source is a spinning disk
	held                   atomic.Int64       // out-of-order chunk bytes held for --verify's hash
	verified               atomic.Int64
	dirMu                  sync.Mutex
	dirByDst               map[string]*dirState
	walkOver               bool // e.dirMu
	ordered                *orderedWriter
	sw                     *sweeper    // a spinning source's state
	direct                 atomic.Bool // write straight into parts, even with the ordered writer (it has finished)
	dstHDD                 bool
	srcHow, dstHow         string
	startErr               error // why Run can't start (the scratch disk)

	readFault    func(show string, off int64, n int) error // tests only
	beforeVerify func(show string, part *os.File)           // tests only: runs before a part is read back for --verify
}

// New prepares a run.
func New(p *plan.Plan, opt Options) *Engine {
	if opt.Retries < 1 {
		opt.Retries = 1
	}
	now := time.Now()
	e := &Engine{
		plan:       p,
		opt:        opt,
		start:      now,
		global:     rate.New(now),
		active:     map[*file]struct{}{},
		tmps:       map[string]bool{},
		fold:       !caseSensitive(existingAncestor(p.Dst)),
		stallLine:  opt.StallLine,
		dirByDst:   map[string]*dirState{},
	}
	if e.stallLine <= 0 {
		e.stallLine = defaultStallLine
	}
	if opt.Rescue {
		e.srcTrouble("--rescue: the source is being rescued")
	}
	if p.Overlap {
		e.seen = map[string]struct{}{}
	}
	e.scanning.Store(true)
	e.openDevices()
	e.setProfiles()
	window := 1
	if opt.Order == plan.OrderHash && e.ordered == nil {
		window = dispatch.HashWindow
	}
	// The source disks' largest read in one command, for the chunk.
	var most int64
	for _, w := range e.devs {
		if m := w.view.Info.MaxRead; w.role != "dest" && m > 0 && (most == 0 || m < most) {
			most = m
		}
	}
	do := dispatch.Options{
		Readers: opt.Readers, Tuner: opt.Tuner, SlowLane: opt.SlowLane, SlowFixed: opt.SlowFixed,
		Queue: opt.Queue, NoLanes: opt.NoLanes, StuckAfter: opt.StuckAfter, StallLine: e.stallLine,
		Chunk: opt.Chunk, MaxRead: most, RegionSize: opt.RegionSize, Fixed: opt.Fixed, Window: window,
	}
	if w := e.srcDev; w != nil {
		do.SourceStats = w.src.Stats
	}
	if opt.slowTuner != nil {
		do = do.WithSlowTuner(*opt.slowTuner)
	}
	var ahead dispatch.Ahead // an interface: left nil, not a nil pointer, without the ordered writer
	if e.ordered != nil {
		ahead = e.ordered
	}
	e.d = dispatch.New(caller{e}, ahead, do, now)
	return e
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
		e.d.Queue().Close()
	}()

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
	readersDone := make(chan struct{}) // v5's workers, through the dispatcher
	if e.sw == nil {
		go func() {
			defer close(readersDone)
			e.d.Run(ctx)
		}()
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
		<-readersDone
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
	e.pollDevices(time.Now(), true)
	e.done.Store(true)
	return nil
}

func (e *Engine) scan(ctx context.Context) {
	defer func() {
		e.walkEnded()
		e.scanning.Store(false)
		e.d.Queue().Close()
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
			// Size and modification time decide, as in v5, whatever
			// attributes either side carries.
			if fi, err := os.Lstat(en.Dst); err == nil && fi.Mode().IsRegular() && fi.Size() == size && near(fi.ModTime(), en.Info.ModTime(), e.opt.ModifyWindow) {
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
			f.dp = &dispatch.File{Size: size, Seq: e.seq.Add(1), Data: f}
			f.dp.Key = f.dp.Seq
			if e.opt.Order == plan.OrderHash {
				h := fnv.New64a()
				io.WriteString(h, en.Show)
				f.dp.Key = h.Sum64()
			}
			e.d.Queue().Push(f.dp)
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

// caller is what the dispatcher calls back (dispatch.Caller): copy mode's
// own work around each read.
type caller struct{ e *Engine }

func fileOf(d *dispatch.File) *file { return d.Data.(*file) }

// Start readies f when the dispatcher takes it: its part, its --verify hash,
// and what's left of it to copy (all of it, or what an earlier run didn't).
func (c caller) Start(d *dispatch.File) []dispatch.Span {
	e, f := c.e, fileOf(d)
	f.started = time.Now()
	f.meter = rate.New(f.started)
	f.refs.Store(1) // the dispatcher's own reference, until its last region is handed out
	e.prepare(f)
	e.startHash(f)
	todo := ranges{{0, f.size}}
	if f.resuming {
		f.rangeMu.Lock()
		todo = f.doneSet.gaps(f.size)
		f.rangeMu.Unlock()
	}
	out := make([]dispatch.Span, 0, len(todo))
	for _, g := range todo {
		if g.Len > 0 {
			out = append(out, dispatch.Span{Off: g.Off, Len: g.Len})
		}
	}
	return out
}

// Started lists f as in flight, and gives it to the ordered writer.
func (c caller) Started(d *dispatch.File) {
	e, f := c.e, fileOf(d)
	e.mu.Lock()
	e.active[f] = struct{}{}
	e.mu.Unlock()
	if w := e.ordered; w != nil {
		w.enqueue(f)
	}
}

func (c caller) Gone(d *dispatch.File) bool {
	f := fileOf(d)
	return f.failed.Load() || f.canceled.Load()
}

func (c caller) Ref(d *dispatch.File)     { fileOf(d).refs.Add(1) }
func (c caller) Release(d *dispatch.File) { c.e.release(fileOf(d)) }
func (c caller) Abandon(d *dispatch.File) { fileOf(d).canceled.Store(true) }
func (c caller) Open(d *dispatch.File) error {
	return c.e.open(fileOf(d))
}
func (c caller) ReadAt(d *dispatch.File, b []byte, off int64) (int, error) {
	return c.e.readAt(fileOf(d), b, off)
}
func (c caller) Trouble(why string) { c.e.srcTrouble(why) }
func (c caller) Read(ctx context.Context, j dispatch.Job, buf *[]byte, id int) (int, bool) {
	return c.e.copyChunk(ctx, j, buf, id)
}

func (e *Engine) open(f *file) error {
	f.once.Do(func() {
		sf, err := os.Open(f.src)
		if err != nil {
			f.openErr = err
			return
		}
		if !e.opt.Cached {
			nocache.Set(sf)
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
				nocache.Set(df)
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

// copyChunk copies one chunk for worker id. clean is false when it ran into
// unreadable sectors (and was salvaged piece by piece). The read counts as
// over (endRead) before the write, so a slow destination doesn't make reads
// look stuck.
func (e *Engine) copyChunk(ctx context.Context, j dispatch.Job, buf *[]byte, id int) (n int, clean bool) {
	f := fileOf(j.F)
	if f.failed.Load() || f.canceled.Load() {
		return 0, true
	}
	if err := e.open(f); err != nil {
		f.fail("open", err)
		return 0, true
	}
	if j.N == 0 {
		return 0, true
	}
	b := alignedBuf(buf, j.N)
	var err error
	shrank := false
	for attempt := 1; ; attempt++ {
		n, err = e.readAt(f, b, j.Off)
		if n == j.N {
			err = nil
			break
		}
		if err == nil || errors.Is(err, io.EOF) {
			shrank = true
			err = fmt.Errorf("file shrank to %d bytes while being copied (was %d)", j.Off+int64(n), f.size)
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
		f.fail(fmt.Sprintf("read at byte %d", j.Off), err)
		return 0, true
	}
	if err != nil {
		e.srcTrouble("a read failed")
		return e.salvage(f, func() bool { return ctx.Err() != nil }, b, j.Off), false
	}
	e.d.EndRead(id)
	if e.store(f, j.Off, b) != nil {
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
	f.dp.AddDone(int64(n))
	e.bytesDone.Add(int64(n))
}

func (e *Engine) readAt(f *file, b []byte, off int64) (n int, err error) {
	defer func() { e.d.CountRead(n) }()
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
func alignedBuf(buf *[]byte, n int) []byte { return dispatch.AlignedBuf(buf, n) }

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
		// Installed beside the sweep, a few at a time, so a read-back
		// (--verify) never holds up one of its three readers.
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
		if err := e.install(f, bad); err != nil {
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
		e.afterInstall(f, false) // still yellow: zeros stand in for what couldn't be read
	default:
		e.filesDone.Add(1)
		e.afterInstall(f, true)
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
func (e *Engine) install(f *file, bad ranges) error {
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
	if err == nil {
		// Attributes while the part is still writable: a read-only source
		// file makes a read-only copy.
		err = e.finishAttrs(f, f.df, bad)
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
		return err
	}
	if len(bad) == 0 {
		os.Remove(marker) // whole now
	}
	if f.base != "" {
		os.Remove(mapPath(f.base))
	}
	return nil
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

// control has the dispatcher mark stuck reads and step the tuners every
// controlTick, samples the peak rate, and polls the disks.
func (e *Engine) control(stop <-chan struct{}) {
	tick := time.NewTicker(controlTick)
	defer tick.Stop()
	for i := 0; ; i++ {
		select {
		case <-stop:
			return
		case now := <-tick.C:
			e.watchStalls(now)
			e.pollDevices(now, false)
			// Stuck reads, split reads, and the tuners' turn.
			e.d.Tick(now, e.nearEnd(now))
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
		Verified:     e.verified.Load(),
		SrcProblem:   e.srcProblem.reason(),
		DstProblem:   e.dstProblem.reason(),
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
	ds := e.d.Stats(now)
	s.Tuner, s.SlowTuner = ds.Tuner, ds.SlowTuner
	s.Queue, s.QueueHow, s.SlowLane = ds.Queue, ds.QueueHow, ds.SlowLane
	s.InFly, s.InSlow, s.InTry, s.InProbe = ds.InFly, ds.InSlow, ds.InTry, ds.InProbe
	s.Reserve, s.Filling, s.Probed, s.ProbedFresh = ds.Reserve, ds.Filling, ds.Probed, ds.ProbedFresh
	s.Sweep, s.SweepDone, s.SweepOf, s.ChunkHow = ds.Sweep, ds.SweepDone, ds.SweepOf, ds.ChunkHow
	s.Reading, s.Stuck, s.PeakStuck = ds.Reading, ds.Stuck, ds.PeakStuck
	s.Quarantined, s.Chunk = ds.Quarantined, ds.Chunk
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
			Reading: f.reads.Load() > 0 || f.dp.Reading(), Quarantined: f.dp.Quarantined()}
		a.Recovered = f.dp.Recovered()
		a.SlowLane = f.dp.InSlowLane()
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
