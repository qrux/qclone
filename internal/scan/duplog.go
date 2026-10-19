package scan

import (
	"bufio"
	"bytes"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"sort"
	"time"
	"unicode/utf8"
)

// duplogVersion is the dup log's format (5.15.5): 4 adds the partial fields.
const duplogVersion = 4

// chunkerName names the chunker's definition (5.15.5); it changes only when
// the definition does.
const chunkerName = "fastcdc nc2 16384/65536/262144 qclone-v7.1"

// partialNote is the fixed text a partial log's header carries as its second
// key, and the queries print first (5.15.5, Q's decision C).
func partialNote(by string) string {
	how := "(Ctrl-C)"
	if by == "memory" {
		how = "(at its memory budget)"
	}
	return "PARTIAL: this scan was stopped before it finished " + how + ". Only files read before the stop are listed; every count covers only them."
}

// jw writes JSON with keys in the order given: Go's encoding/json for
// strings, with HTML escaping off, so <, > and & appear as themselves.
type jw struct {
	w   *bufio.Writer
	buf bytes.Buffer
	enc *json.Encoder
}

func newJW(w *bufio.Writer) *jw {
	j := &jw{w: w}
	j.enc = json.NewEncoder(&j.buf)
	j.enc.SetEscapeHTML(false)
	return j
}

func (j *jw) raw(s string) { j.w.WriteString(s) }

func (j *jw) str(s string) {
	j.buf.Reset()
	j.enc.Encode(s)
	j.w.Write(bytes.TrimSuffix(j.buf.Bytes(), []byte("\n")))
}

// path writes a path value (5.15.4): a JSON string when it's valid UTF-8,
// else {"b64": its raw bytes}, since encoding/json would turn bad bytes into
// U+FFFD and lose the path.
func (j *jw) path(p string) {
	if utf8.ValidString(p) {
		j.str(p)
		return
	}
	j.raw(`{"b64":"` + base64.StdEncoding.EncodeToString([]byte(p)) + `"}`)
}

func (j *jw) key(k string) { j.raw(`"` + k + `":`) }

func (j *jw) int(k string, v int64) { j.key(k); j.raw(fmt.Sprint(v)) }

func (j *jw) bool(k string, v bool) { j.key(k); j.raw(fmt.Sprint(v)) }

func (j *jw) strOrNull(k, v string) {
	j.key(k)
	if v == "" {
		j.raw("null")
	} else {
		j.str(v)
	}
}

func rfc3339(t time.Time) string { return t.UTC().Format("2006-01-02T15:04:05Z") }

