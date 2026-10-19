package scan

import (
	"sort"
	"strings"
)

// content is one distinct file content: its files (inodes) in canonical-key
// order, file 0 the original (5.11.5).
type content struct {
	size   int64
	files  []*fileRec
	paths  int   // copies: every name counts
	wasted int64 // by whole copies
	first  string
}

// row is one row of a table (5.11): paths, their total size, and the two
// wasted columns.
type row struct {
	name                      string
	files, bytes, wastedFiles int64
	wastedChunks              int64
}

// report is everything the summary and the dup log's footer say, computed
// once, after the reads have stopped.
type report struct {
	complete   bool
	stoppedBy  string
	walked     bool
	contents   []*content
	ext, size  []row
	totals     totals
	chunks     *chunkTotals // nil in files-only
	top        []*content   // the ten that waste the most, by whole copies
	cloneUnkB  int64        // bytes the unknown-clone files count as wasted
	fileWaste  map[*fileRec]int64
	chunkWaste map[*fileRec]int64
	pathsOf    map[*fileRec][]int32 // with --duplog
	originalOf map[*fileRec]int     // a file's number in its content (0: the original)
}

// totals are the footer's totals (5.15.5).
type totals struct {
	Paths, Inodes, Contents, Groups, ExtraCopies, Bytes, WastedFiles int64
	LinkPaths, Clones, EditedClones, CloneBytes, CloneUnknown        int64
	CloneBytesWhole, CloneBytesEdited                                int64
	RecordsFiles, RecordsDirs, RecordsLinks, EmptyPaths              int64
	NotReadDataless, Unreadable, Changed, Errors, BytesRead          int64
	BytesSkipped, NotReached, NotReachedBytes                        int64
}

// chunkTotals are the footer's chunk figures (5.9).
type chunkTotals struct {
	Chunks, Distinct, Bytes, DistinctBytes, WastedChunks, SharedDupBytes int64
	RevfsObjects, RevfsObjectBytes, RevfsOnDisk4K                        int64
}

// included: f's content is known, so it's in an entry.
func (s *Scan) included(f *fileRec, walked bool) bool {
	switch f.state.Load() {
	case stDone:
		return true
	case stUnique:
		return walked
	}
	return false
}

