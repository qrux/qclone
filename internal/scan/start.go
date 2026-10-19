package scan

import (
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"syscall"

	"qclone/internal/devstat"
	"qclone/internal/errlog"
	"qclone/internal/exit"
	"qclone/internal/plan"
	"qclone/internal/sim"
	"qclone/internal/sysmem"
	"qclone/internal/ui"
)

// The hold's floor and ceiling, and what the budget must leave beside it
// (5.7.3, 5.13.7).
const (
	holdFloor = 1 << 30
	holdCeil  = 4 << 30
	minBeside = 256 << 20
)

// holdFor is H for budget b: a quarter of it, between 1 and 4 GiB.
func holdFor(b int64) int64 { return min(holdCeil, max(holdFloor, b/4)) }

// why is an error's reason, without a path.
func why(err error) string {
	var pe *fs.PathError
	if errors.As(err, &pe) {
		return pe.Err.Error()
	}
	var le *os.LinkError
	if errors.As(err, &le) {
		return le.Err.Error()
	}
	return err.Error()
}

// rootsWord is "root 2" or "roots 1 and 3" or "roots 1, 2 and 4".
func rootsWord(ns []int) string {
	if len(ns) == 1 {
		return fmt.Sprintf("root %d", ns[0])
	}
	var parts []string
	for _, n := range ns[:len(ns)-1] {
		parts = append(parts, fmt.Sprint(n))
	}
	return fmt.Sprintf("roots %s and %d", strings.Join(parts, ", "), ns[len(ns)-1])
}

// Prepare checks everything a scan needs before it reads anything, and
// creates its named outputs. A refusal (an *exit.Refusal) has changed
// nothing and created nothing (5.1.8, 5.20).
func Prepare(opt Options) (*Scan, error) {
	s := &Scan{opt: opt, fsys: opt.FS, verb: "scan", byInode: map[[2]uint64]*fileRec{}, exts: map[string]int32{}}
	if s.fsys == nil {
		s.fsys = OS{}
	}
	flag := "--scan"
	if opt.Mode == Study {
		s.verb, flag = "study", "--mask-study"
	}
	if len(opt.Roots) == 0 {
		return nil, exit.New(exit.Usage, "%s needs at least one folder", flag)
	}
	if r := s.checkRoots(); r != nil {
		return nil, r
	}
	if r := s.checkOutputs(); r != nil {
		return nil, r
	}
	if r := s.checkAtime(); r != nil {
		return nil, r
	}
	if r := s.groupDisks(); r != nil {
		return nil, r
	}
	if r := s.createOutputs(); r != nil {
		return nil, r
	}
	s.ready()
	return s, nil
}

// named adds the terminal-only line naming root n.
func (s *Scan) named(r *exit.Refusal, ns ...int) *exit.Refusal {
	for _, n := range ns {
		r.Name(fmt.Sprintf("root %d", n), ui.ShellQuote(s.opt.Roots[n-1]))
	}
	return r
}

// rootInfo is each ROOT's own stat (followed: a ROOT may be a link to the
// folder meant), for the identity checks.
func (s *Scan) rootInfo(r *root) fs.FileInfo {
	fi, _ := s.fsys.Stat(r.arg)
	return fi
}

// checkRoots: each ROOT is a folder that opens (else 15), and none is inside
// another (14), compared by identity (5.1.2-3).
func (s *Scan) checkRoots() *exit.Refusal {
	infos := make([]fs.FileInfo, len(s.opt.Roots))
	for i, arg := range s.opt.Roots {
		n := i + 1
		if arg == "" {
			return exit.New(exit.Usage, "root %d is empty", n)
		}
		fi, err := s.fsys.Stat(arg)
		switch {
		case errors.Is(err, fs.ErrNotExist):
			return s.named(exit.New(exit.NotDir, "root %d doesn't exist", n), n)
		case err != nil:
			return s.named(exit.New(exit.NotDir, "root %d can't be opened: %s", n, why(err)), n)
		case !fi.IsDir():
			return s.named(exit.New(exit.NotDir, "root %d isn't a folder", n), n)
		}
		d, err := s.fsys.OpenDir(strings.TrimSuffix(arg, "/") + "/.")
		if err != nil {
			return s.named(exit.New(exit.NotDir, "root %d can't be opened: %s", n, why(err)), n)
		}
		d.Close()
		abs, err := filepath.Abs(arg)
		if err != nil {
			return s.named(exit.New(exit.NotDir, "root %d can't be opened: %s", n, why(err)), n)
		}
		infos[i] = fi
		s.roots = append(s.roots, &root{n: n, arg: arg, abs: abs, dev: metaOf(fi).dev})
	}
	for i, a := range s.roots {
		for j := range s.roots {
			if i != j && plan.Under(a.abs, infos[j]) {
				return s.named(exit.New(exit.Nested, "root %d is inside root %d", a.n, j+1), a.n, j+1)
			}
		}
	}
	return nil
}

