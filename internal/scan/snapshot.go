package scan

import (
	"fmt"
	"path/filepath"
	"strings"
	"time"

	"qclone/internal/rate"
	"qclone/internal/status"
	"qclone/internal/ui"
)

// counted adds n bytes just read of r's file to the meters.
func (s *Scan) counted(g *group, r *reading, n int) {
	now := time.Now()
	g.bytesRead.Add(int64(n))
	s.c.bytesRead.Add(int64(n))
	g.meter.Add(int64(n), now)
	s.meter.Add(int64(n), now)
	r.read.Add(int64(n))
	if r.meter != nil {
		r.meter.Add(int64(n), now)
	}
}

func (s *Scan) activeAdd(r *reading) {
	r.started = time.Now()
	r.meter = rate.New(r.started)
	s.activeMu.Lock()
	s.active[r] = struct{}{}
	s.activeMu.Unlock()
}

func (s *Scan) activeDel(r *reading) {
	s.activeMu.Lock()
	delete(s.active, r)
	s.activeMu.Unlock()
}

// show is how the display names a file: its ROOT's last folder, then the
// path under it (the terminal may show anything, Q's decision A).
func (s *Scan) show(f *fileRec) string {
	p := s.pathOf(f.open)
	if rel, err := filepath.Rel(f.root.abs, p); err == nil {
		return filepath.Join(filepath.Base(f.root.abs), rel)
	}
	return p
}

// Snapshot is the scan as copy mode's full-screen display draws it: totals,
// the rate, the files being read, the dispatcher's lanes and tuners (an
// SSD's), the disks, and the scan's own figures.
func (s *Scan) Snapshot() status.Snapshot {
	now := time.Now()
	mode := map[Mode]string{Full: "scan", FilesOnly: "files-only", Study: "study"}[s.opt.Mode]
	sn := status.Snapshot{Now: now, Start: s.started, Mode: mode, Scanning: !s.allWalked()}
	var uniq int64
	if s.opt.Mode == FilesOnly && s.walkDone.Load() {
		for i := 0; i < s.ft.len(); i++ {
			if s.ft.get(uint32(i)).state.Load() == stUnique {
				uniq++
			}
		}
	}
	sn.FilesTotal = s.c.inodes.Load()
	sn.FilesDone = s.c.applied.Load()
	sn.FilesSkipped = uniq
	sn.FilesFailed = s.c.unreadable.Load() + s.c.changed.Load()
	sn.BytesTotal = s.c.bytesFound.Load() - s.c.bytesSkipped.Load()
	sn.BytesDone = s.c.bytesRead.Load()
	sn.BytesSkipped = s.c.bytesSkipped.Load()
	sn.Rate, sn.RateOK = s.meter.Rate(now)
	sn.RateSettled = s.meter.Settled()
	sn.Avg, _ = s.meter.Average(now)
	sn.Peak = max(s.peak.Get(), sn.Rate, sn.Avg)
	sn.Idle = s.meter.Idle(now)
	sn.Done = s.finished.Load()
	sn.Canceled = s.stopped() != ""
	sn.Errors = s.errs.Count()
	sn.ErrorFile, sn.LastError = s.errs.Path(), s.errs.Last()
	// The first SSD's dispatcher: its lanes and tuners.
	var ssd *group
	hdd := false
	for _, g := range s.groups {
		if g.d != nil && ssd == nil {
			ssd = g
		}
		hdd = hdd || g.hdd
		if g.watch != nil {
			sn.Devices = append(sn.Devices, g.watch.View())
		}
		if p := g.problemNow(); p != "" && sn.SrcProblem == "" {
			sn.SrcProblem = p
		}
	}
	if ssd != nil {
		ds := ssd.d.Stats(now)
		sn.Tuner, sn.SlowTuner = ds.Tuner, ds.SlowTuner
		sn.Queue, sn.QueueHow, sn.SlowLane = ds.Queue, ds.QueueHow, ds.SlowLane
		sn.InFly, sn.InSlow, sn.InTry, sn.InProbe = ds.InFly, ds.InSlow, ds.InTry, ds.InProbe
		sn.Reserve, sn.Filling, sn.Probed, sn.ProbedFresh = ds.Reserve, ds.Filling, ds.Probed, ds.ProbedFresh
		sn.Sweep, sn.SweepDone, sn.SweepOf, sn.ChunkHow = ds.Sweep, ds.SweepDone, ds.SweepOf, ds.ChunkHow
		sn.Reading, sn.Stuck, sn.PeakStuck = ds.Reading, ds.Stuck, ds.PeakStuck
		sn.Quarantined, sn.Chunk = ds.Quarantined, ds.Chunk
	} else if hdd {
		sn.Phase = "disk order"
		for _, g := range s.groups {
			if g.deferred.Load() > 0 && g.walked.Load() {
				sn.Phase = "disk order, then the deferred files"
			}
		}
	}
	s.activeMu.Lock()
	for r := range s.active {
		a := status.Active{Show: s.show(r.f), Size: r.f.m.size, Done: r.read.Load(), Age: now.Sub(r.started)}
		if r.meter != nil {
			a.Rate, a.RateOK = r.meter.Rate(now)
		}
		r.mu.Lock()
		a.Reading = r.inflight > 0
		r.mu.Unlock()
		if dp := r.f.dp; dp != nil {
			a.Reading = dp.Reading()
			a.Quarantined, a.Recovered, a.SlowLane = dp.Quarantined(), dp.Recovered(), dp.InSlowLane()
		}
		if ssd == nil {
			sn.Reading += btoi(a.Reading)
		}
		sn.Active = append(sn.Active, a)
	}
	s.activeMu.Unlock()
	sn.Extra = s.extraLines()
	return sn
}

func btoi(b bool) int {
	if b {
		return 1
	}
	return 0
}

// extraLines are the scan's own figures, under the totals.
func (s *Scan) extraLines() []string {
	var out []string
	mem := fmt.Sprintf("memory %s of %s", ui.Bytes(s.memNow()), ui.Bytes(s.budget-s.hold))
	if s.hold > 0 {
		mem += fmt.Sprintf("; hold %s of %s", ui.Bytes(s.held.Load()), ui.Bytes(s.hold))
	}
	switch s.opt.Mode {
	case Full:
		out = append(out, fmt.Sprintf("%s chunks, %s distinct; %s", ui.Count(s.c.chunks.Load()), ui.Count(s.idx.distinct.Load()), mem))
	case Study:
		out = append(out, fmt.Sprintf("%d mask candidates over every byte; %s", len(s.study), mem))
	default:
		out = append(out, mem)
	}
	for _, g := range s.groups {
		if !g.hdd {
			continue
		}
		l := fmt.Sprintf("disk %d (hdd): %s stalls, %s files deferred, %s in more than one extent",
			g.n, ui.Count(g.stalls.Load()), ui.Count(g.deferred.Load()), ui.Count(g.fragmented.Load()))
		if g.sweeping.Load() && s.opt.Mode == Full {
			b := g.bytesFound.Load()
			l += fmt.Sprintf("; index estimate %s-%s for %s", ui.Bytes(b/74_800*48), ui.Bytes(b/16_384*48), ui.Bytes(b))
		}
		out = append(out, l)
	}
	if r := s.stopped(); r != "" {
		out = append(out, strings.Replace("stopping ("+r+"): what was counted will be written, marked partial", "(interrupt)", "(Ctrl-C)", 1))
	}
	return out
}
