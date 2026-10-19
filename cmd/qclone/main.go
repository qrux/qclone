// qclone copies directories like rclone copy, but sorts the source's data into
// fresh and slow as it reads, keeps fresh reads flowing while slow data grinds
// in a lane of its own, measures the drive instead of assuming it, shows a rate
// that never reads zero while data is moving, and keeps errors out of the
// terminal. It also scans trees for duplication (--scan), read-only, and
// removes v6.2's old hash records (--remove-revfs-xattrs).
//
// qclone never writes to standard output, except --help and --version: what
// it shows goes to the terminal's /dev/tty, and with no terminal it shows
// nothing (spec qclone-v7.3 8.5, as amended by Q).
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/signal"
	"runtime/debug"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"

	"qclone/internal/copier"
	"qclone/internal/errlog"
	"qclone/internal/exit"
	"qclone/internal/plan"
	"qclone/internal/sim"
	"qclone/internal/tuner"
	"qclone/internal/ui"
)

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
		return 0, fmt.Errorf("bad size")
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
		return 0, fmt.Errorf("bad size")
	}
	return n * mult, nil
}

// flags is every flag, parsed.
type flags struct {
	set map[string]bool // the flags given

	readers, maxReaders, slowLane, queue int
	noLanes, fixed, cached, plain        bool
	noColor, rescue, verify, noERC       bool
	order, chunk, errors, simulate       string
	layout, buffer, scratch              string
	mediumSrc, mediumDst                 string
	help, version                        bool

	survey, scan, maskStudy, remove bool
	duplog, maskStats               string
	filesOnly, crossMounts          bool
	ignoreNoatime, apply            bool
}

// The modes, and the flags each takes beyond --help and --version. A flag
// given in a mode that doesn't take it is refused (exit 16), so nothing on
// the command line suggests a scan writes (spec qclone-v7.3 5.1.5, 5.21.3,
// 7.6).
var (
	readFlags = []string{"errors", "cached", "medium-src", "readers", "j", "max-readers", "slow-lane", "queue", "no-lanes", "fixed", "chunk", "buffer", "plain", "no-color", "cross-mounts", "ignore-noatime"}
	modeFlags = map[string][]string{
		"copy":                {"readers", "j", "max-readers", "slow-lane", "queue", "no-lanes", "order", "chunk", "fixed", "errors", "cached", "rescue", "plain", "no-color", "simulate", "verify", "layout", "buffer", "scratch", "medium-src", "medium-dst", "no-erc"},
		"survey":              {"survey", "layout", "plain", "no-color"},
		"scan":                append([]string{"scan", "duplog", "files-only"}, readFlags...),
		"mask-study":          append([]string{"mask-study", "create-fastcdc-mask-stats"}, readFlags...),
		"remove-revfs-xattrs": {"remove-revfs-xattrs", "apply", "cross-mounts", "errors", "plain", "no-color"},
	}
	// owner is the mode a flag belongs to, for the refusal's wording, when
	// it belongs to only one.
	owner = map[string]string{
		"duplog": "--scan", "files-only": "--scan",
		"create-fastcdc-mask-stats": "--mask-study",
		"apply":                     "--remove-revfs-xattrs",
		"cross-mounts":              "--scan, --mask-study or --remove-revfs-xattrs",
		"ignore-noatime":            "--scan or --mask-study",
	}
)