// inside is the first ROOT whose tree holds dir (a real folder), or 0.
func (s *Scan) inside(dir string) int {
	for _, r := range s.roots {
		if fi := s.rootInfo(r); fi != nil && plan.Under(dir, fi) {
			return r.n
		}
	}
	return 0
}

// checkOutputs refuses any output inside a scanned tree (11), an output that
// already exists (12; the dup log and the mask-stats file), and one whose
// folder is missing (13) (5.4).
func (s *Scan) checkOutputs() *exit.Refusal {
	type out struct {
		flag, path string
		mustBeNew  bool
	}
	var outs []out
	if s.opt.DupLog != "" {
		outs = append(outs, out{"--duplog", s.opt.DupLog, true})
	}
	if s.opt.MaskStats != "" {
		outs = append(outs, out{"--create-fastcdc-mask-stats", s.opt.MaskStats, true})
	}
	if s.opt.Errors != "" {
		outs = append(outs, out{"--errors", s.opt.Errors, false})
		s.errPath = s.opt.Errors
	} else {
		s.errPath = errlog.DefaultPath(s.opt.Started)
		cwd, err := os.Getwd()
		if err == nil {
			if n := s.inside(cwd); n > 0 {
				return s.named(exit.New(exit.Inside, "the error file would be made in this folder, which is inside root %d; pass --errors with a file outside every scanned folder, or run qclone from elsewhere", n), n)
			}
		}
	}
	for _, o := range outs {
		if r := s.checkOutput(o.flag, o.path, o.mustBeNew); r != nil {
			return r
		}
	}
	return nil
}

func (s *Scan) checkOutput(flag, path string, mustBeNew bool) *exit.Refusal {
	parent := filepath.Dir(path)
	pfi, err := os.Stat(parent)
	if err != nil || !pfi.IsDir() {
		return exit.New(exit.Create, "%s's folder doesn't exist", flag)
	}
	if n := s.inside(parent); n > 0 {
		return s.named(exit.New(exit.Inside, "%s would be inside root %d; put it outside every scanned folder", flag, n), n)
	}
	if _, err := os.Lstat(path); err == nil {
		if mustBeNew {
			return exit.New(exit.Exists, "%s names a file that already exists; qclone never overwrites one", flag)
		}
		// An existing error file: followed too, so a link into a tree is refused.
		if real, err := filepath.EvalSymlinks(path); err == nil {
			if n := s.inside(filepath.Dir(real)); n > 0 {
				return s.named(exit.New(exit.Inside, "%s would be inside root %d; put it outside every scanned folder", flag, n), n)
			}
		}
	}
	return nil
}

// checkAtime refuses a ROOT on a volume that isn't mounted noatime or
// read-only (10), unless --ignore-noatime (5.3).
func (s *Scan) checkAtime() *exit.Refusal {
	byMount := map[string][]int{}
	var mounts []string
	for _, r := range s.roots {
		v, err := s.fsys.Statfs(r.arg)
		if err != nil {
			return s.named(exit.New(exit.NotDir, "root %d's volume can't be looked at: %s", r.n, why(err)), r.n)
		}
		r.vol = v
		r.fsCanClone = v.CanClone
		switch {
		case v.NoAtime:
			r.atime = "noatime"
		case v.ReadOnly:
			r.atime = "read-only"
		case s.opt.IgnoreNoatime:
			r.atime = "ignored"
		default:
			if _, ok := byMount[v.MountPoint]; !ok {
				mounts = append(mounts, v.MountPoint)
			}
			byMount[v.MountPoint] = append(byMount[v.MountPoint], r.n)
		}
	}
	if len(mounts) == 0 {
		return nil
	}
	var lines []string
	var named []int
	for _, m := range mounts {
		ns := byMount[m]
		named = append(named, ns...)
		lines = append(lines,
			fmt.Sprintf("qclone: %s's volume is mounted without noatime, so reading it would change access times.", rootsWord(ns)),
			"qclone: to keep them, remount it noatime (qclone never does this itself):",
			"    "+remountCommand(ui.ShellQuote(m)),
		)
	}
	lines = append(lines, fmt.Sprintf("qclone: or pass --ignore-noatime to %s it anyway; access times may then change.", s.verb))
	sort.Ints(named)
	return s.named(exit.Block(exit.NoAtime, lines...), named...)
}

