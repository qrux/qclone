package scan

import (
	"crypto/sha256"
	"fmt"
	"os"
	"path/filepath"
	"reflect"
	"sort"
	"syscall"
	"testing"

	"qclone/internal/cdc"
	"qclone/internal/extent"
)

// refFile is one file as the slow reimplementation sees it.
type refFile struct {
	key     int
	paths   []string
	size    int64
	data    []byte
	sum     [32]byte
	dup     int64
	runs    []span
	shared  int64
	sharedR []span // its logical ranges over earlier files' blocks
	unknown bool
	involve bool
}

// refCounts is what a scan of root must report, computed the slow way, on
// its own (10.11): a sorted walk, SHA-256 to tell contents apart, the
// chunker's cuts, owners by first occurrence in canonical order, and, on a
// file system that clones, each file's bytes over the physical blocks of
// files before it, by brute force.
type refCounts struct {
	Paths, Inodes, Contents, Groups, ExtraCopies, Bytes, WastedFiles int64
	LinkPaths, Clones, EditedClones, CloneBytes, CloneUnknown        int64
	EmptyPaths                                                       int64
	Chunks, Distinct, ChunkBytes, DistinctBytes, WastedChunks        int64
	Ext                                                              map[string][4]int64 // files, bytes, wasted:copies, wasted:chunks
}

func reference(t *testing.T, root string, canClone bool) refCounts {
	t.Helper()
	var files []*refFile
	byInode := map[[2]uint64]*refFile{}
	pos := 0
	filepath.Walk(root, func(p string, fi os.FileInfo, err error) error {
		if err != nil || !fi.Mode().IsRegular() {
			return nil
		}
		pos++
		st := fi.Sys().(*syscall.Stat_t)
		k := [2]uint64{uint64(st.Dev), st.Ino}
		if f := byInode[k]; f != nil {
			f.paths = append(f.paths, p)
			return nil
		}
		data, err := os.ReadFile(p)
		if err != nil {
			return nil // unreadable: in no count
		}
		f := &refFile{key: pos, paths: []string{p}, size: fi.Size(), data: data, sum: sha256.Sum256(data)}
		byInode[k] = f
		files = append(files, f)
		return nil
	})
	var rc refCounts
	rc.Ext = map[string][4]int64{}
	// Chunks: the first occurrence in canonical order (file, then offset)
	// is the original; every other is a duplicate.
	type occ struct {
		f      *refFile
		off, n int64
	}
	first := map[[32]byte]occ{}
	for _, f := range files {
		prev := 0
		for _, end := range cdc.Cuts(f.data, cdc.Default) {
			c := f.data[prev:end]
			name := sha256.Sum256(c)
			o := occ{f, int64(prev), int64(len(c))}
			rc.Chunks++
			if orig, ok := first[name]; ok {
				f.dup += o.n
				f.runs = append(f.runs, span{o.off, o.n})
				f.involve, orig.f.involve = true, true
			} else {
				first[name] = o
				rc.Distinct++
				rc.DistinctBytes += o.n
			}
			prev = end
		}
		rc.ChunkBytes += f.size
	}
	// Clones: on a cloning file system, an involved file's bytes over blocks
	// an earlier involved file uses.
	if canClone {
		type ext struct{ lo, hi int64 }
		var seen []ext
		for _, f := range files {
			if !f.involve {
				continue
			}
			h, err := os.Open(f.paths[0])
			if err != nil {
				f.unknown = true
				continue
			}
			es, err := extent.Map(h, f.size, false)
			h.Close()
			if err != nil {
				f.unknown = true
				continue
			}
			var sh []span
			for _, e := range es {
				for _, s := range seen {
					lo, hi := max(e.Physical, s.lo), min(e.End(), s.hi)
					if hi > lo {
						sh = append(sh, span{e.Logical + lo - e.Physical, hi - lo})
					}
				}
			}
			sh = mergeRuns(sh)
			f.sharedR = sh
			for _, s := range sh {
				f.shared += s.n
			}
			for _, e := range es {
				seen = append(seen, ext{e.Physical, e.End()})
			}
		}
	}
	// Contents, in canonical order within each.
	byContent := map[string][]*refFile{}
	var order []string
	for _, f := range files {
		k := fmt.Sprintf("%d %x", f.size, f.sum)
		if byContent[k] == nil {
			order = append(order, k)
		}
		byContent[k] = append(byContent[k], f)
	}
	for _, k := range order {
		fs := byContent[k]
		rc.Contents++
		paths := 0
		for _, f := range fs {
			paths += len(f.paths)
		}
		if paths > 1 {
			rc.Groups++
			rc.ExtraCopies += int64(paths - 1)
		}
		for i, f := range fs {
			if f.unknown {
				rc.CloneUnknown++
			}
			waste := int64(0)
			if i > 0 {
				waste = f.size
				if !f.unknown {
					waste -= f.shared
				}
			}
			cw := f.dup
			if !f.unknown {
				cw -= overlap(f.sharedR, mergeRuns(append([]span(nil), f.runs...)))
			}
			cw = max(cw, 0)
			if f.size > 0 && !f.unknown {
				switch {
				case f.shared == f.size:
					rc.Clones++
				case f.shared > 0:
					rc.EditedClones++
				}
				rc.CloneBytes += f.shared
			}
			sort.Strings(f.paths)
			rc.Inodes++
			rc.WastedFiles += waste
			for pi, p := range f.paths {
				rc.Paths++
				rc.Bytes += f.size
				if f.size == 0 {
					rc.EmptyPaths++
				}
				if pi > 0 {
					rc.LinkPaths++
				}
				row := rc.Ext[extOf(filepath.Base(p))]
				row[0]++
				row[1] += f.size
				if pi == 0 {
					row[2] += waste
					row[3] += cw
					rc.WastedChunks += cw
				}
				rc.Ext[extOf(filepath.Base(p))] = row
			}
		}
	}
	return rc
}

