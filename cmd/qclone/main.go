// qclone copies directories like rclone copy, but sorts the source's data into
// fresh and slow as it reads, keeps fresh reads flowing while slow data grinds
// in a lane of its own, measures the drive instead of assuming it, shows a rate
// that never reads zero while data is moving, and keeps errors out of the
// terminal.
package main

import (
	"context"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"runtime/debug"
	"strconv"
	"strings"
	"syscall"
	"time"

	"qclone/internal/copier"
	"qclone/internal/plan"
	"qclone/internal/sign"
	"qclone/internal/sim"
	"qclone/internal/tuner"
	"qclone/internal/ui"
)

const usage = `usage: qclone [flags] SRC [SRC...] DST
       qclone --survey [--layout L] FOLDER

Copies each SRC into the directory DST (created if missing):
  qclone /path/to/source  DST    copies the directory: DST/source/...
  qclone /path/to/source/ DST    copies what's inside it: DST/...
Files already at DST with the same size and modification time are skipped
(and, when both sides carry hash records with the same salt, the same hashes).

Each disk is solid state (ssd) or spinning (hdd), from what it says:
  ssd -> ssd  read as below (lanes, tries, probes), written anywhere
  ssd -> hdd  one writer, through the files in layout order; reads run ahead
  hdd -> ssd  the source read in disk order, flat out; written anywhere
  hdd -> hdd  disk order into a buffer, a subtree at a time; written in order

Every file copied gets salted SHA-256 and BLAKE3 hashes in extended attributes
(user.qrux.revfs.*), signed with a Secure Enclave key (one Touch ID per run),
on the copy and on the source alike, unless the source has a problem.
Anything not finished wears Finder's yellow tag.

flags:
Reading an SSD: each 32 MiB of a file is a region, judged by its reads: fresh
while they come back within 50 ms, slow (quarantined) once one doesn't. Once
there's nothing new to look at, 8 slots probe slow regions again, oldest
verdict first, in case they read fast now.

  -j, --readers N      flying reads at the start (default 4): reads of fresh
                       regions. Raised 4 at a time while that makes them faster
      --max-readers N  most flying reads, if you want a limit (default: none;
                       they're raised only while that pays; 256 at most)
      --slow-lane N    keep N reads of slow regions going, measured otherwise
                       (from 4, at most the queue length less 8, or half a
                       queue of 16 or less); 0: none
      --queue N        most reads in flight in all, which with the default
                       chunk is commands to the drive (default: measured at
                       the start on fresh data, else 32)
      --no-lanes       read every region alike, files in order, --readers at a
                       time with one read each (rclone's way, to compare)
      --chunk SIZE     bytes per read, e.g. 64K, 4M (default: the largest read
                       the source disk takes in one command, at most 256K, so
                       one read is one command; when the disk doesn't say,
                       its own counters show it, and the chunk shrinks to fit)
      --order ORDER    to an SSD: hash (default): by a hash of each path, among
                       the next 1,024 files found, to mix old and new data;
                       dfs: depth first, names sorted; dirent: depth first, as
                       the disk lists them
      --fixed          don't tune: keep --readers and --slow-lane as given

Spinning disks:
      --layout L       the order files land on a spinning destination: finder
                       (each folder's files in Finder's order, then its
                       folders) or unix (names byte by byte, files and folders
                       together). Default: finder on APFS and HFS+, else unix
      --buffer SIZE    RAM for reading ahead of the writer, e.g. 16G (default:
                       the smaller of free and half of available memory)
      --scratch FOLDER a folder on a spare SSD for what the RAM can't hold
      --medium-src ssd|hdd, --medium-dst ssd|hdd
                       override what a disk says it is (enclosures and RAID
                       controllers can say the wrong thing)
      --no-erc         don't cap a spinning source's error recovery at 7 s
                       (smartctl -l scterc,70,70, tried when smartctl is there)
A spinning source is read in three phases: a sweep in disk order that skips
past any read slower than 0.5 s; a gentle return to what was skipped; then a
grind of what still fails. A disk that shows a problem (a read error, its own
error counters moving, a stall) gets nothing written to it; a destination
with a problem stops the copy.

Hashes:
      --verify         read each file back from the destination, past the
                       cache, and hash that: the hashes then certify what's
                       on the disk, not just what was read
      --no-sign        salted hashes only: no signature, so no Touch ID

      --errors FILE    where errors go (default: <timestamp>-qclone-errors.txt
                       here); source files that don't match their own hashes
                       go to <timestamp>-qclone-mismatch.txt beside it
      --rescue         install files that have unreadable spots, with zeros
                       there (each spot is listed in the error file; a later
                       run tries those spots again)
      --cached         read and write through the OS file cache
      --plain          no full-screen display: a status line every 10 seconds
      --no-color       no colors
      --simulate degraded|failing|bridged|spinning|weak
                       pretend the source is a degraded SSD (for a demo or a
                       test); "failing" adds some sectors that can't be read;
                       "bridged" is one behind a bridge that cuts reads into
                       64K commands, 32 at a time in the drive; "spinning" is
                       a spinning disk with files scattered over it; "weak"
                       adds weak spots that stall it
      --survey         don't copy: report how FOLDER's files sit on their disk
                       (extents, gaps, how far the layout is from disk order)
      --version        print the version and exit
  -h, --help           this help

An interrupted copy resumes: rerun the same command and each file carries on
from where it stopped. A spot the source can't read is narrowed down to 4 KiB;
without --rescue that file isn't installed, and a rerun retries just its
unreadable spots.

Errors never go to the terminal; they go to the error file, which is only
created if there is an error. Exit status: 0 done, 1 some errors, 2 bad
arguments, 130 stopped.
`

