package scan

import (
	"bytes"
	"encoding/base64"
	"encoding/hex"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"
	"testing"
)

// queries is the repo's queries/duplog folder.
func queries(t *testing.T) string {
	t.Helper()
	q, _ := filepath.Abs("../../queries/duplog")
	return q
}

// jq runs one of the shipped queries, or skips when jq isn't on PATH.
func jq(t *testing.T, args ...string) (string, error) {
	t.Helper()
	path, err := exec.LookPath("jq")
	if err != nil {
		t.Skip("jq isn't on PATH; the queries aren't checked")
	}
	var out, errb bytes.Buffer
	cmd := exec.Command(path, args...)
	cmd.Stdout, cmd.Stderr = &out, &errb
	err = cmd.Run()
	if err != nil {
		return out.String() + errb.String(), err
	}
	return out.String(), nil
}

// tableCheck is 5.16.6's: tables.jq's rebuild of the whole-file columns
// equals the footer's.
func tableCheck(t *testing.T, log string) {
	t.Helper()
	q := queries(t)
	a, err := jq(t, "-n", "-c", "-f", filepath.Join(q, "tables.jq"), log)
	if err != nil {
		t.Fatalf("tables.jq: %v\n%s", err, a)
	}
	b, err := jq(t, "-c", "-f", filepath.Join(q, "footer-tables.jq"), log)
	if err != nil {
		t.Fatalf("footer-tables.jq: %v\n%s", err, b)
	}
	if a != b {
		t.Errorf("the table check doesn't match:\n%s\n%s", a, b)
	}
}

func pathOfValue(v interface{}) string {
	switch p := v.(type) {
	case string:
		return p
	case map[string]interface{}:
		b, _ := base64.StdEncoding.DecodeString(p["b64"].(string))
		return string(b)
	}
	return ""
}

