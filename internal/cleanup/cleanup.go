// Package cleanup is qclone --remove-revfs-xattrs (spec qclone-v7.3 section
// 7): it counts, and with --apply removes, every extended attribute whose
// name starts with user.qrux.revfs. (v6.2's hash records) on every regular
// file, folder and symlink under each ROOT, the ROOT included; for a
// symlink, the link's own. Nothing else is touched: no other attribute, no
// data, mode, owner, ACL, flags or times, and no file is created, renamed or
// removed. It's qclone's only operation that writes to a source, and it
// writes only those removals. Symlinks are never followed, and no value is
// ever read.
package cleanup

import (
	"context"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"syscall"
	"time"

	"qclone/internal/devstat"
	"qclone/internal/errlog"
	"qclone/internal/exit"
	"qclone/internal/plan"
	"qclone/internal/rate"
	"qclone/internal/scan"
	"qclone/internal/status"
	"qclone/internal/ui"
	"qclone/internal/xattr"
)

// Prefix is what every record's name starts with: a byte-for-byte,
// case-sensitive match.
const Prefix = "user.qrux.revfs."

// names are v6.2's eight, counted by name; any other name with the prefix
// is "other names", never shown, since it could be anything.
var names = []string{"v", "salt", "sha256", "blake3", "keyid", "sig", "size", "mtime"}

// Options configure a run.
type Options struct {
	Roots       []string
	Apply       bool // remove, not just count
	CrossMounts bool
	Errors      string // --errors ("": <timestamp>-qclone-errors.txt here)
	Args        []string
	Started     time.Time
	Term        io.Writer // nil: no terminal, nothing shown
	// BeforeReport is called once the walk is over, before the report is
	// shown: the caller takes its display down.
	BeforeReport func()
	FS           scan.FS // nil: the real file systems (Statfs, Lstat, OpenDir)

	// Hooks for tests: AfterEntries, when > 0, calls Pause after that many
	// entries; Panic panics part way.
	AfterEntries int
	Pause        func()
	Panic        bool
}

// root is one ROOT and its counts.
type root struct {
	n                  int
	arg, abs           string
	info               fs.FileInfo
	entries            atomic.Int64
	files, dirs, links atomic.Int64 // entries carrying a record
	withRecords        atomic.Int64
}

// Run is one run.
type Run struct {
	opt     Options
	fsys    scan.FS
	roots   []*root
	errPath string
	errs    *errlog.Log
	stop    atomic.Bool

	byName                   [9]atomic.Int64 // the eight names, then "other names"
	attrs, entriesTouched    atomic.Int64    // attributes removed (or found), and entries they were on
	failedEntries, failedAtt atomic.Int64
	notEntered               atomic.Int64
	walked                   atomic.Int64

	// The display's (Snapshot).
	start    time.Time
	meter    *rate.Meter  // entries walked
	current  atomic.Value // string: the entry in hand
	finished atomic.Bool
	watch    *status.Watcher
}