func main() { os.Exit(run(os.Args[1:])) }

// version is set at build time: -ldflags "-X main.version=0.1.0" (the
// Makefile and the Homebrew formula both do). A plain go build leaves "dev".
var version = "dev"

// versionString is "qclone 0.1.0", or for an unreleased build "qclone dev
// (545c42a)" with the commit it was built from, when Go recorded one.
func versionString() string {
	v := "qclone " + version
	if version != "dev" {
		return v
	}
	if bi, ok := debug.ReadBuildInfo(); ok {
		rev, dirty := "", false
		for _, kv := range bi.Settings {
			switch kv.Key {
			case "vcs.revision":
				rev = kv.Value
			case "vcs.modified":
				dirty = kv.Value == "true"
			}
		}
		if len(rev) > 7 {
			rev = rev[:7]
		}
		if rev != "" {
			if dirty {
				rev += ", modified"
			}
			v += " (" + rev + ")"
		}
	}
	return v
}

func parseSize(s string) (int, error) {
	n, err := parseSize64(s)
	if err != nil || n > 1<<31 {
		return 0, fmt.Errorf("bad size %q", s)
	}
	return int(n), nil
}

// parseSize64 reads 64K, 4M, 16G, 2T (units of 1,024; a trailing B or iB is
// allowed).
func parseSize64(s string) (int64, error) {
	t := strings.ToUpper(strings.TrimSpace(s))
	t = strings.TrimSuffix(strings.TrimSuffix(t, "IB"), "B")
	mult := int64(1)
	for _, u := range []struct {
		suffix string
		mult   int64
	}{{"K", 1 << 10}, {"M", 1 << 20}, {"G", 1 << 30}, {"T", 1 << 40}} {
		if strings.HasSuffix(t, u.suffix) {
			mult, t = u.mult, strings.TrimSuffix(t, u.suffix)
			break
		}
	}
	n, err := strconv.ParseInt(t, 10, 64)
	if err != nil || n <= 0 || n > (1<<62)/mult {
		return 0, fmt.Errorf("bad size %q", s)
	}
	return n * mult, nil
}