// groupDisks finds each ROOT's disk and profile, groups ROOTs by disk (5.6),
// and settles the memory budget and the SSD hold (5.7.3, 5.13.7; 17).
func (s *Scan) groupDisks() *exit.Refusal {
	byName := map[string]*group{}
	bySim := map[sim.Drive]*group{}
	var unknown *group
	for i, r := range s.roots {
		var g *group
		if d := s.opt.Sim[i]; d != nil {
			// A simulated disk is its own disk, whatever it's called.
			if g = bySim[d]; g == nil {
				g = &group{name: d.Info().Name, src: d, drive: d}
				g.hdd = d.Info().Medium == "Rotational"
				bySim[d] = g
				s.groups = append(s.groups, g)
			}
		} else if src, err := devstat.ForPath(r.abs); err == nil {
			name := src.Info().Name
			if g = byName[name]; g == nil {
				g = &group{name: name, src: src, hdd: src.Info().Medium == "Rotational"}
				byName[name] = g
				s.groups = append(s.groups, g)
			} else {
				src.Close()
			}
		} else {
			if unknown == nil {
				unknown = &group{name: "unknown"}
				s.groups = append(s.groups, unknown)
			}
			g = unknown
		}
		g.how = "disk"
		if m := s.opt.MediumSrc; m != "" {
			g.hdd, g.how = m == "hdd", "flag"
		}
		g.roots = append(g.roots, r)
		r.group = g
	}
	anySSD := false
	for i, g := range s.groups {
		g.n = i + 1
		anySSD = anySSD || !g.hdd
	}
	s.budget = s.opt.Buffer
	if s.budget <= 0 {
		s.budget = sysmem.HalfAvailable() // Q, October 19th: not copy mode's default, which counts free memory
	}
	if s.budget <= 0 {
		s.budget = 1 << 30
	}
	if anySSD {
		s.hold = holdFor(s.budget)
		if h := s.opt.Hooks; h != nil && h.Hold > 0 {
			s.hold = h.Hold
		}
		if s.budget-s.hold < minBeside {
			s.closeDisks()
			return exit.New(exit.Hold, "--buffer leaves no room for the SSD hold (1 GiB at least); give 1.25G or more")
		}
	}
	return nil
}

func (s *Scan) closeDisks() {
	for _, g := range s.groups {
		if g.src != nil && g.drive == nil {
			g.src.Close()
		}
	}
}

// output is a file the user named.
type output struct {
	path string
	f    *os.File
}

// createOutput is the one way the scan opens anything for writing (5.2.9):
// it checks the path against every scanned tree again, right before it
// opens it, and creates it exclusively, never through a symlink, mode 0600.
// The scan never removes a file, its own outputs included.
func (s *Scan) createOutput(path string) (*os.File, error) {
	parent := filepath.Dir(path)
	if n := s.inside(parent); n > 0 {
		return nil, fmt.Errorf("it would be inside root %d", n)
	}
	if real, err := filepath.EvalSymlinks(parent); err == nil {
		if n := s.inside(real); n > 0 {
			return nil, fmt.Errorf("it would be inside root %d", n)
		}
	}
	return os.OpenFile(path, os.O_WRONLY|os.O_CREATE|os.O_EXCL|syscall.O_NOFOLLOW|syscall.O_CLOEXEC, 0o600)
}

// createOutputs creates the dup log and the mask-stats file now, before
// anything is read, so a scan of hours can't find at the end that it can't
// write them (5.4.4); they stay empty until the scan ends or stops. The
// error file is made at the first error, through createOutput too.
func (s *Scan) createOutputs() *exit.Refusal {
	for _, o := range []struct {
		flag, path string
		dst        **output
	}{{"--duplog", s.opt.DupLog, &s.duplog}, {"--create-fastcdc-mask-stats", s.opt.MaskStats, &s.stats}} {
		if o.path == "" {
			continue
		}
		f, err := s.createOutput(o.path)
		if err != nil {
			s.closeOutputs()
			s.closeDisks()
			return exit.New(exit.Create, "%s can't be created: %s", o.flag, why(err))
		}
		*o.dst = &output{path: o.path, f: f}
	}
	s.errs = newErrLog(s, s.errPath)
	return nil
}

func (s *Scan) closeOutputs() {
	for _, o := range []*output{s.duplog, s.stats} {
		if o != nil && o.f != nil {
			o.f.Close()
			o.f = nil
		}
	}
}
