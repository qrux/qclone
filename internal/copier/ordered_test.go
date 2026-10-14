package copier

import (
	"context"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"qclone/internal/plan"
	"qclone/internal/sign"
)

type writeLog struct {
	mu      sync.Mutex
	files   []string // in the order first written
	last    map[string]int64
	back    []string // a file written at an offset before one it was already written at
	walking int      // writes while the walk was still going
}

func (l *writeLog) hook(show string, off int64, n int, walking bool) {
	l.mu.Lock()
	defer l.mu.Unlock()
	if l.last == nil {
		l.last = map[string]int64{}
	}
	if walking {
		l.walking++
	}
	at, seen := l.last[show]
	switch {
	case !seen:
		l.files = append(l.files, show)
	case off < at:
		l.back = append(l.back, show)
	}
	if len(l.files) > 0 && l.files[len(l.files)-1] != show {
		l.back = append(l.back, show+" (after another file)")
	}
	l.last[show] = off + int64(n)
}

// runOrdered copies to a destination treated as spinning, recording writes.
func runOrdered(t *testing.T, args []string, o Options, fault func(string, int64, int) error) (*Engine, *writeLog) {
	t.Helper()
	p, err := plan.Resolve(args)
	if err != nil {
		t.Fatal(err)
	}
	o.DstMedium = "hdd"
	e := New(p, o)
	if e.ordered == nil {
		t.Fatal("no ordered writer for a spinning destination")
	}
	l := &writeLog{}
	e.ordered.onWrite = l.hook
	e.readFault = fault
	if err := e.Run(context.Background()); err != nil {
		t.Fatal(err)
	}
	o.Errors.Close()
	return e, l
}

func orderedTree(t *testing.T, src string) {
	makeTree(t, src, []spec{
		{"B/z.bin", 3<<20 + 1, 0},
		{"B/IMG_10.jpg", 70000, 0},
		{"B/IMG_2.jpg", 70000, 0},
		{"a.txt", 1000, 0},
		{"C.txt", 1000, 0},
		{"B/sub/deep.bin", 200000, 0},
		{"empty", 0, 0},
	})
}

// One writer, in the layout's order: every file written in one run from its
// start, one after another, and nothing written before the walk has made
// every folder.
func TestOrderedWriterKeepsLayoutOrder(t *testing.T) {
	for _, layout := range []plan.Layout{plan.LayoutFinder, plan.LayoutUnix} {
		base := t.TempDir()
		src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
		orderedTree(t, src)
		o := opts(filepath.Join(base, "e.txt"))
		o.Layout = layout
		o.Chunk = 64 << 10
		signer, _ := sign.Software()
		o.Signer = signer
		e, l := runOrdered(t, []string{src + "/", dst}, o, nil)
		s := e.Snapshot()
		if s.Errors != 0 || s.FilesDone != 7 {
			t.Fatalf("%v: done %d, errors %d (%s)", layout, s.FilesDone, s.Errors, s.LastError)
		}
		sameTree(t, src, dst)
		noPartials(t, dst)
		want := map[plan.Layout]string{
			plan.LayoutFinder: "a.txt C.txt B/IMG_2.jpg B/IMG_10.jpg B/z.bin B/sub/deep.bin",
			plan.LayoutUnix:   "B/IMG_10.jpg B/IMG_2.jpg B/sub/deep.bin B/z.bin C.txt a.txt",
		}[layout]
		if got := strings.Join(l.files, " "); got != want {
			t.Errorf("%v: written in the order %s, want %s", layout, got, want)
		}
		if len(l.back) > 0 {
			t.Errorf("%v: the head went back: %q", layout, l.back)
		}
		if l.walking > 0 {
			t.Errorf("%v: %d writes before the skeleton was done", layout, l.walking)
		}
		for _, p := range []string{"B/z.bin", "a.txt", "empty"} {
			checkRecord(t, filepath.Join(dst, p), signer)
			checkRecord(t, filepath.Join(src, p), signer)
		}
		if s.Batches < 1 {
			t.Errorf("%v: %d batches", layout, s.Batches)
		}
		// Where they landed is the file system's doing (APFS here); the check
		// must at least have run on every file after the first with bytes.
		t.Logf("%v: %d landed right after the one before, %d apart, %d split", layout, s.LandedAdjacent, s.LandedApart, s.LandedSplit)
		if s.LandedAdjacent+s.LandedApart != 5 {
			t.Errorf("%v: landing checked on %d files, want 5", layout, s.LandedAdjacent+s.LandedApart)
		}
	}
}

// A buffer much smaller than the files: big files stream through it, and the
// readers never run further ahead than it allows.
func TestOrderedSmallBuffer(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	var files []spec
	for i := 0; i < 6; i++ {
		files = append(files, spec{fmt.Sprintf("f%d.bin", i), 3 << 20, 0})
	}
	makeTree(t, src, files)
	o := opts(filepath.Join(base, "e.txt"))
	o.Chunk = 64 << 10
	o.Buffer = 512 << 10
	e, l := runOrdered(t, []string{src + "/", dst}, o, nil)
	s := e.Snapshot()
	if s.Errors != 0 || s.FilesDone != 6 {
		t.Fatalf("done %d, errors %d (%s)", s.FilesDone, s.Errors, s.LastError)
	}
	sameTree(t, src, dst)
	if len(l.back) > 0 {
		t.Errorf("the head went back: %q", l.back)
	}
	// Only the writer's own next few chunks may go past the budget.
	if most := o.Buffer + 2*headDepth*int64(o.Chunk); s.BufferPeak > most {
		t.Errorf("buffer peaked at %d, budget %d", s.BufferPeak, o.Buffer)
	}
}