// The dup log (10.12): JSON Lines, header first and footer last, every
// regular file's path exactly once, links marked, copies the number of
// paths, < and & unescaped, the order as specified, no hash anywhere, mode
// 0600; the queries run on it and the table check matches.
func TestDupLog(t *testing.T) {
	fx := makeFixture(t, false)
	out := t.TempDir()
	o := opts(newRecorder(t, fx.root, fx.fifo), out, fx.root)
	o.DupLog = filepath.Join(out, "dup.jsonl")
	o.Hooks = &Hooks{}
	var s *Scan
	hookScan = &s
	defer func() { hookScan = nil }()
	if _, _, _, err := run(t, o); err != nil {
		t.Fatal(err)
	}
	fi, _ := os.Stat(o.DupLog)
	if fi.Mode().Perm() != 0o600 {
		t.Errorf("the dup log's mode is %v", fi.Mode().Perm())
	}
	raw, _ := os.ReadFile(o.DupLog)
	if !bytes.Contains(raw, []byte("lt<amp&.txt")) {
		t.Error("< and & were escaped")
	}
	ls := logLines(t, o.DupLog)
	h, ft := ls[0], ls[len(ls)-1]
	if h["t"] != "header" || h["qclone_duplog"] != float64(4) || h["complete"] != true || h["stopped_by"] != nil {
		t.Errorf("the header: %v", h)
	}
	if _, ok := h["note"]; ok {
		t.Error("a complete log's header has a note")
	}
	if ft["t"] != "footer" || ft["complete"] != true || ft["walk_finished"] != true {
		t.Errorf("the footer: %v", ft)
	}
	// Every regular file's path exactly once (but the unreadable one).
	want := map[string]bool{}
	filepath.Walk(fx.root, func(p string, fi os.FileInfo, err error) error {
		if err == nil && fi.Mode().IsRegular() && p != fx.unreadable {
			want[p] = true
		}
		return nil
	})
	seen := map[string]int{}
	var prev []interface{}
	for _, l := range ls[1 : len(ls)-1] {
		if l["t"] != "content" {
			t.Fatalf("a middle line isn't a content: %v", l)
		}
		ps := l["paths"].([]interface{})
		if int(l["copies"].(float64)) != len(ps) {
			t.Errorf("copies %v with %d paths", l["copies"], len(ps))
		}
		var names []string
		files := map[float64]int{}
		for _, p := range ps {
			m := p.(map[string]interface{})
			path := pathOfValue(m["path"])
			names = append(names, path)
			seen[path]++
			files[m["file"].(float64)]++
		}
		if !sort.StringsAreSorted(names) {
			t.Errorf("paths not sorted by their bytes: %q", names)
		}
		for _, p := range ps {
			m := p.(map[string]interface{})
			if (files[m["file"].(float64)] > 1) != (m["link"] == true) {
				t.Errorf("link mark wrong on %q", pathOfValue(m["path"]))
			}
		}
		// Order: copies, then size, both biggest first.
		if prev != nil {
			pc, ps2 := prev[0].(float64), prev[1].(float64)
			c, sz := l["copies"].(float64), l["size"].(float64)
			if c > pc || (c == pc && sz > ps2) {
				t.Errorf("entries out of order: (%v, %v) after (%v, %v)", c, sz, pc, ps2)
			}
		}
		prev = []interface{}{l["copies"], l["size"]}
	}
	for p := range want {
		if seen[p] != 1 {
			t.Errorf("%q appears %d times", p, seen[p])
		}
	}
	for p, n := range seen {
		if !want[p] {
			t.Errorf("%q (%d times) isn't a regular file of the tree", p, n)
		}
	}
	// No hash anywhere: no run of 32 or more hex digits, and no chunk name
	// or content id the scan computed, raw, in hex or in base64.
	if m := regexp.MustCompile(`[0-9a-fA-F]{32,}`).Find(raw); m != nil {
		t.Errorf("a hash-like string in the log: %s", m)
	}
	for i := 0; i < s.ft.len(); i++ {
		f := s.ft.get(uint32(i))
		for _, enc := range []string{hex.EncodeToString(f.cid[:]), base64.StdEncoding.EncodeToString(f.cid[:]), string(f.cid[:])} {
			if f.state.Load() == stDone && bytes.Contains(raw, []byte(enc)) {
				t.Fatalf("a content id is in the log")
			}
		}
	}
	s.idx.each(func(e *entry) {
		for _, enc := range []string{hex.EncodeToString(e.name[:]), base64.StdEncoding.EncodeToString(e.name[:])} {
			if bytes.Contains(raw, []byte(enc)) {
				t.Fatalf("a chunk name is in the log")
			}
		}
	})
	// The queries.
	q := queries(t)
	for _, name := range []string{"most-copies.jq", "most-wasted.jq", "biggest.jq"} {
		got, err := jq(t, "-n", "-r", "-f", filepath.Join(q, name), o.DupLog)
		if err != nil {
			t.Fatalf("%s: %v\n%s", name, err, got)
		}
		if !strings.Contains(got, "copies,") || strings.Contains(got, "PARTIAL") {
			t.Errorf("%s printed:\n%s", name, got)
		}
		if strings.ContainsRune(got, 0x1b) {
			t.Errorf("%s let an escape character through", name)
		}
	}
	tableCheck(t, o.DupLog)
}

// A name that isn't valid UTF-8 (Linux; APFS won't take one) round-trips
// through base64.
func TestDupLogBase64(t *testing.T) {
	if runtime.GOOS != "linux" {
		t.Skip("this file system won't hold a name that isn't UTF-8")
	}
	fx := makeFixture(t, false)
	out := t.TempDir()
	o := opts(newRecorder(t, fx.root, fx.fifo), out, fx.root)
	o.DupLog = filepath.Join(out, "dup.jsonl")
	run(t, o)
	found := false
	for _, l := range logLines(t, o.DupLog)[1:] {
		for _, p := range l["paths"].([]interface{}) {
			if pathOfValue(p.(map[string]interface{})["path"]) == filepath.Join(fx.root, "names", "bad\xfe\xff.bin") {
				found = true
			}
		}
	}
	if !found {
		t.Error("the non-UTF-8 name didn't round-trip")
	}
}