// parse reads args. Flags may come anywhere, as with rclone; "--" ends them.
func parse(args []string) (*flags, []string, *exit.Refusal) {
	f := &flags{}
	fs := flag.NewFlagSet("qclone", flag.ContinueOnError)
	fs.SetOutput(io.Discard)
	fs.IntVar(&f.readers, "readers", 4, "")
	fs.IntVar(&f.readers, "j", 4, "")
	fs.IntVar(&f.maxReaders, "max-readers", 256, "")
	fs.IntVar(&f.slowLane, "slow-lane", 4, "")
	fs.IntVar(&f.queue, "queue", 0, "")
	fs.BoolVar(&f.noLanes, "no-lanes", false, "")
	fs.StringVar(&f.order, "order", "hash", "")
	fs.StringVar(&f.chunk, "chunk", "", "")
	fs.BoolVar(&f.fixed, "fixed", false, "")
	fs.StringVar(&f.errors, "errors", "", "")
	fs.BoolVar(&f.cached, "cached", false, "")
	fs.BoolVar(&f.rescue, "rescue", false, "")
	fs.BoolVar(&f.plain, "plain", false, "")
	fs.BoolVar(&f.noColor, "no-color", false, "")
	fs.StringVar(&f.simulate, "simulate", "", "")
	fs.BoolVar(&f.verify, "verify", false, "")
	fs.BoolVar(&f.survey, "survey", false, "")
	fs.StringVar(&f.layout, "layout", "", "")
	fs.StringVar(&f.buffer, "buffer", "", "")
	fs.StringVar(&f.scratch, "scratch", "", "")
	fs.StringVar(&f.mediumSrc, "medium-src", "", "")
	fs.StringVar(&f.mediumDst, "medium-dst", "", "")
	fs.BoolVar(&f.noERC, "no-erc", false, "")
	fs.BoolVar(&f.scan, "scan", false, "")
	fs.StringVar(&f.duplog, "duplog", "", "")
	fs.BoolVar(&f.filesOnly, "files-only", false, "")
	fs.BoolVar(&f.crossMounts, "cross-mounts", false, "")
	fs.BoolVar(&f.ignoreNoatime, "ignore-noatime", false, "")
	fs.BoolVar(&f.maskStudy, "mask-study", false, "")
	fs.StringVar(&f.maskStats, "create-fastcdc-mask-stats", "", "")
	fs.BoolVar(&f.remove, "remove-revfs-xattrs", false, "")
	fs.BoolVar(&f.apply, "apply", false, "")
	fs.BoolVar(&f.version, "version", false, "")
	fs.BoolVar(&f.help, "help", false, "")
	fs.BoolVar(&f.help, "h", false, "")
	var pos []string
	rest := args
	for len(rest) > 0 {
		if err := fs.Parse(rest); err != nil {
			return nil, nil, exit.New(exit.Usage, "%s", flagError(err))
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
	f.set = map[string]bool{}
	fs.Visit(func(fl *flag.Flag) { f.set[fl.Name] = true })
	return f, pos, nil
}

// flagError is the flag package's complaint, without a flag's value, which
// could be a path: "invalid value "x" for flag -readers: ..." becomes
// "--readers: bad value".
func flagError(err error) string {
	msg := err.Error()
	if strings.HasPrefix(msg, "invalid value ") || strings.HasPrefix(msg, "invalid boolean value ") {
		if i := strings.Index(msg, " for flag -"); i >= 0 {
			name := msg[i+len(" for flag -"):]
			if j := strings.IndexByte(name, ':'); j >= 0 {
				name = name[:j]
			}
			return "--" + strings.TrimLeft(name, "-") + ": bad value"
		}
		return "a flag has a bad value"
	}
	return msg // "flag provided but not defined: -x", "flag needs an argument: -x": names only the flag
}

// mode is which mode the flags choose, or a refusal (exit 16) when they name
// two, or a flag the mode doesn't take.
func (f *flags) mode() (string, *exit.Refusal) {
	var modes []string
	for _, m := range []string{"survey", "scan", "mask-study", "remove-revfs-xattrs"} {
		if f.set[m] {
			modes = append(modes, m)
		}
	}
	if len(modes) > 1 {
		return "", exit.New(exit.Flags, "--%s can't be combined with --%s", modes[1], modes[0])
	}
	mode := "copy"
	if len(modes) == 1 {
		mode = modes[0]
	}
	ok := map[string]bool{}
	for _, n := range modeFlags[mode] {
		ok[n] = true
	}
	var bad []string
	for n := range f.set {
		if !ok[n] && n != "help" && n != "h" && n != "version" {
			bad = append(bad, n)
		}
	}
	sort.Strings(bad)
	if len(bad) > 0 {
		n := bad[0]
		if n == "j" {
			n = "readers"
		}
		if mode == "copy" {
			if o := owner[n]; o != "" {
				return "", exit.New(exit.Flags, "--%s goes only with %s", n, o)
			}
		}
		return "", exit.New(exit.Flags, "--%s can't be combined with --%s", n, mode)
	}
	return mode, nil
}

// reading is how a source is read, for copy mode and for the scan and the
// study: the readers, the lanes, the tuners, the chunk, the cache.
type reading struct {
	readers, slowLane, queue int
	slowFixed                bool
	tuner                    tuner.Config
	chunk                    int
	buffer                   int64
}

// values checks the flags' values (exit 2 when one is bad). The line names
// the flag, never its value.
func (f *flags) values() (*reading, *exit.Refusal) {
	bad := func(format string, a ...interface{}) (*reading, *exit.Refusal) {
		return nil, exit.New(exit.Usage, format, a...)
	}
	if f.maxReaders < 1 || f.maxReaders > 256 {
		return bad("--max-readers must be 1 to 256")
	}
	readers := f.readers
	if !f.set["readers"] && !f.set["j"] && readers > f.maxReaders {
		readers = f.maxReaders // only the default was over the cap
	}
	if f.slowLane < 0 || f.slowLane > 256 {
		return bad("--slow-lane must be 0 to 256")
	}
	if f.set["queue"] && (f.queue < 1 || f.queue > 256) {
		return bad("--queue must be 1 to 256")
	}
	if _, err := plan.ParseOrder(f.order); err != nil {
		return bad("--order must be hash, dfs or dirent")
	}
	if readers < 1 || readers > f.maxReaders {
		return bad("--readers must be 1 to --max-readers (%d)", f.maxReaders)
	}
	r := &reading{readers: readers, slowLane: f.slowLane, queue: f.queue, slowFixed: f.set["slow-lane"], tuner: tuner.DefaultConfig()}
	r.tuner.MaxReaders = f.maxReaders
	if f.chunk != "" {
		n, err := parseSize(f.chunk)
		if err != nil || n < 4<<10 || n > 64<<20 {
			return bad("--chunk must be 4K to 64M")
		}
		r.chunk = n
	}
	for _, m := range []struct{ flag, v string }{{"--medium-src", f.mediumSrc}, {"--medium-dst", f.mediumDst}} {
		if m.v != "" && m.v != "ssd" && m.v != "hdd" {
			return bad("%s must be ssd or hdd", m.flag)
		}
	}
	if f.buffer != "" {
		n, err := parseSize64(f.buffer)
		if err != nil || n < 1<<20 {
			return bad("--buffer must be at least 1M, as 512M or 16G")
		}
		r.buffer = n
	}
	if f.scratch != "" {
		if fi, err := os.Stat(f.scratch); err != nil || !fi.IsDir() {
			return bad("--scratch must be a folder")
		}
	}
	if f.layout != "" {
		if _, err := plan.ParseLayout(f.layout); err != nil {
			return bad("--layout must be finder or unix")
		}
	}
	switch f.simulate {
	case "", "degraded", "failing", "bridged", "spinning", "weak":
	default:
		return bad("--simulate knows degraded, failing, bridged, spinning and weak")
	}
	for _, n := range []struct{ flag, v string }{{"--duplog", f.duplog}, {"--create-fastcdc-mask-stats", f.maskStats}, {"--errors", f.errors}} {
		if f.set[strings.TrimPrefix(n.flag, "--")] && n.v == "" {
			return bad("%s needs a file name", n.flag)
		}
	}
	return r, nil
}

func run(args []string) (code int) {
	started := time.Now()
	t := openTTY()
	if t != nil {
		defer t.Close()
	}
	var term io.Writer
	if t != nil {
		term = t
	}
	f, pos, r := parse(args)
	if r != nil {
		return refuse(term, r)
	}
	if f.version {
		toStdout(versionString() + "\n")
		return exit.OK
	}
	if f.help {
		toStdout(usage)
		return exit.OK
	}
	mode, r := f.mode()
	if r != nil {
		return refuse(term, r)
	}
	rd, r := f.values()
	if r != nil {
		return refuse(term, r)
	}
	switch mode {
	case "survey":
		return runSurvey(t, f, pos, f.layout)
	case "scan", "mask-study":
		return runScan(t, mode, f, rd, pos, args, started)
	case "remove-revfs-xattrs":
		return runRemove(t, f, pos, args, started)
	}
	return runCopy(t, f, rd, pos, args, started)
}

// copyRefusal turns plan.Resolve's refusal into its exit status (5.20).
func copyRefusal(err error) *exit.Refusal {
	code := exit.Usage
	switch {
	case errors.Is(err, plan.ErrSource):
		code = exit.Source
	case errors.Is(err, plan.ErrNotDir):
		code = exit.DstFile
	case errors.Is(err, plan.ErrNested):
		code = exit.Into
	case errors.Is(err, plan.ErrCollide):
		code = exit.Collide
	}
	r := exit.New(code, "%s", err.Error())
	var pe *plan.Error
	if errors.As(err, &pe) {
		for _, a := range pe.Named {
			r.Name(a.What, ui.ShellQuote(a.Path))
		}
	}
	return r
}

// copyPanicHook runs once per display tick; tests make it panic.
var copyPanicHook func()

func runCopy(t *os.File, f *flags, rd *reading, pos, args []string, started time.Time) (code int) {
	var term io.Writer
	if t != nil {
		term = t
	}
	if testHook == "panic" && copyPanicHook == nil {
		copyPanicHook = func() { panic("a test hook's panic") }
	}
	var dev sim.Drive // an interface: left nil, not a nil pointer, when not simulating
	switch f.simulate {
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
	}
	p, err := plan.Resolve(pos)
	if err != nil {
		return refuse(term, copyRefusal(err))
	}
	order, _ := plan.ParseOrder(f.order)
	layout := plan.DefaultLayout(plan.FSType(plan.Existing(p.Dst)))
	if f.layout != "" {
		layout, _ = plan.ParseLayout(f.layout)
	}
	errPath := f.errors
	if errPath == "" {
		errPath = errlog.DefaultPath(started)
	}
	errLog := errlog.New(errPath, args, started)
	defer errLog.Close()
	crashTo(f.errors, errLog.OpenNow)

	color := t != nil && !f.noColor && os.Getenv("NO_COLOR") == "" && os.Getenv("TERM") != "dumb"
	eng := copier.New(p, copier.Options{
		Readers:      rd.readers,
		Tuner:        rd.tuner,
		SlowLane:     rd.slowLane,
		SlowFixed:    rd.slowFixed,
		Queue:        rd.queue,
		NoLanes:      f.noLanes,
		Chunk:        rd.chunk,
		Fixed:        f.fixed,
		Cached:       f.cached,
		ModifyWindow: time.Second,
		Retries:      3,
		Errors:       errLog,
		Sim:          dev,
		Rescue:       f.rescue,
		Order:        order,
		Verify:       f.verify,
		Layout:       layout,
		Buffer:       rd.buffer,
		Scratch:      f.scratch,
		SrcMedium:    f.mediumSrc,
		DstMedium:    f.mediumDst,
		NoERC:        f.noERC,
	})
	hist := ui.NewHistory(eng.Snapshot().Start)
	var tui *ui.TUI
	var plainOut *ui.Plain
	// A bug must not leave the terminal unusable or dump a trace on the
	// screen: restore the terminal and put the trace in the error file.
	defer func() {
		if rec := recover(); rec != nil {
			if tui != nil {
				tui.Restore()
			}
			errLog.Log("panic", "qclone", fmt.Errorf("%v\n%s", rec, debug.Stack()))
			errLog.Close()
			say(term, "qclone: stopped by an internal error; details in the error file (exit %d)\n", exit.Internal)
			code = exit.Internal
		}
	}()
	if t != nil {
		if f.plain {
			plainOut = ui.NewPlain(t, 10*time.Second)
		} else {
			var srcs []string
			for _, r := range p.Roots {
				srcs = append(srcs, r.Arg)
			}
			tui = ui.NewTUI(t, ui.Frame{Color: color, Sources: srcs, Dst: p.Dst}, hist)
			tui.Start()
			defer tui.Restore()
		}
	}

	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	sigs := make(chan os.Signal, 2)
	signal.Notify(sigs, os.Interrupt, syscall.SIGTERM, syscall.SIGHUP)
	defer signal.Stop(sigs)
	go func() {
		if _, ok := <-sigs; !ok {
			return
		}
		cancel()
		<-sigs
		if tui != nil {
			tui.Restore()
		}
		errLog.Close()
		os.Exit(exit.Stopped)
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
			if copyPanicHook != nil {
				copyPanicHook()
			}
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
	if term != nil {
		for _, l := range ui.Summary(final) {
			say(term, "%s\n", l)
		}
	}
	if w := errLog.WriteErr(); w != nil && final.Errors > 0 {
		say(term, "qclone: could not write the error file: %v\n", w)
	}
	switch {
	case final.Canceled:
		return exit.Stopped
	case runErr != nil || final.Errors > 0:
		return exit.Errors
	}
	return exit.OK
}
