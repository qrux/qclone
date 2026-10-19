// Package status is what qclone's full-screen display draws (internal/ui):
// one snapshot of a run, taken at one moment. Copy mode fills it in, and so
// do the modes that walk a lot of files: --scan and --mask-study,
// --remove-revfs-xattrs and --survey (each through its own Snapshot
// method), so all of them get the same display.
package status

import (
	"time"

	"qclone/internal/devstat"
	"qclone/internal/tuner"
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

	// Other modes than copying.
	Mode  string   // "" (copying), "scan", "files-only", "study", "remove" or "survey"
	Unit  string   // what the rates count: "" (bytes) or "entries"
	Extra []string // the mode's own lines (its counts), drawn under the totals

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