// Prepare checks the ROOTs and the error file before anything is walked or
// created: a ROOT that isn't a folder (15), one inside another (14), a ROOT
// on a volume mounted read-only (18, with or without --apply), and an error
// file inside a ROOT (11). There's no noatime rule here (Q's decision D).
func Prepare(opt Options) (*Run, error) {
	r := &Run{opt: opt, fsys: opt.FS}
	if r.fsys == nil {
		r.fsys = scan.OS{}
	}
	if len(opt.Roots) == 0 {
		return nil, exit.New(exit.Usage, "--remove-revfs-xattrs needs at least one folder")
	}
	named := func(ref *exit.Refusal, ns ...int) *exit.Refusal {
		for _, n := range ns {
			ref.Name(fmt.Sprintf("root %d", n), ui.ShellQuote(opt.Roots[n-1]))
		}
		return ref
	}
	for i, arg := range opt.Roots {
		n := i + 1
		fi, err := r.fsys.Stat(arg)
		switch {
		case errors.Is(err, fs.ErrNotExist):
			return nil, named(exit.New(exit.NotDir, "root %d doesn't exist", n), n)
		case err != nil:
			return nil, named(exit.New(exit.NotDir, "root %d can't be opened: %s", n, why(err)), n)
		case !fi.IsDir():
			return nil, named(exit.New(exit.NotDir, "root %d isn't a folder", n), n)
		}
		abs, _ := filepath.Abs(arg)
		r.roots = append(r.roots, &root{n: n, arg: arg, abs: abs, info: fi})
	}
	for i, a := range r.roots {
		for j, b := range r.roots {
			if i != j && plan.Under(a.abs, b.info) {
				return nil, named(exit.New(exit.Nested, "root %d is inside root %d", a.n, b.n), a.n, b.n)
			}
		}
	}
	for _, rt := range r.roots {
		v, err := r.fsys.Statfs(rt.arg)
		if err != nil {
			return nil, named(exit.New(exit.NotDir, "root %d's volume can't be looked at: %s", rt.n, why(err)), rt.n)
		}
		if v.ReadOnly {
			return nil, named(exit.New(exit.ReadOnly, "root %d's volume %s is mounted read-only; nothing can be removed", rt.n, ui.ShellQuote(v.MountPoint)), rt.n)
		}
	}
	r.errPath = opt.Errors
	if r.errPath == "" {
		r.errPath = errlog.DefaultPath(opt.Started)
		if cwd, err := os.Getwd(); err == nil {
			if n := r.inside(cwd); n > 0 {
				return nil, named(exit.New(exit.Inside, "the error file would be made in this folder, which is inside root %d; pass --errors with a file outside every folder given, or run qclone from elsewhere", n), n)
			}
		}
	} else {
		parent := filepath.Dir(r.errPath)
		if n := r.inside(parent); n > 0 {
			return nil, named(exit.New(exit.Inside, "--errors would be inside root %d; put it outside every folder given", n), n)
		}
		if real, err := filepath.EvalSymlinks(r.errPath); err == nil {
			if n := r.inside(filepath.Dir(real)); n > 0 {
				return nil, named(exit.New(exit.Inside, "--errors would be inside root %d; put it outside every folder given", n), n)
			}
		}
	}
	r.errs = errlog.New(r.errPath, opt.Args, opt.Started)
	r.errs.SetOpener(r.createErrorFile)
	r.start = time.Now()
	r.meter = rate.New(r.start)
	if src, err := devstat.ForPath(r.roots[0].abs); err == nil {
		r.watch = status.NewWatcher("source+dest", src)
	}
	return r, nil
}

func (r *Run) inside(dir string) int {
	for _, rt := range r.roots {
		if plan.Under(dir, rt.info) {
			return rt.n
		}
	}
	return 0
}

// createErrorFile makes the error file at the first error: checked again,
// exclusive, never through a symlink, mode 0600. It's the one file this
// mode creates.
func (r *Run) createErrorFile(path string) (*os.File, error) {
	if n := r.inside(filepath.Dir(path)); n > 0 {
		return nil, fmt.Errorf("it would be inside root %d", n)
	}
	return os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0o600)
}

func why(err error) string {
	var pe *fs.PathError
	if errors.As(err, &pe) {
		return pe.Err.Error()
	}
	return err.Error()
}

// ErrorFile creates the error file now and returns it (for
// debug.SetCrashOutput, when the user named one).
func (r *Run) ErrorFile() (*os.File, error) { return r.errs.OpenNow() }

// Stop stops after the entry in hand; what was removed stays removed, and a
// rerun simply finishes the job.
func (r *Run) Stop() { r.stop.Store(true) }

// LogPanic puts a panic's trace in the error file.
func (r *Run) LogPanic(err error) {
	r.errs.Log("panic", "qclone", err)
	r.errs.Close()
}

type seam struct{ fs scan.FS }

func (w seam) Lstat(p string) (fs.FileInfo, error) { return w.fs.Lstat(p) }
func (w seam) OpenDir(p string) (*os.File, error)  { return w.fs.OpenDir(p) }

