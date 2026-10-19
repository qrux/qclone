package scan

import (
	"os"
	"path/filepath"
	"strings"
	"testing"

	"qclone/internal/cdc"
)

// cloneTree is a 1 MiB file, a clone of it whose first 4 KiB were then
// rewritten, a full clone of another file, and a plain copy of the first.
func cloneTree(t *testing.T) (string, bool) {
	t.Helper()
	root := filepath.Join(t.TempDir(), "tree")
	write(t, filepath.Join(root, "a-orig.bin"), gen(400, 1<<20))
	write(t, filepath.Join(root, "c-full.bin"), gen(401, 500_000))
	ok := clone(t, filepath.Join(root, "a-orig.bin"), filepath.Join(root, "b-edited.bin")) &&
		clone(t, filepath.Join(root, "c-full.bin"), filepath.Join(root, "d-full-clone.bin"))
	if ok {
		f, _ := os.OpenFile(filepath.Join(root, "b-edited.bin"), os.O_WRONLY, 0)
		f.WriteAt(gen(402, 4096), 0)
		f.Close()
	}
	return root, ok
}

func footerMap(t *testing.T, log string) map[string]interface{} {
	ls := logLines(t, log)
	return ls[len(ls)-1]
}

func tot(ft map[string]interface{}, k string) int64 {
	return int64(ft["totals"].(map[string]interface{})[k].(float64))
}

func chunkTot(ft map[string]interface{}, k string) int64 {
	return int64(ft["chunks"].(map[string]interface{})[k].(float64))
}

// The clone check (10.20): an edited clone wastes nothing at chunk level and
// its first chunk is counted once; a full clone wastes nothing; a file
// whose extents can't be read is unknown and counted as wasted; on a file
// system that can't clone, nothing is looked up and shared bytes are 0,
// known.
func TestCloneCheck(t *testing.T) {
	root, ok := cloneTree(t)
	if !ok {
		t.Skip("this file system can't clone")
	}
	run1 := func(rec *recorder, hooks *Hooks) (map[string]interface{}, string) {
		out := t.TempDir()
		o := opts(rec, out, root)
		o.DupLog = filepath.Join(out, "dup.jsonl")
		o.Hooks = hooks
		_, res, term, err := run(t, o)
		if err != nil || res.Code != 0 {
			t.Fatalf("%v, exit %d\n%s", err, res.Code, term)
		}
		return footerMap(t, o.DupLog), term
	}
	ft, _ := run1(newRecorder(t, root), nil)
	if tot(ft, "clones") != 1 || tot(ft, "edited_clones") != 1 || tot(ft, "clone_unknown") != 0 {
		t.Errorf("clones %d whole, %d edited, %d unknown; want 1, 1, 0", tot(ft, "clones"), tot(ft, "edited_clones"), tot(ft, "clone_unknown"))
	}
	if w := chunkTot(ft, "wasted_chunks"); w != 0 {
		t.Errorf("wasted by shared chunks %d; the edited clone and the full clone share their duplicate blocks, so 0", w)
	}
	if w := tot(ft, "wasted_files"); w != 0 {
		t.Errorf("wasted by whole copies %d; the only whole copy is a clone", w)
	}
	// The edited clone's first chunk is new: a's chunks, c's, and one more.
	a, c := gen(400, 1<<20), gen(401, 500_000)
	want := int64(len(chunksOf(a)) + len(chunksOf(c)) + 1)
	if d := chunkTot(ft, "distinct"); d != want {
		t.Errorf("%d distinct chunks, want %d (the edited clone's first counted once)", d, want)
	}
	// A file whose extents can't be read: unknown, counted as wasted.
	ft, term := run1(newRecorder(t, root), &Hooks{NoMap: func(p string) bool { return strings.HasSuffix(p, "d-full-clone.bin") }})
	if tot(ft, "clone_unknown") != 1 || tot(ft, "wasted_files") != 500_000 {
		t.Errorf("unknown %d, wasted %d; want 1, 500000", tot(ft, "clone_unknown"), tot(ft, "wasted_files"))
	}
	if !strings.Contains(term, "clone status unknown: 1 file") {
		t.Errorf("the clone line doesn't say so:\n%s", term)
	}
	// hfs: no lookup; shared bytes 0, known; the check is skipped.
	rec := newRecorder(t, root)
	rec.vol = &Volume{Type: "hfs", NoAtime: true, MountPoint: "/Volumes/Spinner"}
	ft, term = run1(rec, nil)
	if tot(ft, "clones") != 0 || tot(ft, "clone_unknown") != 0 || tot(ft, "clone_bytes") != 0 {
		t.Errorf("on hfs: clones %d, unknown %d, shared %d; want 0, 0, 0", tot(ft, "clones"), tot(ft, "clone_unknown"), tot(ft, "clone_bytes"))
	}
	for _, name := range []string{"a-orig.bin", "b-edited.bin", "c-full.bin", "d-full-clone.bin"} {
		if n := rec.opens(filepath.Join(root, name)); n != 1 {
			t.Errorf("on hfs %s was opened %d times; once is to read it, and there must be no lookup", name, n)
		}
	}
	r := ft["roots"].([]interface{})[0].(map[string]interface{})
	if r["clone_check"] != "skipped" || !strings.Contains(term, "skipped on root 1 (hfs can't clone)") {
		t.Errorf("clone_check %v\n%s", r["clone_check"], term)
	}
	if w := tot(ft, "wasted_files"); w != 500_000 {
		t.Errorf("on hfs the full clone's copy counts as wasted (%d)", w)
	}
}

func chunksOf(b []byte) []int { return cdc.Cuts(b, cdc.Default) }