// What the RAM can't hold goes through the scratch folder, which is gone
// when the run ends.
func TestOrderedScratch(t *testing.T) {
	base := t.TempDir()
	src, dst, sc := filepath.Join(base, "s"), filepath.Join(base, "d"), filepath.Join(base, "scratch")
	os.Mkdir(sc, 0o755)
	var files []spec
	for i := 0; i < 8; i++ {
		files = append(files, spec{fmt.Sprintf("f%d.bin", i), 1 << 20, 0})
	}
	makeTree(t, src, files)
	o := opts(filepath.Join(base, "e.txt"))
	o.Chunk = 64 << 10
	o.Buffer = 128 << 10
	o.Scratch = sc
	e, _ := runOrdered(t, []string{src + "/", dst}, o, nil)
	s := e.Snapshot()
	if s.Errors != 0 || s.FilesDone != 8 {
		t.Fatalf("done %d, errors %d (%s)", s.FilesDone, s.Errors, s.LastError)
	}
	sameTree(t, src, dst)
	if e.ordered.scratchTotal.Load() == 0 {
		t.Error("nothing went through scratch")
	}
	if ents, _ := os.ReadDir(sc); len(ents) != 0 {
		t.Errorf("scratch left %d entries", len(ents))
	}
}

// Many small files: batches of at most 1,000.
func TestOrderedBatches(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	var files []spec
	for i := 0; i < 2300; i++ {
		files = append(files, spec{fmt.Sprintf("d%d/f%04d", i/500, i), 100, 0})
	}
	makeTree(t, src, files)
	e, l := runOrdered(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")), nil)
	s := e.Snapshot()
	if s.Errors != 0 || s.FilesDone != 2300 {
		t.Fatalf("done %d, errors %d (%s)", s.FilesDone, s.Errors, s.LastError)
	}
	if s.Batches < 3 {
		t.Errorf("%d batches for 2,300 files", s.Batches)
	}
	if len(l.back) > 0 {
		t.Errorf("the head went back %d times", len(l.back))
	}
	sameTree(t, src, dst)
}

// --verify reads each batch back before it's installed.
func TestOrderedVerify(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	orderedTree(t, src)
	o := opts(filepath.Join(base, "e.txt"))
	o.Verify = true
	e, _ := runOrdered(t, []string{src + "/", dst}, o, nil)
	s := e.Snapshot()
	if s.Errors != 0 || s.FilesDone != 7 {
		t.Fatalf("done %d, errors %d (%s)", s.FilesDone, s.Errors, s.LastError)
	}
	sameTree(t, src, dst)
	noPartials(t, dst)
}

// Unreadable sectors: without --rescue the file stays a part with its map;
// with it, it's installed with zeros; the rest are copied either way.
func TestOrderedBadSectors(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	orderedTree(t, src)
	bad := func(show string, off int64, n int) error {
		if strings.HasSuffix(show, "z.bin") {
			return badDrive(ranges{{1 << 20, 4096}})(show, off, n)
		}
		return nil
	}
	e, _ := runOrdered(t, []string{src + "/", dst}, opts(filepath.Join(base, "e.txt")), bad)
	s := e.Snapshot()
	if s.FilesDone != 6 || s.FilesFailed != 1 || s.BadRanges != 1 {
		t.Fatalf("done %d, failed %d, bad ranges %d", s.FilesDone, s.FilesFailed, s.BadRanges)
	}
	if partials(dst) == 0 {
		t.Fatal("the unreadable file's part wasn't kept")
	}
	o := opts(filepath.Join(base, "e2.txt"))
	o.Rescue = true
	e, _ = runOrdered(t, []string{src + "/", dst}, o, bad)
	if s := e.Snapshot(); s.FilesRescued != 1 || s.FilesSkipped != 6 {
		t.Fatalf("rescued %d, skipped %d", s.FilesRescued, s.FilesSkipped)
	}
	if fi, err := os.Stat(filepath.Join(dst, "B/z.bin")); err != nil || fi.Size() != 3<<20+1 {
		t.Fatalf("not installed: %v", err)
	}
}

// Stopped partway, a rerun finishes the copy from what was kept.
func TestOrderedCancelResumes(t *testing.T) {
	base := t.TempDir()
	src, dst := filepath.Join(base, "s"), filepath.Join(base, "d")
	var files []spec
	for i := 0; i < 4; i++ {
		files = append(files, spec{fmt.Sprintf("f%d.bin", i), 4 << 20, 0})
	}
	makeTree(t, src, files)
	p, _ := plan.Resolve([]string{src + "/", dst})
	o := opts(filepath.Join(base, "e.txt"))
	o.DstMedium = "hdd"
	o.Chunk = 64 << 10
	e := New(p, o)
	ctx, cancel := context.WithCancel(context.Background())
	var once sync.Once
	e.readFault = func(show string, off int64, n int) error {
		if show == "f2.bin" && off >= 1<<20 {
			once.Do(func() { go cancel() })
			time.Sleep(20 * time.Millisecond)
		}
		return nil
	}
	if err := e.Run(ctx); err != nil {
		t.Fatal(err)
	}
	o.Errors.Close()
	if s := e.Snapshot(); !s.Canceled {
		t.Fatal("not canceled")
	}
	_, s := run(t, []string{src + "/", dst}, func() Options { o := opts(filepath.Join(base, "e2.txt")); o.DstMedium = "hdd"; return o }())
	if s.Errors != 0 {
		t.Fatalf("rerun: %s", s.LastError)
	}
	sameTree(t, src, dst)
	noPartials(t, dst)
}