func run(args []string) (code int) {
	started := time.Now()
	fs := flag.NewFlagSet("qclone", flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	var readers int
	fs.IntVar(&readers, "readers", 4, "")
	fs.IntVar(&readers, "j", 4, "")
	maxReaders := fs.Int("max-readers", 256, "")
	slowLane := fs.Int("slow-lane", 4, "")
	queue := fs.Int("queue", 0, "")
	noLanes := fs.Bool("no-lanes", false, "")
	orderFlag := fs.String("order", "hash", "")
	chunkFlag := fs.String("chunk", "", "")
	fixed := fs.Bool("fixed", false, "")
	errPath := fs.String("errors", "", "")
	cached := fs.Bool("cached", false, "")
	rescue := fs.Bool("rescue", false, "")
	plainOnly := fs.Bool("plain", false, "")
	noColor := fs.Bool("no-color", false, "")
	simulate := fs.String("simulate", "", "")
	noSign := fs.Bool("no-sign", false, "")
	verify := fs.Bool("verify", false, "")
	signBench := fs.Int("sign-bench", 0, "")
	surveyFlag := fs.Bool("survey", false, "")
	mtimeProbe := fs.Bool("mtime-probe", false, "")
	layoutFlag := fs.String("layout", "", "")
	bufferFlag := fs.String("buffer", "", "")
	scratchFlag := fs.String("scratch", "", "")
	mediumSrc := fs.String("medium-src", "", "")
	mediumDst := fs.String("medium-dst", "", "")
	noERC := fs.Bool("no-erc", false, "")
	var help bool
	showVersion := fs.Bool("version", false, "")
	fs.BoolVar(&help, "help", false, "")
	fs.BoolVar(&help, "h", false, "")

	// Flags may come anywhere, as with rclone; "--" ends them.
	var pos []string
	rest := args
	for len(rest) > 0 {
		if err := fs.Parse(rest); err != nil {
			fmt.Fprintf(os.Stderr, "qclone: %v\n\n%s", err, usage)
			return 2
		}
		rest = fs.Args()
		if len(rest) == 0 {
			break
		}
		if rest[0] == "--" {
			pos = append(pos, rest[1:]...)
			break
		}
		pos = append(pos, rest[0])
		rest = rest[1:]
	}
	if *showVersion {
		fmt.Println(versionString())
		return 0
	}
	if help {
		fmt.Print(usage)
		return 0
	}
	if *signBench > 0 {
		return benchSigning(*signBench)
	}
	if *surveyFlag {
		return runSurvey(pos, *layoutFlag)
	}
	if *mtimeProbe {
		return runMtimeProbe(pos)
	}
	bad := func(format string, a ...interface{}) int {
		fmt.Fprintf(os.Stderr, "qclone: "+format+"\n", a...)
		return 2
	}
	if *maxReaders < 1 || *maxReaders > 256 {
		return bad("--max-readers must be 1 to 256")
	}
	set := map[string]bool{}
	fs.Visit(func(f *flag.Flag) { set[f.Name] = true })
	if !set["readers"] && !set["j"] && readers > *maxReaders {
		readers = *maxReaders // only the default was over the cap
	}
	if *slowLane < 0 || *slowLane > 256 {
		return bad("--slow-lane must be 0 to 256")
	}
	if set["queue"] && (*queue < 1 || *queue > 256) {
		return bad("--queue must be 1 to 256")
	}
	order, err := plan.ParseOrder(*orderFlag)
	if err != nil {
		return bad("%v", err)
	}
	if readers < 1 || readers > *maxReaders {
		return bad("--readers must be 1 to --max-readers (%d)", *maxReaders)
	}
	cfg := tuner.DefaultConfig()
	cfg.MaxReaders = *maxReaders
	chunk := 0 // the largest read the source disk takes in one command, at most 256K
	if *chunkFlag != "" {
		n, err := parseSize(*chunkFlag)
		if err != nil {
			return bad("%v", err)
		}
		if n < 4<<10 || n > 64<<20 {
			return bad("--chunk must be 4K to 64M")
		}
		chunk = n
	}
	for _, m := range []struct{ flag, v string }{{"--medium-src", *mediumSrc}, {"--medium-dst", *mediumDst}} {
		if m.v != "" && m.v != "ssd" && m.v != "hdd" {
			return bad("%s must be ssd or hdd", m.flag)
		}
	}
	var buffer int64
	if *bufferFlag != "" {
		if buffer, err = parseSize64(*bufferFlag); err != nil || buffer < 1<<20 {
			return bad("--buffer must be at least 1M, as 512M or 16G")
		}
	}
	if *scratchFlag != "" {
		if fi, err := os.Stat(*scratchFlag); err != nil || !fi.IsDir() {
			return bad("--scratch must be a folder")
		}
	}
	var dev sim.Drive // an interface: left nil, not a nil pointer, when not simulating
	switch *simulate {
	case "":
	case "degraded":
		dev = sim.NewDevice(sim.Degraded())
	case "failing":
		dev = sim.NewDevice(sim.Failing())
	case "bridged":
		dev = sim.NewDevice(sim.Bridged())
	case "spinning":
		dev = sim.NewHDD(sim.Spinning())
	case "weak":
		dev = sim.NewHDD(sim.WeakSpinning())
	default:
		return bad("--simulate knows \"degraded\", \"failing\", \"bridged\", \"spinning\" and \"weak\"")
	}
	p, err := plan.Resolve(pos)
	if err != nil {
		fmt.Fprintf(os.Stderr, "qclone: %v\n\n%s", err, usage)
		return 2
	}
	layout := plan.DefaultLayout(plan.FSType(plan.Existing(p.Dst)))
	if *layoutFlag != "" {
		if layout, err = plan.ParseLayout(*layoutFlag); err != nil {
			return bad("%v", err)
		}
	}
	if *errPath == "" {
		*errPath = copier.DefaultErrorPath(started)
	}
	errLog := copier.NewErrorLog(*errPath, args, started)
	defer errLog.Close()
	mismatchLog := copier.NewMismatchLog(copier.MismatchPath(*errPath, started), args, started)
	defer mismatchLog.Close()

	// The signing key: one Touch ID now, for the whole run.
	var signer sign.Signer
	if runtime.GOOS == "darwin" && !*noSign {
		var err error
		if signer, err = startSigner(); err != nil {
			fmt.Fprintf(os.Stderr, "qclone: can't sign the hashes: %v\nqclone: --no-sign copies with salted hashes only (no Touch ID)\n", err)
			return 2
		}
		defer signer.Close()
	}

	// Where the display goes: the terminal if stdout is one; otherwise
	// /dev/tty (so file names show on screen but never reach a pipe or log),
	// with a plain status line on stdout.
	var tty *os.File
	if !*plainOnly {
		if ui.IsTerminal(os.Stdout) {
			tty = os.Stdout
		} else if f, err := os.OpenFile("/dev/tty", os.O_WRONLY, 0); err == nil {
			if ui.IsTerminal(f) {
				tty = f
			} else {
				f.Close()
			}
		}
	}
	var plainOut *ui.Plain
	if tty != os.Stdout {
		plainOut = ui.NewPlain(os.Stdout, 10*time.Second)
	}
	color := tty != nil && !*noColor && os.Getenv("NO_COLOR") == "" && os.Getenv("TERM") != "dumb"

	eng := copier.New(p, copier.Options{
		Readers:      readers,
		Tuner:        cfg,
		SlowLane:     *slowLane,
		SlowFixed:    set["slow-lane"],
		Queue:        *queue,
		NoLanes:      *noLanes,
		Chunk:        chunk,
		Fixed:        *fixed,
		Cached:       *cached,
		ModifyWindow: time.Second,
		Retries:      3,
		Errors:       errLog,
		Sim:          dev,
		Rescue:       *rescue,
		Order:        order,
		Signer:       signer,
		Mismatches:   mismatchLog,
		Verify:       *verify,
		Layout:       layout,
		Buffer:       buffer,
		Scratch:      *scratchFlag,
		SrcMedium:    *mediumSrc,
		DstMedium:    *mediumDst,
		NoERC:        *noERC,
	})
	hist := ui.NewHistory(eng.Snapshot().Start)
	var tui *ui.TUI
	// A bug in the display must not leave the terminal unusable or dump a
	// trace on the screen: restore the terminal and put the trace in the
	// error file.
	defer func() {
		if r := recover(); r != nil {
			if tui != nil {
				tui.Restore()
			}
			errLog.Log("panic", "qclone", fmt.Errorf("%v\n%s", r, debug.Stack()))
			errLog.Close()
			fmt.Printf("qclone: stopped by an internal error; details in %s\n", filepath.Base(errLog.Path()))
			code = 1
		}
	}()
	if tty != nil {
		var srcs []string
		for _, r := range p.Roots {
			srcs = append(srcs, r.Arg)
		}
		tui = ui.NewTUI(tty, ui.Frame{Color: color, Sources: srcs, Dst: p.Dst}, hist)
		tui.Start()
		defer tui.Restore()
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	sigs := make(chan os.Signal, 2)
	signal.Notify(sigs, os.Interrupt, syscall.SIGTERM, syscall.SIGHUP)
	go func() {
		<-sigs
		cancel()
		<-sigs
		if tui != nil {
			tui.Restore()
		}
		errLog.Close()
		os.Exit(130)
	}()

	done := make(chan error, 1)
	go func() { done <- eng.Run(ctx) }()
	tick := time.NewTicker(250 * time.Millisecond)
	defer tick.Stop()
	var runErr error
loop:
	for {
		select {
		case runErr = <-done:
			break loop
		case <-tick.C:
			s := eng.Snapshot()
			hist.Record(s.Now, s.Rate, s.RateOK && s.RateSettled, s.Reading)
			if tui != nil {
				tui.Draw(s)
			}
			if plainOut != nil {
				plainOut.Maybe(s)
			}
		}
	}
	final := eng.Snapshot()
	hist.Record(final.Now, final.Rate, final.RateOK && final.RateSettled, final.Reading)
	if runErr != nil {
		errLog.Log("start", p.Dst, runErr)
		final = eng.Snapshot()
	}
	if tui != nil {
		tui.Stop(final)
	}
	errLog.Close()
	mismatchLog.Close()
	for _, l := range ui.Summary(final) {
		fmt.Println(l)
	}
	if w := errLog.WriteErr(); w != nil && final.Errors > 0 {
		fmt.Printf("qclone: could not write the error file: %v\n", w)
	}
	switch {
	case final.Canceled:
		return 130
	case runErr != nil || final.Errors > 0:
		return 1
	}
	return 0
}