// buildReport groups the files into contents and counts everything.
func (s *Scan) buildReport() *report {
	stop := s.stopped()
	rep := &report{complete: stop == "", stoppedBy: stop, walked: s.walkDone.Load(),
		fileWaste: map[*fileRec]int64{}, chunkWaste: map[*fileRec]int64{}, originalOf: map[*fileRec]int{}}
	type ckey struct {
		size int64
		cid  [16]byte
	}
	byKey := map[ckey]*content{}
	var all []*content
	n := s.ft.len()
	for i := 0; i < n; i++ {
		f := s.ft.get(uint32(i))
		if !s.included(f, rep.walked) {
			if st := f.state.Load(); st == stFound || (st == stUnique && !rep.walked) {
				rep.totals.NotReached++
				rep.totals.NotReachedBytes += f.m.size
			}
			continue
		}
		var c *content
		if f.state.Load() == stUnique {
			c = &content{size: f.m.size}
			all = append(all, c)
		} else {
			k := ckey{f.m.size, f.cid}
			if c = byKey[k]; c == nil {
				c = &content{size: f.m.size}
				byKey[k] = c
				all = append(all, c)
			}
		}
		c.files = append(c.files, f)
	}
	for _, c := range all {
		sort.Slice(c.files, func(i, j int) bool { return c.files[i].key < c.files[j].key })
		for i, f := range c.files {
			rep.originalOf[f] = i
		}
	}
	if rep.complete {
		s.cloneCheck(all)
	} else {
		for _, r := range s.roots {
			if r.fsCanClone {
				r.cloneCheck = "not-run"
			} else {
				r.cloneCheck = "skipped"
			}
		}
	}
	t := &rep.totals
	extRows := map[int32]*row{}
	sizeRows := make([]row, len(bucketNames))
	for i := range sizeRows {
		sizeRows[i].name = bucketNames[i]
	}
	var chunkWasteAll, sharedDupAll int64
	for _, c := range all {
		for i, f := range c.files {
			if !rep.complete && f.clone && i > 0 {
				f.unknown, f.shared = true, 0 // no clone check in a partial log (5.15.12)
			}
			if f.unknown {
				t.CloneUnknown++
			}
			waste := int64(0)
			if i > 0 {
				waste = f.m.size
				if !f.unknown {
					waste -= f.shared
				}
			}
			rep.fileWaste[f] = waste
			c.wasted += waste
			if f.m.size > 0 && !f.unknown {
				switch {
				case f.shared == f.m.size:
					t.Clones++
					t.CloneBytesWhole += f.shared
				case f.shared > 0:
					t.EditedClones++
					t.CloneBytesEdited += f.shared
				}
				t.CloneBytes += f.shared
			}
			if s.opt.Mode == Full {
				cw := f.dupBytes.Load()
				if !f.unknown {
					cw -= f.sharedDup
					sharedDupAll += f.sharedDup
				}
				cw = max(cw, 0)
				rep.chunkWaste[f] = cw
				chunkWasteAll += cw
				if f.unknown {
					rep.cloneUnkB += cw
				}
			} else if f.unknown {
				rep.cloneUnkB += waste
			}
		}
	}
	if s.duplog != nil {
		rep.pathsOf = map[*fileRec][]int32{}
	}
	contentOf := map[*fileRec]*content{}
	for _, c := range all {
		for _, f := range c.files {
			contentOf[f] = c
		}
	}
	s.pathsMu.Lock()
	for i := range s.paths {
		p := &s.paths[i]
		f := p.file
		c := contentOf[f]
		if c == nil {
			continue
		}
		c.paths++
		t.Paths++
		t.Bytes += f.m.size
		if f.m.size == 0 {
			t.EmptyPaths++
		}
		pw := int64(0)
		if int32(i) == f.min {
			pw = rep.fileWaste[f]
		} else {
			t.LinkPaths++
		}
		t.WastedFiles += pw
		er := extRows[p.ext]
		if er == nil {
			er = &row{name: s.extNames[p.ext]}
			extRows[p.ext] = er
		}
		sr := &sizeRows[bucketOf(f.m.size)]
		er.files++
		er.bytes += f.m.size
		er.wastedFiles += pw
		sr.files++
		sr.bytes += f.m.size
		sr.wastedFiles += pw
		if int32(i) == f.min && s.opt.Mode == Full {
			er.wastedChunks += rep.chunkWaste[f]
			sr.wastedChunks += rep.chunkWaste[f]
		}
		if rep.pathsOf != nil {
			rep.pathsOf[f] = append(rep.pathsOf[f], int32(i))
		}
	}
	s.pathsMu.Unlock()
	for _, c := range all {
		t.Inodes += int64(len(c.files))
		t.Contents++
		if c.paths > 1 {
			t.Groups++
			t.ExtraCopies += int64(c.paths - 1)
		}
		first := ""
		for _, f := range c.files {
			if p := s.pathOf(f.min); first == "" || p < first {
				first = p
			}
		}
		c.first = first
	}
	full := s.opt.Mode == Full
	for _, r := range extRows {
		rep.ext = append(rep.ext, *r)
	}
	for _, r := range sizeRows {
		if r.files > 0 {
			rep.size = append(rep.size, r)
		}
	}
	sortRows(rep.ext, full)
	sortRows(rep.size, full)
	sort.Slice(all, func(i, j int) bool {
		a, b := all[i], all[j]
		if a.paths != b.paths {
			return a.paths > b.paths
		}
		if a.size != b.size {
			return a.size > b.size
		}
		return a.first < b.first
	})
	rep.contents = all
	var dups []*content
	for _, c := range all {
		if c.paths > 1 {
			dups = append(dups, c)
		}
	}
	sort.SliceStable(dups, func(i, j int) bool {
		a, b := dups[i], dups[j]
		if a.wasted != b.wasted {
			return a.wasted > b.wasted
		}
		if a.paths != b.paths {
			return a.paths > b.paths
		}
		return a.first < b.first
	})
	if len(dups) > 10 {
		dups = dups[:10]
	}
	rep.top = dups
	t.RecordsFiles, t.RecordsDirs, t.RecordsLinks = s.c.recordFiles.Load(), s.c.recordDirs.Load(), s.c.recordLinks.Load()
	t.NotReadDataless, t.Unreadable, t.Changed = s.c.dataless.Load(), s.c.unreadable.Load(), s.c.changed.Load()
	t.Errors = s.errs.Count()
	t.BytesRead, t.BytesSkipped = s.c.bytesRead.Load(), s.c.bytesSkipped.Load()
	if full {
		ct := &chunkTotals{Chunks: s.c.chunks.Load(), Bytes: s.c.chunkBytes.Load(), WastedChunks: chunkWasteAll, SharedDupBytes: sharedDupAll}
		s.idx.each(func(e *entry) {
			ct.Distinct++
			ct.DistinctBytes += int64(e.n)
			ct.RevfsOnDisk4K += (int64(e.n) + frameOverhead + 4095) / 4096 * 4096
		})
		ct.RevfsObjects = ct.Distinct
		ct.RevfsObjectBytes = ct.DistinctBytes + frameOverhead*ct.Distinct
		rep.chunks = ct
	}
	return rep
}

// frameOverhead is RevFS's per-chunk frame: a 12-byte nonce and a 16-byte
// AES-256-GCM tag (RV_FRAME_OVERHEAD, 5.9.2).
const frameOverhead = 28

// sortRows: by wasted space, biggest first (in a full scan the chunk column,
// then the whole-copy column; in files-only the whole-copy column), then by
// files, then by name, byte by byte (5.11.10).
func sortRows(rs []row, full bool) {
	sort.Slice(rs, func(i, j int) bool {
		a, b := rs[i], rs[j]
		if full && a.wastedChunks != b.wastedChunks {
			return a.wastedChunks > b.wastedChunks
		}
		if a.wastedFiles != b.wastedFiles {
			return a.wastedFiles > b.wastedFiles
		}
		if a.files != b.files {
			return a.files > b.files
		}
		return strings.Compare(a.name, b.name) < 0
	})
}