// writeDupLog writes the whole log, in one sequential pass, then flushes it
// with fsync and closes it (5.15.10). A partial log is the same format,
// marked (5.15.12). No hash of any kind is in it.
func (s *Scan) writeDupLog(rep *report) error {
	o := s.duplog
	w := bufio.NewWriterSize(o.f, 1<<20)
	j := newJW(w)
	mode := "full"
	if s.opt.Mode == FilesOnly {
		mode = "files-only"
	}
	// The header.
	j.raw(`{"t":"header",`)
	if !rep.complete {
		j.key("note")
		j.str(partialNote(rep.stoppedBy))
		j.raw(",")
	}
	j.bool("complete", rep.complete)
	j.raw(",")
	j.strOrNull("stopped_by", rep.stoppedBy)
	j.raw(",")
	j.int("qclone_duplog", duplogVersion)
	j.raw(",")
	j.key("version")
	j.str(s.opt.Version)
	j.raw(",")
	j.key("started")
	j.str(rfc3339(s.opt.Started))
	j.raw(`,"roots":[`)
	for i, r := range s.roots {
		if i > 0 {
			j.raw(",")
		}
		j.path(r.abs)
	}
	j.raw(`],"mode":`)
	j.str(mode)
	j.raw(",")
	j.bool("cross_mounts", s.opt.CrossMounts)
	j.raw(",")
	j.bool("ignore_noatime", s.opt.IgnoreNoatime)
	j.raw(",")
	if s.opt.Mode == Full {
		j.key("chunker")
		j.str(chunkerName)
	} else {
		j.raw(`"chunker":null`)
	}
	j.raw("}\n")
	// One line per content.
	type pp struct {
		path string
		f    *fileRec
	}
	for _, c := range rep.contents {
		var ps []pp
		for _, f := range c.files {
			for _, i := range rep.pathsOf[f] {
				ps = append(ps, pp{s.pathOf(i), f})
			}
		}
		sort.Slice(ps, func(a, b int) bool { return ps[a].path < ps[b].path })
		j.raw(`{"t":"content",`)
		j.int("size", c.size)
		j.raw(",")
		j.int("copies", int64(len(ps)))
		j.raw(",")
		j.int("inodes", int64(len(c.files)))
		j.raw(",")
		j.int("wasted", c.wasted)
		j.raw(`,"paths":[`)
		seen := map[*fileRec]bool{}
		for k, p := range ps {
			if k > 0 {
				j.raw(",")
			}
			j.raw(`{"path":`)
			j.path(p.path)
			j.raw(`,"ext":`)
			j.str(extOf(baseName(p.path)))
			num := rep.originalOf[p.f]
			j.raw(",")
			j.int("file", int64(num))
			waste := int64(0)
			first := !seen[p.f]
			if first {
				waste = rep.fileWaste[p.f]
				seen[p.f] = true
			}
			j.raw(",")
			j.int("wasted", waste)
			if p.f.npaths > 1 {
				j.raw(`,"link":true`)
			}
			if first && num > 0 {
				if p.f.unknown {
					j.raw(`,"shared":null`)
				} else {
					j.raw(",")
					j.int("shared", p.f.shared)
				}
			}
			j.raw("}")
		}
		j.raw("]}\n")
	}
	// The footer.
	j.raw(`{"t":"footer",`)
	j.bool("complete", rep.complete)
	j.raw(",")
	j.strOrNull("stopped_by", rep.stoppedBy)
	j.raw(",")
	j.bool("walk_finished", rep.walked)
	j.raw(`,"stopped":`)
	j.str(rfc3339(time.Now()))
	j.raw(`,"mode":`)
	j.str(mode)
	t := rep.totals
	j.raw(`,"totals":{`)
	for i, kv := range []struct {
		k string
		v int64
	}{{"paths", t.Paths}, {"inodes", t.Inodes}, {"contents", t.Contents}, {"groups", t.Groups}, {"extra_copies", t.ExtraCopies},
		{"bytes", t.Bytes}, {"wasted_files", t.WastedFiles}, {"link_paths", t.LinkPaths}, {"clones", t.Clones},
		{"edited_clones", t.EditedClones}, {"clone_bytes", t.CloneBytes}, {"clone_unknown", t.CloneUnknown},
		{"records_files", t.RecordsFiles}, {"records_dirs", t.RecordsDirs}, {"records_links", t.RecordsLinks},
		{"empty_paths", t.EmptyPaths}, {"not_read_dataless", t.NotReadDataless}, {"unreadable", t.Unreadable},
		{"changed", t.Changed}, {"errors", t.Errors}, {"bytes_read", t.BytesRead}, {"bytes_skipped", t.BytesSkipped},
		{"not_reached", t.NotReached}, {"not_reached_bytes", t.NotReachedBytes}} {
		if i > 0 {
			j.raw(",")
		}
		j.int(kv.k, kv.v)
	}
	j.raw(`},"chunks":`)
	if ct := rep.chunks; ct == nil {
		j.raw("null")
	} else {
		j.raw("{")
		for i, kv := range []struct {
			k string
			v int64
		}{{"chunks", ct.Chunks}, {"distinct", ct.Distinct}, {"bytes", ct.Bytes}, {"distinct_bytes", ct.DistinctBytes},
			{"wasted_chunks", ct.WastedChunks}, {"shared_dup_bytes", ct.SharedDupBytes}, {"revfs_objects", ct.RevfsObjects},
			{"revfs_object_bytes", ct.RevfsObjectBytes}, {"revfs_on_disk_4k", ct.RevfsOnDisk4K}} {
			if i > 0 {
				j.raw(",")
			}
			j.int(kv.k, kv.v)
		}
		j.raw("}")
	}
	j.raw(`,"tables":{"ext":`)
	s.writeRows(j, rep.ext)
	j.raw(`,"size":`)
	s.writeRows(j, rep.size)
	j.raw(`},"roots":[`)
	for i, r := range s.roots {
		if i > 0 {
			j.raw(",")
		}
		g := r.group
		prof := "ssd"
		if g.hdd {
			prof = "hdd"
		}
		j.raw(`{"profile":`)
		j.str(prof)
		j.raw(`,"profile_from":`)
		j.str(g.how)
		j.raw(",")
		j.int("disk", int64(g.n))
		j.raw(`,"atime":`)
		j.str(atimeWord(r.atime))
		j.raw(`,"fs":`)
		j.str(fsName(r.vol.Type))
		j.raw(`,"clone_check":`)
		j.str(r.cloneCheck)
		j.raw(",")
		j.int("records", r.records.Load())
		j.raw("}")
	}
	j.raw(`],"errors_file":`)
	if s.errs.Written() {
		j.str("written")
	} else {
		j.raw("null")
	}
	j.raw("}\n")
	if err := w.Flush(); err != nil {
		return err
	}
	if err := o.f.Sync(); err != nil {
		return err
	}
	err := o.f.Close()
	o.f = nil
	return err
}

func (s *Scan) writeRows(j *jw, rows []row) {
	j.raw("[")
	for i, r := range rows {
		if i > 0 {
			j.raw(",")
		}
		j.raw(`{"row":`)
		j.str(r.name)
		j.raw(",")
		j.int("files", r.files)
		j.raw(",")
		j.int("bytes", r.bytes)
		j.raw(",")
		j.int("wasted_files", r.wastedFiles)
		if s.opt.Mode == Full {
			j.raw(",")
			j.int("wasted_chunks", r.wastedChunks)
		} else {
			j.raw(`,"wasted_chunks":null`)
		}
		j.raw("}")
	}
	j.raw("]")
}

// atimeWord is the footer's atime: "noatime", "read-only" or "ignored".
func atimeWord(a string) string { return a }

func fsName(t string) string {
	if t == "" {
		return "unknown"
	}
	return t
}

func baseName(p string) string {
	for i := len(p) - 1; i >= 0; i-- {
		if p[i] == '/' {
			return p[i+1:]
		}
	}
	return p
}