// A partial log (10.12): stopped halfway, its header's second key is the
// note, complete is false in the header and the footer, every file in an
// entry was read to the end, the not-reached counts are right, on a file
// system that clones every non-original's shared is null and the check is
// "not-run"; the queries print the note first, the table check matches,
// and an empty log makes them stop with an error.
func TestPartialDupLog(t *testing.T) {
	fx := makeFixture(t, false)
	out := t.TempDir()
	o := opts(newRecorder(t, fx.root, fx.fifo), out, fx.root)
	o.DupLog = filepath.Join(out, "dup.jsonl")
	var s *Scan
	o.Hooks = &Hooks{AfterFiles: 12, Pause: func() { s.Stop("interrupt") }}
	hookScan = &s
	defer func() { hookScan = nil }()
	_, res, _, err := run(t, o)
	if err != nil {
		t.Fatal(err)
	}
	if res.Code != 130 {
		t.Errorf("exit %d, want 130", res.Code)
	}
	raw, _ := os.ReadFile(o.DupLog)
	firstLine := strings.SplitN(string(raw), "\n", 2)[0]
	if !strings.HasPrefix(firstLine, `{"t":"header","note":"PARTIAL: this scan was stopped before it finished (Ctrl-C).`) {
		t.Errorf("the header doesn't open with the note: %s", firstLine)
	}
	ls := logLines(t, o.DupLog)
	h, ft := ls[0], ls[len(ls)-1]
	if h["complete"] != false || ft["complete"] != false || h["stopped_by"] != "interrupt" || ft["stopped_by"] != "interrupt" {
		t.Errorf("header %v / footer complete %v stopped_by %v", h, ft["complete"], ft["stopped_by"])
	}
	tot := ft["totals"].(map[string]interface{})
	inEntries := 0
	for _, l := range ls[1 : len(ls)-1] {
		inEntries += int(l["inodes"].(float64))
		for _, p := range l["paths"].([]interface{}) {
			m := p.(map[string]interface{})
			if sh, ok := m["shared"]; ok && sh != nil && s.roots[0].fsCanClone {
				t.Errorf("a partial log on a cloning file system has shared %v", sh)
			}
		}
	}
	var found, reached int
	for i := 0; i < s.ft.len(); i++ {
		f := s.ft.get(uint32(i))
		found++
		if st := f.state.Load(); st == stDone {
			reached++
		}
	}
	if inEntries != reached {
		t.Errorf("%d files in entries, %d read to the end", inEntries, reached)
	}
	nr := int(tot["not_reached"].(float64))
	if nr != found-reached-int(tot["unreadable"].(float64))-int(tot["changed"].(float64)) {
		t.Errorf("not_reached %d; found %d, read %d", nr, found, reached)
	}
	if nr == 0 {
		t.Error("the stop came too late to leave anything unread")
	}
	if s.roots[0].fsCanClone {
		r := ft["roots"].([]interface{})[0].(map[string]interface{})
		if r["clone_check"] != "not-run" {
			t.Errorf("clone_check %v in a partial log", r["clone_check"])
		}
	}
	q := queries(t)
	for _, name := range []string{"most-copies.jq", "most-wasted.jq", "biggest.jq"} {
		got, err := jq(t, "-n", "-r", "-f", filepath.Join(q, name), o.DupLog)
		if err != nil {
			t.Fatalf("%s: %v\n%s", name, err, got)
		}
		if !strings.HasPrefix(got, "PARTIAL: this scan was stopped before it finished (Ctrl-C).") {
			t.Errorf("%s doesn't print the note first:\n%s", name, got)
		}
		empty := filepath.Join(out, "empty.jsonl")
		os.WriteFile(empty, nil, 0o600)
		if got, err := jq(t, "-n", "-r", "-f", filepath.Join(q, name), empty); err == nil {
			t.Errorf("%s on an empty log didn't stop with an error:\n%s", name, got)
		}
	}
	tableCheck(t, o.DupLog)
}