// Do walks every ROOT, one entry at a time in walk order, and returns the
// exit status (7.16).
func (r *Run) Do() int {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	seen := map[[2]uint64]bool{}
	for _, rt := range r.roots {
		if r.stop.Load() {
			break
		}
		var stack []uint64 // the devices of the folders on the way down
		plan.WalkFS(ctx, seam{r.fsys}, rt.abs, rt.info, func(path string, fi fs.FileInfo, err error) bool {
			if r.stop.Load() {
				cancel()
				return false
			}
			if r.opt.Panic && r.walked.Load() > 2 {
				panic("a test hook's panic")
			}
			if err != nil {
				if fi != nil && fi.IsDir() {
					r.errs.Log("list", path, fmt.Errorf("the folder can't be read: %s", why(err)))
				} else {
					r.errs.Log("stat", path, fmt.Errorf("can't be looked at: %s", why(err)))
				}
				return false
			}
			st, _ := fi.Sys().(*syscall.Stat_t)
			var dev, ino uint64
			var nlink uint64 = 1
			if st != nil {
				dev, ino, nlink = uint64(st.Dev), st.Ino, uint64(st.Nlink)
			}
			depth := strings.Count(strings.TrimPrefix(path, rt.abs), string(filepath.Separator))
			if depth < len(stack) {
				stack = stack[:depth]
			}
			if fi.IsDir() && depth > 0 && len(stack) > 0 && dev != stack[len(stack)-1] {
				if !r.opt.CrossMounts {
					r.notEntered.Add(1)
					return false
				}
				if v, err := r.fsys.Statfs(path); err != nil || v.ReadOnly {
					r.notEntered.Add(1)
					r.errs.Note("mount", path, "not entered: its volume is mounted read-only")
					return false
				}
			}
			if fi.IsDir() {
				stack = append(stack, dev)
			}
			mode := fi.Mode()
			kind := ""
			switch {
			case mode.IsDir():
				kind = "dir"
			case mode.IsRegular():
				kind = "file"
				if nlink > 1 {
					k := [2]uint64{dev, ino}
					if seen[k] {
						return false // once per inode
					}
					seen[k] = true
				}
			case mode&fs.ModeSymlink != 0:
				kind = "link"
			default:
				return false
			}
			rt.entries.Add(1)
			r.walked.Add(1)
			r.current.Store(path)
			r.meter.Add(1, time.Now())
			r.entry(rt, path, fi, kind)
			if r.opt.AfterEntries > 0 && r.walked.Load() == int64(r.opt.AfterEntries) && r.opt.Pause != nil {
				r.opt.Pause()
			}
			return kind == "dir"
		})
	}
	r.finished.Store(true)
	if f := r.opt.BeforeReport; f != nil {
		f()
	}
	if r.watch != nil {
		defer r.watch.Close()
	}
	r.errs.Close()
	r.report()
	switch {
	case r.stop.Load():
		return exit.Stopped
	case r.errs.Count() > 0:
		return exit.Errors
	}
	return exit.OK
}

// entry does one entry: its names listed (after lstat shows it's still the
// entry the walk saw), and with --apply each record's name removed.
func (r *Run) entry(rt *root, path string, walked fs.FileInfo, kind string) {
	if path == rt.abs {
		// A ROOT may be a link to the folder meant: the folder's own
		// attributes, not the link's.
		if real, err := filepath.EvalSymlinks(path); err == nil {
			path = real
		}
	}
	now, err := r.fsys.Lstat(path)
	if err != nil || !os.SameFile(now, walked) || now.Mode().Type() != walked.Mode().Type() {
		r.errs.Log("changed", path, errors.New("it changed since the walk found it; skipped"))
		return
	}
	all, err := xattr.List(path)
	if err != nil {
		if !errors.Is(err, xattr.ErrNotSupported) {
			r.errs.Log("list", path, fmt.Errorf("its attribute names couldn't be listed: %s", why(err)))
		}
		return
	}
	var ours []string
	for _, n := range all {
		if strings.HasPrefix(n, Prefix) {
			ours = append(ours, n)
		}
	}
	if len(ours) == 0 {
		return
	}
	rt.withRecords.Add(1)
	switch kind {
	case "file":
		rt.files.Add(1)
	case "dir":
		rt.dirs.Add(1)
	case "link":
		rt.links.Add(1)
	}
	done := 0
	for _, n := range ours {
		if r.opt.Apply {
			if err := xattr.Remove(path, n); err != nil {
				r.failedAtt.Add(1)
				r.errs.Log("remove", path, fmt.Errorf("%s couldn't be removed: %s", n, why(err)))
				continue
			}
		}
		done++
		r.attrs.Add(1)
		r.byName[nameIndex(n)].Add(1)
	}
	if done > 0 {
		r.entriesTouched.Add(1)
	}
	if done < len(ours) {
		r.failedEntries.Add(1)
	}
}

func nameIndex(n string) int {
	short := strings.TrimPrefix(n, Prefix)
	for i, k := range names {
		if short == k {
			return i
		}
	}
	return len(names)
}

