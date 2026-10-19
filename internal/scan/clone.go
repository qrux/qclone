package scan

import (
	"runtime"
	"sort"
	"sync"

	"qclone/internal/extent"
)

// cloneCheck finds, on file systems that can clone, the bytes of each
// involved file whose physical blocks back a file earlier in canonical-key
// order (5.10.8-12). It runs after every read has finished and before
// anything is reported. Elsewhere nothing is looked up, and every file's
// shared bytes are 0, known.
func (s *Scan) cloneCheck(all []*content) {
	for _, r := range s.roots {
		if r.fsCanClone {
			r.cloneCheck = "done"
		} else {
			r.cloneCheck = "skipped"
		}
	}
	byDev := map[uint64][]*fileRec{}
	for _, c := range all {
		inodes := len(c.files)
		for _, f := range c.files {
			if !f.clone {
				continue
			}
			involved := f.involved.Load()
			if s.opt.Mode == FilesOnly {
				involved = inodes > 1
			}
			if involved {
				byDev[f.m.dev] = append(byDev[f.m.dev], f)
			}
		}
	}
	// Per device: devices on different disk groups at the same time, one
	// file at a time within a group (the lookups), then the sweep.
	byGroup := map[*group][]uint64{}
	for dev, fs := range byDev {
		byGroup[fs[0].group] = append(byGroup[fs[0].group], dev)
	}
	var wg sync.WaitGroup
	for _, devs := range byGroup {
		wg.Add(1)
		go func(devs []uint64) {
			defer wg.Done()
			sort.Slice(devs, func(i, j int) bool { return devs[i] < devs[j] })
			for _, dev := range devs {
				s.cloneDevice(byDev[dev])
			}
		}(devs)
	}
	wg.Wait()
}

// physical is one extent of an involved file, for the sweep.
type physical struct {
	start, end int64 // on the device
	logical    int64 // where it starts in the file
	f          *fileRec
	sharedTo   []span // the logical ranges of it found shared
}

const physicalBytes = 80

// cloneDevice is the check on one device. Each involved file's extents are
// looked up, in canonical-key order; then, physically, every stretch of the
// device is owned by the earliest file that uses it, and every later file
// that uses it shares it. A file whose extents can't be read, or that
// changed since it was read, is "unknown": it shares nothing (so all it
// duplicates counts as wasted) and owns nothing.
func (s *Scan) cloneDevice(files []*fileRec) {
	sort.Slice(files, func(i, j int) bool { return files[i].key < files[j].key })
	var ps []*physical
	for _, f := range files {
		es, ok := s.extentsFor(f)
		if !ok {
			f.unknown = true
			continue
		}
		for _, e := range es {
			if runtime.GOOS == "linux" && e.Flags&extent.FlagShared == 0 {
				continue // this file's alone: nothing can overlap it
			}
			ps = append(ps, &physical{start: e.Physical, end: e.End(), logical: e.Logical, f: f})
		}
	}
	s.setBytes.Store(int64(len(ps)) * physicalBytes)
	defer s.setBytes.Store(0)
	sweep(ps)
	shared := map[*fileRec][]span{}
	for _, p := range ps {
		shared[p.f] = append(shared[p.f], p.sharedTo...)
	}
	for _, f := range files {
		if f.unknown {
			continue
		}
		sr := mergeRuns(shared[f])
		var n int64
		for _, r := range sr {
			n += r.n
		}
		f.shared = n
		f.sharedDup = overlap(sr, mergeRuns(f.runs))
	}
}

// sweep marks, on each extent, the parts used by an extent of a file with a
// smaller canonical key: the device's stretches are visited in order, each
// with the extents over it, and each stretch belongs to the smallest key
// over it.
func sweep(ps []*physical) {
	type event struct {
		at   int64
		p    *physical
		open bool
	}
	ev := make([]event, 0, 2*len(ps))
	for _, p := range ps {
		if p.end > p.start {
			ev = append(ev, event{p.start, p, true}, event{p.end, p, false})
		}
	}
	sort.Slice(ev, func(i, j int) bool {
		if ev[i].at != ev[j].at {
			return ev[i].at < ev[j].at
		}
		return !ev[i].open && ev[j].open // close before open at the same point
	})
	active := map[*physical]bool{}
	for i := 0; i < len(ev); {
		at := ev[i].at
		for i < len(ev) && ev[i].at == at {
			if ev[i].open {
				active[ev[i].p] = true
			} else {
				delete(active, ev[i].p)
			}
			i++
		}
		if i == len(ev) || len(active) < 2 {
			continue
		}
		end := ev[i].at
		var min uint64 = ^uint64(0)
		for p := range active {
			if p.f.key < min {
				min = p.f.key
			}
		}
		for p := range active {
			if p.f.key > min {
				off := p.logical + at - p.start
				if n := len(p.sharedTo); n > 0 && p.sharedTo[n-1].off+p.sharedTo[n-1].n == off {
					p.sharedTo[n-1].n += end - at
				} else {
					p.sharedTo = append(p.sharedTo, span{off, end - at})
				}
			}
		}
	}
}

// overlap is the total length of the intersection of two sorted, merged
// range lists.
func overlap(a, b []span) int64 {
	var n int64
	for i, j := 0, 0; i < len(a) && j < len(b); {
		lo := max(a[i].off, b[j].off)
		hi := min(a[i].off+a[i].n, b[j].off+b[j].n)
		if hi > lo {
			n += hi - lo
		}
		if a[i].off+a[i].n < b[j].off+b[j].n {
			i++
		} else {
			j++
		}
	}
	return n
}

// extentsFor is f's extents for the clone check: a spinning disk's from the
// walk; otherwise looked up again on a descriptor opened as for reading,
// which must show the file as it was read, without asking the kernel to
// flush anything (extent.Map with sync false). ok is false when they can't
// be seen (5.10.12).
func (s *Scan) extentsFor(f *fileRec) ([]extent.Extent, bool) {
	if f.extents != nil {
		return f.extents, true
	}
	if m, ok := f.group.drive.(interface {
		Extents(string, int64) []extent.Extent
	}); ok && f.group.hdd {
		return m.Extents(s.pathOf(f.open), f.m.size), true
	}
	if s.opt.Hooks != nil && s.opt.Hooks.NoMap != nil && s.opt.Hooks.NoMap(s.pathOf(f.open)) {
		return nil, false
	}
	fh, err := s.openRead(f)
	if err != nil {
		return nil, false
	}
	defer fh.Close()
	if !afterRead(fh, f) {
		return nil, false
	}
	es, err := extent.Map(fh, f.m.size, false)
	if err != nil {
		return nil, false
	}
	for _, e := range es {
		if e.Flags&(extent.FlagUnknown|extent.FlagDelalloc|extent.FlagEncoded|extent.FlagDataInline) != 0 {
			return nil, false
		}
	}
	return es, true
}