// footerCounts is the same numbers, from a dup log's footer.
func footerCounts(t *testing.T, path string) refCounts {
	t.Helper()
	ls := logLines(t, path)
	ft := ls[len(ls)-1]
	if ft["t"] != "footer" {
		t.Fatalf("the last line isn't the footer: %v", ft)
	}
	n := func(m interface{}, k string) int64 { return int64(m.(map[string]interface{})[k].(float64)) }
	tot, ch := ft["totals"], ft["chunks"]
	rc := refCounts{
		Paths: n(tot, "paths"), Inodes: n(tot, "inodes"), Contents: n(tot, "contents"), Groups: n(tot, "groups"),
		ExtraCopies: n(tot, "extra_copies"), Bytes: n(tot, "bytes"), WastedFiles: n(tot, "wasted_files"),
		LinkPaths: n(tot, "link_paths"), Clones: n(tot, "clones"), EditedClones: n(tot, "edited_clones"),
		CloneBytes: n(tot, "clone_bytes"), CloneUnknown: n(tot, "clone_unknown"), EmptyPaths: n(tot, "empty_paths"),
		Chunks: n(ch, "chunks"), Distinct: n(ch, "distinct"), ChunkBytes: n(ch, "bytes"), DistinctBytes: n(ch, "distinct_bytes"),
		WastedChunks: n(ch, "wasted_chunks"), Ext: map[string][4]int64{},
	}
	for _, r := range ft["tables"].(map[string]interface{})["ext"].([]interface{}) {
		m := r.(map[string]interface{})
		rc.Ext[m["row"].(string)] = [4]int64{n(m, "files"), n(m, "bytes"), n(m, "wasted_files"), n(m, "wasted_chunks")}
	}
	return rc
}

// Every count the footer gives, against the slow reimplementation's, with 1,
// 4 and 32 readers, and with files finishing in a shuffled order (10.11).
func TestCountsMatchReference(t *testing.T) {
	fx := makeFixture(t, false)
	vol, _ := statfs(fx.root)
	want := reference(t, fx.root, vol.CanClone)
	if vol.CanClone && fx.cloned && (want.Clones < 1 || want.EditedClones < 1) {
		t.Fatalf("the reference found %d whole and %d edited clones; the fixture has one of each", want.Clones, want.EditedClones)
	}
	t.Logf("reference: %+v", want)
	var first []map[string]interface{}
	for _, c := range []struct {
		readers int
		shuffle bool
	}{{1, false}, {4, false}, {32, false}, {4, true}} {
		out := t.TempDir()
		rec := newRecorder(t, fx.root, fx.fifo)
		o := opts(rec, out, fx.root)
		o.Readers, o.Tuner.MaxReaders = c.readers, max(c.readers, 8)
		o.DupLog = filepath.Join(out, "dup.jsonl")
		if c.shuffle {
			o.Hooks = &Hooks{Shuffle: true}
		}
		_, res, term, err := run(t, o)
		if err != nil {
			t.Fatal(err)
		}
		if res.Code != 1 { // the unreadable file
			t.Errorf("%d readers: exit %d\n%s", c.readers, res.Code, term)
		}
		got := footerCounts(t, o.DupLog)
		if !reflect.DeepEqual(got, want) {
			t.Errorf("%d readers, shuffle %v: the footer's counts differ from the reference's\ngot  %+v\nwant %+v", c.readers, c.shuffle, got, want)
		}
		// Apart from times, the log is the same whatever order files finished in (5.11.9).
		ls := logLines(t, o.DupLog)
		for _, l := range ls {
			delete(l, "started")
			delete(l, "stopped")
		}
		if first == nil {
			first = ls
		} else if !reflect.DeepEqual(first, ls) {
			t.Errorf("%d readers, shuffle %v: the dup log isn't the same as the first run's", c.readers, c.shuffle)
		}
	}
}