// Snapshot is the run as copy mode's full-screen display draws it: entries
// walked and their rate, the entry in hand, the disk, the counts so far.
func (r *Run) Snapshot() status.Snapshot {
	now := time.Now()
	s := status.Snapshot{Now: now, Start: r.start, Mode: "remove", Unit: "entries", Scanning: !r.finished.Load(),
		FilesDone: r.walked.Load(), Done: r.finished.Load(), Canceled: r.stop.Load()}
	if s.Done {
		s.FilesTotal = s.FilesDone
	}
	s.Rate, s.RateOK = r.meter.Rate(now)
	s.RateSettled = r.meter.Settled()
	s.Avg, _ = r.meter.Average(now)
	s.Peak = max(s.Rate, s.Avg)
	s.Idle = r.meter.Idle(now)
	if p, ok := r.current.Load().(string); ok && !s.Done {
		s.Active = []status.Active{{Show: p, Reading: true}}
		s.Reading = 1
	}
	if r.watch != nil {
		r.watch.Poll(now, false)
		s.Devices = []status.DeviceView{r.watch.View()}
	}
	var files, dirs, links int64
	for _, rt := range r.roots {
		files, dirs, links = files+rt.files.Load(), dirs+rt.dirs.Load(), links+rt.links.Load()
	}
	verb := "found (counting only; --apply removes)"
	if r.opt.Apply {
		verb = "removed"
	}
	s.Extra = []string{fmt.Sprintf("records on %s files, %s folders, %s links; %s attributes %s",
		ui.Count(files), ui.Count(dirs), ui.Count(links), ui.Count(r.attrs.Load()), verb)}
	if n := r.failedAtt.Load(); n > 0 {
		s.Extra = append(s.Extra, fmt.Sprintf("%s attributes couldn't be removed", ui.Count(n)))
	}
	s.Errors = r.errs.Count()
	s.ErrorFile, s.LastError = r.errs.Path(), r.errs.Last()
	return s
}

// report is the end, on the terminal only (7.8): the counts, each ROOT's
// path once, quoted, and no other path or name.
func (r *Run) report() {
	w := r.opt.Term
	if w == nil {
		return
	}
	say := func(format string, a ...interface{}) { fmt.Fprintf(w, format+"\n", a...) }
	if r.opt.Apply {
		say("remove-revfs-xattrs: removed %s user.qrux.revfs.* attributes from %s entries", ui.Count(r.attrs.Load()), ui.Count(r.entriesTouched.Load()))
	} else {
		say("remove-revfs-xattrs: counted only, nothing removed (add --apply to remove)")
	}
	for _, rt := range r.roots {
		say("  root %d %s: %s entries walked; records on %s files, %s folders, %s links", rt.n, ui.ShellQuote(rt.abs),
			ui.Count(rt.entries.Load()), ui.Count(rt.files.Load()), ui.Count(rt.dirs.Load()), ui.Count(rt.links.Load()))
	}
	if !r.opt.Apply {
		say("  would remove %s attributes from %s entries", ui.Count(r.attrs.Load()), ui.Count(r.entriesTouched.Load()))
	}
	var parts []string
	for i, n := range names {
		parts = append(parts, fmt.Sprintf("%s %s", n, ui.Count(r.byName[i].Load())))
	}
	say("  by name: %s", strings.Join(parts[:5], "  "))
	say("           %s  other names %s", strings.Join(parts[5:], "  "), ui.Count(r.byName[len(names)].Load()))
	if n := r.notEntered.Load(); n > 0 {
		say("  mount points not entered: %s", ui.Count(n))
	}
	if r.failedAtt.Load() > 0 {
		say("  failed: %s, %s kept (see %s)", plural(r.failedEntries.Load(), "entry", "entries"), plural(r.failedAtt.Load(), "attribute", "attributes"), ui.ShellQuote(r.errPath))
	} else if n := r.errs.Count(); n > 0 {
		say("  %s: see %s", plural(n, "error", "errors"), ui.ShellQuote(r.errPath))
	}
	if r.stop.Load() {
		say("  stopped (Ctrl-C) after the entry in hand; what was removed stays removed; rerun to finish")
	}
}

func plural(n int64, one, many string) string {
	if n == 1 {
		return "1 " + one
	}
	return ui.Count(n) + " " + many
}
