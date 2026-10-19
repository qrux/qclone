package ui

import (
	"context"
	"fmt"
	"math"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
	"unicode/utf8"

	"qclone/internal/copier"
	"qclone/internal/devstat"
	"qclone/internal/errlog"
	"qclone/internal/plan"
	"qclone/internal/sim"
	"qclone/internal/tuner"
)

func TestFormatNeverPrintsZeroForPositive(t *testing.T) {
	for _, v := range []float64{1e-9, 0.4, 1, 999.4, 999.96, 1e3, 2e6, 499.99e6, 1e12} {
		s := Rate(v)
		if strings.HasPrefix(s, "0 ") || strings.HasPrefix(s, "0.00") {
			t.Errorf("Rate(%v) = %q", v, s)
		}
	}
	cases := map[int64]string{0: "0 B", 999: "999 B", 1000: "1.00 kB", 1_234_567: "1.23 MB", 22_700_000_000: "22.7 GB", 999_960: "1.00 MB"}
	for n, want := range cases {
		if got := Bytes(n); got != want {
			t.Errorf("Bytes(%d) = %q, want %q", n, got, want)
		}
	}
	if got := Count(1234567); got != "1,234,567" {
		t.Errorf("Count = %q", got)
	}
	if got := Clock(3*time.Hour + 4*time.Minute + 5*time.Second); got != "3:04:05" {
		t.Errorf("Clock = %q", got)
	}
	if got := Percent(0.99999); got != "99.9%" {
		t.Errorf("Percent(0.99999) = %q; must not round up to 100%% before the end", got)
	}
	if got := Clean("a\x1b[2Jb\nc"); got != "a?[2Jb?c" {
		t.Errorf("Clean = %q", got)
	}
}

func fakeSnapshot(now time.Time) copier.Snapshot {
	start := now.Add(-95 * time.Second)
	return copier.Snapshot{
		Now: now, Start: start,
		FilesTotal: 5678, FilesDone: 1234, FilesSkipped: 312, FilesFailed: 2,
		BytesTotal: 22_700_000_000, BytesDone: 10_200_000_000, BytesSkipped: 4e9, BytesFailed: 3e6,
		Rate: 7.9e6, RateOK: true, Avg: 13.8e6, Peak: 498e6, Idle: 7 * time.Second,
		Active: []copier.Active{
			{Show: "video/2009/an-old-tape-rip-with-a-long-name.mov", Size: 3.4e9, Done: 1.2e9, Rate: 7.1e6, RateOK: true, Age: 80 * time.Second},
			{Show: "photos/2011/IMG_4400.CR2", Size: 25e6, Done: 1e6, Age: 4 * time.Second},
			{Show: "photos/2011/IMG_4401.CR2", Size: 25e6, Age: 500 * time.Millisecond},
			{Show: "photos/2011/IMG_4402.CR2", Size: 25e6, Age: 200 * time.Millisecond},
			{Show: "photos/2011/IMG_4403.CR2", Size: 25e6, Age: 100 * time.Millisecond},
		},
		Tuner: tuner.Status{
			Mode: "testing", Readers: 16, Base: 8, Candidate: 16, BaseRate: 412e6, Rate: 398e6,
			History: []tuner.Decision{{At: 40 * time.Second, From: 4, To: 8, Gain: 0.38, Kept: true, Note: "kept"}},
			Changes: 2,
		},
		SlowTuner: tuner.Status{Mode: "holding", Readers: 12, NextCheck: 40 * time.Second,
			History: []tuner.Decision{{At: 60 * time.Second, From: 12, To: 16, Gain: 0.01, Note: "not kept"}}},
		Queue: 32, QueueHow: "measured", SlowLane: 12, InFly: 16, InSlow: 12, InTry: 3, Reading: 31, Stuck: 15, PeakStuck: 20, Quarantined: 41, Chunk: 256 << 10,
		Devices: []copier.DeviceView{
			{Role: "source", OK: true, Info: devInfo("disk4", "Samsung SSD 840 EVO 1TB", "USB", "Solid State"), Rates: rates(7.9e6, 0, 31, 412*time.Millisecond, 12.9)},
			{Role: "dest", OK: true, Info: devInfo("disk0", "APPLE SSD AP8192Z", "Apple Fabric", "Solid State"), Rates: rates(0, 7.9e6, 31, 0, 0.3)},
		},
		Errors: 2, ErrorFile: "20261012-141530-qclone-errors.txt", LastError: "read at byte 4194304 /Volumes/Old/photos/x.jpg: input/output error (3 tries)",
	}
}

func checkFrame(t *testing.T, lines []string, w, h int, what string) {
	t.Helper()
	if len(lines) > h {
		t.Errorf("%s: %d lines for a %d-row terminal", what, len(lines), h)
	}
	for i, l := range lines {
		vis := stripANSI(l)
		if n := utf8.RuneCountInString(vis); n > w {
			t.Errorf("%s: line %d is %d wide on a %d-column terminal: %q", what, i, n, w, vis)
		}
		for _, r := range vis {
			if r > 0x7e || r < 0x20 {
				t.Errorf("%s: line %d has non-ASCII %q: %q", what, i, r, vis)
				break
			}
		}
	}
}

func TestFramesFitEveryTerminal(t *testing.T) {
	now := time.Now()
	s := fakeSnapshot(now)
	h := NewHistory(s.Start)
	for i := 0; i <= 95; i++ {
		r := 498e6
		if (i/20)%2 == 1 {
			r = 2.1e6 + float64(i)*5e4
		}
		h.Record(s.Start.Add(time.Duration(i)*time.Second), r, true, 2+(i/20%2)*11)
	}
	sizes := [][2]int{{80, 24}, {100, 40}, {132, 50}, {200, 60}, {300, 100}}
	for w := 20; w < 80; w++ { // every narrow width: no panics, nothing too wide
		sizes = append(sizes, [2]int{w, 10 + w/3})
	}
	for _, size := range sizes {
		for _, color := range []bool{false, true} {
			for _, done := range []bool{false, true} {
				s.Done, s.Canceled = done, done
				f := Frame{W: size[0], H: size[1], Color: color, Sources: []string{"/Volumes/Old/photos", "/Volumes/Old/video/"}, Dst: "/Users/q/rescue"}
				checkFrame(t, Render(f, s, h), min(size[0], 160), size[1], fmt.Sprintf("%dx%d color=%v done=%v", size[0], size[1], color, done))
			}
		}
	}
}

// Runs a real copy against the simulated degraded drive and checks every
// frame. With QCLONE_FRAMES=FILE set, also writes the frames there as text.
func TestFramesDuringSimulatedCopy(t *testing.T) {
	base := t.TempDir()
	src := filepath.Join(base, "src")
	for _, f := range []struct {
		p string
		n int
	}{{"old-photos/a.jpg", 3 << 20}, {"old-photos/b.jpg", 3 << 20}, {"video/clip.mov", 80 << 20}, {"recent/n.txt", 100000}} {
		os.MkdirAll(filepath.Dir(filepath.Join(src, f.p)), 0o755)
		os.WriteFile(filepath.Join(src, f.p), make([]byte, f.n), 0o644)
	}
	p, err := plan.Resolve([]string{src + "/", filepath.Join(base, "dst")})
	if err != nil {
		t.Fatal(err)
	}
	errs := errlog.New(filepath.Join(base, "e.txt"), nil, time.Now())
	eng := copier.New(p, copier.Options{Readers: 4, Tuner: tuner.DefaultConfig(), SlowLane: 4, Chunk: 1 << 20, ModifyWindow: time.Second, Retries: 3, Errors: errs, Sim: sim.NewDevice(sim.Degraded())})
	hist := NewHistory(eng.Snapshot().Start)
	done := make(chan struct{})
	go func() { eng.Run(context.Background()); close(done) }()
	var dump *os.File
	if out := os.Getenv("QCLONE_FRAMES"); out != "" {
		dump, _ = os.Create(out)
		defer dump.Close()
	}
	f := Frame{W: 110, H: 44, Sources: []string{src + "/"}, Dst: filepath.Join(base, "dst")}
	tick := time.NewTicker(250 * time.Millisecond)
	defer tick.Stop()
	frames := 0
	for running := true; running; {
		select {
		case <-done:
			running = false
		case <-tick.C:
		}
		s := eng.Snapshot()
		hist.Record(s.Now, s.Rate, s.RateOK && s.RateSettled, s.Reading)
		lines := Render(f, s, hist)
		checkFrame(t, lines, f.W, f.H, fmt.Sprintf("frame %d", frames))
		if s.BytesDone > 0 && !s.Done {
			joined := strings.Join(lines, "\n")
			if strings.Contains(joined, " 0 B/s") || !s.RateOK || s.Rate <= 0 || math.IsNaN(s.Rate) {
				t.Errorf("frame %d shows no positive rate", frames)
			}
		}
		if dump != nil && (frames%8 == 0 || !running) {
			fmt.Fprintf(dump, "----- frame %d (%.1fs)\n%s\n", frames, s.Now.Sub(s.Start).Seconds(), strings.Join(lines, "\n"))
		}
		frames++
	}
}

func devInfo(name, model, link, medium string) devstat.Info {
	return devstat.Info{Name: name, Model: model, Interconnect: link, Medium: medium}
}

func rates(r, w, iops float64, lat time.Duration, q float64) devstat.Rates {
	return devstat.Rates{ReadBps: r, WriteBps: w, ReadIOPS: iops, WriteIOPS: iops, ReadLatency: lat, QueueDepth: q}
}

func TestLadder(t *testing.T) {
	for _, c := range []struct {
		lo, hi float64
		rows   int
	}{{1.4e6, 525e6, 12}, {1.4e6, 525e6, 4}, {2e6, 8e6, 9}, {50e6, 50e6, 12}, {10e3, 32e6, 1}} {
		b := ladder(c.lo, c.hi, c.rows)
		if len(b) != c.rows+1 {
			t.Errorf("ladder(%g, %g, %d): %d boundaries, want %d", c.lo, c.hi, c.rows, len(b), c.rows+1)
			continue
		}
		lo, hi := c.lo, c.hi
		if hi < 2*lo {
			lo, hi = math.Sqrt(lo*hi)/math.Sqrt2, math.Sqrt(lo*hi)*math.Sqrt2
		}
		if math.Abs(b[0]/lo-1) > 1e-9 || math.Abs(b[c.rows]/hi-1) > 1e-9 {
			t.Errorf("ladder(%g, %g, %d) spans %g..%g, want %g..%g", c.lo, c.hi, c.rows, b[0], b[c.rows], lo, hi)
		}
		for i := 1; i < len(b); i++ {
			if r := b[i] / b[i-1]; math.Abs(r/(b[1]/b[0])-1) > 1e-9 || r <= 1 {
				t.Errorf("ladder(%g, %g, %d): uneven or not rising at %d", c.lo, c.hi, c.rows, i)
			}
		}
	}
}

func TestRescueCountsShown(t *testing.T) {
	s := fakeSnapshot(time.Now())
	s.BytesResumed, s.BadRanges, s.BadBytes, s.BadFiles, s.FilesRescued, s.Rescue = 1_200_000_000, 3, 20480, 2, 1, true
	h := NewHistory(s.Start)
	f := Frame{W: 120, H: 50, Sources: []string{"/Volumes/Old/photos"}, Dst: "/Users/q/rescue"}
	frame := stripANSI(strings.Join(Render(f, s, h), "\n"))
	for _, want := range []string{"1.20 GB resumed from an earlier run", "20.5 kB unreadable (3 spots in 2 files), zero-filled", " rescue"} {
		if !strings.Contains(frame, want) {
			t.Errorf("frame lacks %q", want)
		}
	}
	sum := strings.Join(Summary(s), "\n")
	for _, want := range []string{"1.20 GB carried over from an earlier run", "20.5 kB unreadable in 3 spots, in 2 files", "1 file installed with zeros", "1 file not installed"} {
		if !strings.Contains(sum, want) {
			t.Errorf("summary lacks %q:\n%s", want, sum)
		}
	}
	line := StatusLine(s)
	if !strings.Contains(line, "3 spots") || strings.Contains(line, "/") && strings.Contains(line, "Volumes") {
		t.Errorf("status line %q", line)
	}
	for _, l := range append(Summary(s), line) {
		if strings.Contains(l, "/Volumes") || strings.Contains(l, "/Users") {
			t.Errorf("a path reached stdout text: %q", l)
		}
	}
}

// The chart's scale follows the columns on screen: once a wild stretch has
// scrolled out, the axis narrows to what's left.
func TestChartScaleFollowsTheWindow(t *testing.T) {
	now := time.Now()
	s := fakeSnapshot(now)
	start := now.Add(-3000 * time.Second)
	s.Start = start
	h := NewHistory(start)
	axis := func() string {
		var labels []string
		for _, l := range Render(Frame{W: 110, H: 44}, s, h) {
			v := stripANSI(l)
			if len(v) > 8 && (v[7] == '|' || v[7] == '+') {
				labels = append(labels, strings.TrimSpace(v[:7]))
			}
		}
		return strings.Join(labels, " ")
	}
	for i := 0; i < 100; i++ { // wild: 2 MB/s and 500 MB/s, second by second
		r := 2e6
		if i%2 == 0 {
			r = 500e6
		}
		h.Record(start.Add(time.Duration(i)*time.Second), r, true, 4)
	}
	s.Now = start.Add(100 * time.Second)
	wild := axis()
	for i := 100; i < 3000; i++ { // then a long, steady 50 MB/s; the chart shows the last 30 minutes
		h.Record(start.Add(time.Duration(i)*time.Second), 50e6, true, 4)
	}
	s.Now = start.Add(3000 * time.Second)
	if steady := axis(); steady == wild || strings.Contains(" "+steady+" ", " 1.7M ") {
		t.Fatalf("the axis didn't follow the window:\n wild   %s\n steady %s", wild, steady)
	}
}

// The chart's height only grows: with fewer files in flight it takes the
// room, and keeps it when files come back (the file list gives up lines).
func TestChartHeightOnlyGrows(t *testing.T) {
	s := fakeSnapshot(time.Now())
	h := NewHistory(s.Start)
	for i := 0; i <= 95; i++ {
		h.Record(s.Start.Add(time.Duration(i)*time.Second), 2e6+float64(i)*1e5, true, 8)
	}
	f := Frame{W: 110, H: 40}
	rows := func() int {
		lines := Render(f, s, h)
		checkFrame(t, lines, f.W, f.H, "frame")
		n := 0
		for _, l := range lines {
			if v := stripANSI(l); len(v) > 8 && v[7] == '|' {
				n++
			}
		}
		return n
	}
	files := s.Active
	busy := rows()
	s.Active = nil
	idle := rows()
	s.Active = files
	again := rows()
	t.Logf("chart rows: %d with %d files, %d with none, %d with them back", busy, len(files), idle, again)
	if idle <= busy {
		t.Errorf("with no files the chart had %d rows, no more than the %d it had with files", idle, busy)
	}
	if again != idle {
		t.Errorf("the chart went from %d rows to %d when the files came back; it should keep its height", idle, again)
	}
}

// The file list runs furthest along first. Quarantined and parked files are
// grayed out, a file reading fresh data after being slow is green, and a file
// quarantined for sinkAfter frames in a row goes to the bottom.
func TestFileListOrder(t *testing.T) {
	s := fakeSnapshot(time.Now())
	s.Active = []copier.Active{
		{Show: "b-reading-20.bin", Size: 100, Done: 20, Reading: true, Age: time.Minute},
		{Show: "c-quarantined-50.bin", Size: 100, Done: 50, Quarantined: true, Reading: true, Age: time.Minute},
		{Show: "a-reading-80.bin", Size: 100, Done: 80, Reading: true, Age: time.Minute},
		{Show: "e-quarantined-10.bin", Size: 100, Done: 10, Quarantined: true, Age: time.Minute},
		{Show: "d-parked-90.bin", Size: 100, Done: 90, Age: time.Minute},
		{Show: "f-recovered-30.bin", Size: 100, Done: 30, Reading: true, Recovered: true, Age: time.Minute},
	}
	h := NewHistory(s.Start)
	f := Frame{W: 120, H: 60, Color: true}
	order := func() (names []string, color map[string]string) {
		color = map[string]string{}
		for _, l := range Render(f, s, h) {
			for _, a := range s.Active {
				if strings.Contains(l, a.Show) {
					k := a.Show[:1]
					names = append(names, k)
					switch {
					case strings.Contains(l, "\x1b[90m"+a.Show):
						color[k] = "gray"
					case strings.Contains(l, "\x1b[32m"+a.Show):
						color[k] = "green"
					default:
						color[k] = "plain"
					}
				}
			}
		}
		return names, color
	}
	names, color := order()
	if got := strings.Join(names, ""); got != "dacfbe" {
		t.Errorf("first frame: order %s, want by progress: dacfbe", got)
	}
	for k, want := range map[string]string{"a": "plain", "b": "plain", "c": "gray", "d": "gray", "e": "gray", "f": "green"} {
		if color[k] != want {
			t.Errorf("file %s is %s, want %s", k, color[k], want)
		}
	}
	for i := 2; i < sinkAfter; i++ {
		order()
	}
	if names, _ := order(); strings.Join(names, "") != "dafbce" {
		t.Errorf("after %d frames quarantined: order %s, want the quarantined ones last: dafbce", sinkAfter, strings.Join(names, ""))
	}
	s.Active[1].Quarantined, s.Active[1].Recovered = false, true // c is back in fresh data
	if names, color := order(); strings.Join(names, "") != "dacfbe" || color["c"] != "green" {
		t.Errorf("once c is out of quarantine: order %s, c %s; want dacfbe, c green", strings.Join(names, ""), color["c"])
	}
	s.Active[5].Recovered, s.Active[5].Quarantined = false, true // f drops back into old data
	if _, color := order(); color["f"] != "gray" {
		t.Errorf("f back in quarantine is %s, want gray", color["f"])
	}
}

// The chart starts at the first second with a rate, and once there are more
// seconds than columns, every column is used.
func TestChartFillsItsWidth(t *testing.T) {
	start := time.Now().Add(-time.Hour)
	h := NewHistory(start)
	for i := 0; i < 600; i++ { // ten minutes of scanning: nothing copied
		h.Record(start.Add(time.Duration(i)*time.Second), 0, false, 0)
	}
	for i := 600; i < 900; i++ {
		h.Record(start.Add(time.Duration(i)*time.Second), 3e6, true, 32)
	}
	cols, per, span := h.window(100)
	if span != 300 || math.Abs(per-3) > 1e-9 {
		t.Errorf("span %d s at %.2f s per column, want the 300 s since the first byte at 3", span, per)
	}
	for i, c := range cols {
		if c.rate <= 0 || c.readers != 32 {
			t.Fatalf("column %d empty (rate %g, readers %d); every column should be in use", i, c.rate, c.readers)
		}
	}
	cols, per, span = h.window(1000) // more columns than seconds: one second each, right-aligned
	if span != 300 || per != 1 || cols[699].rate != 0 || cols[700].rate <= 0 {
		t.Errorf("with 1000 columns: span %d, per %g, columns 699/700 %g/%g", span, per, cols[699].rate, cols[700].rate)
	}
}

func TestRateColLinesUp(t *testing.T) {
	cases := map[float64]string{101e3: "101.0 kB/s", 83.4e3: " 83.4 kB/s", 6.93e3: "  6.9 kB/s", 1.3e6: "  1.3 MB/s",
		999.96e3: "  1.0 MB/s", 500: "500.0  B/s", 1e-6: "  0.1  B/s", 0: "  0.0  B/s"}
	for v, want := range cases {
		got := RateCol(v)
		if got != want {
			t.Errorf("RateCol(%g) = %q, want %q", v, got, want)
		}
		if len(got) != 10 || strings.Index(got, ".") != 3 {
			t.Errorf("RateCol(%g) = %q: want 10 wide with the decimal point at 3, like every other", v, got)
		}
	}
}

func TestLeftCol(t *testing.T) {
	cases := map[int64]string{0: "0 kB", 300: "1 kB", 262_144: "262 kB", 999_499: "999 kB", 999_500: "1 MB", 2_880_000: "3 MB",
		1_880_000_000: "1,880 MB", 23_456_789_000_000: "23,456,789 MB"}
	for n, want := range cases {
		got := LeftCol(n)
		if strings.TrimLeft(got, " ") != want || len(got) != LeftColW {
			t.Errorf("LeftCol(%d) = %q, want %q right-aligned in %d", n, got, want, LeftColW)
		}
	}
}

func TestSizeCol(t *testing.T) {
	cases := map[int64]string{
		0: "  0.0 kB", 300: "  0.3 kB", 3_000: "  3.0 kB", 262_144: "262.1 kB", 999_949: "999.9 kB", 999_950: "  1.0 MB",
		25_000_000: " 25.0 MB", 384 << 20: "402.7 MB", 3_400_000_000: "  3.4 GB", 1_880_000_000: "  1.9 GB",
		10_700_000_000: " 10.7 GB", 4_000_000_000_000: "  4.0 TB",
	}
	for n, want := range cases {
		if got := SizeCol(n); got != want {
			t.Errorf("SizeCol(%d) = %q, want %q", n, got, want)
		}
	}
}

func TestFitPath(t *testing.T) {
	long := "photos/2011/a-ridiculously-long-file-name-from-a-camera-export-0001.jpg"
	got := FitPath(long, 50)
	if utf8.RuneCountInString(got) != 50 || !strings.HasPrefix(got, "photos/2011/a-ridic") || !strings.HasSuffix(got, "export-0001.jpg") || !strings.Contains(got, "...") {
		t.Errorf("FitPath(long name, 50) = %q: want the folders whole, the name's start and end around ...", got)
	}
	deep := "a/b/c/d/e/f/g/h/i/j/k/l/m/n/o/p/q/r/s/t/u/v/w/x/y/z/a-long-file-name-here-xxxxxxxxxx.mov"
	got = FitPath(deep, 40)
	if utf8.RuneCountInString(got) > 40 || !strings.HasPrefix(got, "a/b/") || !strings.Contains(got, "/.../") || !strings.HasSuffix(got, ".mov") {
		t.Errorf("FitPath(deep, 40) = %q: want the top folders, then .../, then the name's start and end", got)
	}
	if got := FitPath("short/name.txt", 40); got != "short/name.txt" {
		t.Errorf("a path that fits changed: %q", got)
	}
	for n := 0; n < 90; n++ {
		for _, p := range []string{long, deep, "x", "dir/" + strings.Repeat("y", 200), strings.Repeat("d/", 50) + "f"} {
			if got := FitPath(p, n); utf8.RuneCountInString(got) > n {
				t.Fatalf("FitPath(%q, %d) = %q, %d columns", p, n, got, utf8.RuneCountInString(got))
			}
		}
	}
}

// The file list's rate and size columns line up whatever the units.
func TestFileListColumnsLineUp(t *testing.T) {
	s := fakeSnapshot(time.Now())
	s.Active = []copier.Active{
		{Show: "a.bin", Size: 2_910_000, Done: 2_880_000, Rate: 101e3, RateOK: true, Reading: true, Age: time.Minute},
		{Show: "b.bin", Size: 265_000, Done: 262_000, Rate: 6.93e3, RateOK: true, Reading: true, Age: time.Minute},
		{Show: "c.bin", Size: 1_880_000_000, Done: 1_020_000_000, Rate: 1.3e6, RateOK: true, Reading: true, Age: time.Minute},
		{Show: "d.bin", Size: 3_000, Done: 0, Reading: true, Age: 20 * time.Second},
	}
	var dots, ofs []int
	big := ""
	for _, l := range Render(Frame{W: 140, H: 60}, s, NewHistory(s.Start)) {
		if !strings.Contains(l, ".bin") {
			continue
		}
		if strings.Contains(l, "c.bin") {
			big = stripANSI(l)
		}
		of := strings.Index(l, "B / ")
		ofs = append(ofs, of)
		if i := strings.Index(l, "/s"); i > 0 {
			dots = append(dots, i-strings.LastIndex(l[:i], "."))
		}
		if dots != nil && len(ofs) > 1 && of != ofs[0] {
			t.Errorf("\"B / \" at column %d, want %d like the first row:\n%s", of, ofs[0], l)
		}
	}
	if len(ofs) != 4 {
		t.Fatalf("found %d file rows", len(ofs))
	}
	if !strings.Contains(big, "        860 MB /   1.9 GB ") || strings.Contains(big, " of ") {
		t.Errorf("c.bin should show what it has left to copy over its size, 860 MB /   1.9 GB, the left part 13 wide: %q", big)
	}
	for _, d := range dots {
		if d != dots[0] {
			t.Errorf("rates' decimal points don't line up: %v", dots)
		}
	}
}

// While slow work fills the queue, SLOW says so (not the tuner's R, which
// isn't in force), and once probing has begun a PROBES line says how far the
// pass has got and what it found. The source's disk line gives the size of
// each op, so the chunk can be checked against what macOS sent.
func TestFillAndProbesShown(t *testing.T) {
	now := time.Now()
	s := fakeSnapshot(now)
	s.InFly, s.InTry, s.InSlow, s.InProbe, s.Reading, s.Chunk = 0, 0, 24, 8, 32, 64<<10
	s.Filling, s.Reserve, s.Quarantined = true, 8, 12023
	s.Sweep, s.SweepDone, s.SweepOf, s.Probed, s.ProbedFresh = 2, 5290, 12900, 17_342, 3
	s.Devices[0].Rates = rates(61*65536, 0, 61, 520*time.Millisecond, 31.6)
	h := NewHistory(s.Start)
	f := Frame{W: 120, H: 50, Sources: []string{"/Volumes/Old/photos"}, Dst: "/Users/q/rescue"}
	lines := Render(f, s, h)
	checkFrame(t, lines, 120, 50, "filling")
	joined := stripANSI(strings.Join(lines, "\n"))
	for _, want := range []string{
		"24 slow + 8 probing x 64K",
		"12,023 regions quarantined",
		"SLOW   filling the queue: everything's been tried and nothing is fresh; probes first on 8 slots",
		"PROBES 8 out   pass 2: 41.0% of 12,900 slow regions   17,342 probed, 3 fresh",
		"61 ops/s of 64K",
	} {
		if !strings.Contains(joined, want) {
			t.Errorf("frame lacks %q:\n%s", want, joined)
		}
	}
	for w := 20; w < 120; w++ {
		checkFrame(t, Render(Frame{W: w, H: 40, Sources: f.Sources, Dst: f.Dst}, s, h), w, 40, fmt.Sprintf("filling at width %d", w))
	}
	if sum := strings.Join(Summary(s), "\n"); !strings.Contains(sum, "17,342 probes of slow regions, 3 came back fresh") {
		t.Errorf("summary lacks the probes:\n%s", sum)
	}
}

// Each file's bar is drawn in dashes, [------>....]; the TOTAL bar keeps #.
func TestFileBarsAreDashes(t *testing.T) {
	s := fakeSnapshot(time.Now())
	lines := Render(Frame{W: 120, H: 50, Sources: []string{"/Volumes/Old/photos"}, Dst: "/Users/q/rescue"}, s, NewHistory(s.Start))
	var total, file string
	for _, l := range lines {
		v := stripANSI(l)
		switch {
		case strings.Contains(v, " TOTAL "):
			total = v
		case strings.Contains(v, "an-old-tape"):
			file = v
		}
	}
	if !strings.Contains(total, "[#") || !strings.Contains(total, "#>") {
		t.Errorf("TOTAL bar isn't drawn in #: %q", total)
	}
	if !strings.Contains(file, "[-") || !strings.Contains(file, "->.") || strings.Contains(file, "#") {
		t.Errorf("file bar isn't drawn in dashes: %q", file)
	}
}

// Chart cells: ':' full, '.' partly, empty when nothing.
func TestChartGlyphs(t *testing.T) {
	for f, want := range map[float64]byte{-0.3: ' ', 0: ' ', 0.01: '.', 0.5: '.', 0.99: '.', 1: ':'} {
		if got := glyph(f); got != want {
			t.Errorf("glyph(%v) = %q; want %q", f, got, want)
		}
	}
}

// The rate column doesn't move when the widest rate on screen changes, or
// when no file has a rate yet; nor does the size column after the bytes
// left, however big the files on screen.
func TestRateColumnStaysPut(t *testing.T) {
	var huge bool // add a 20 TB file to the list
	at := func(rates ...float64) int {
		s := fakeSnapshot(time.Now())
		s.Active = nil
		for i, r := range rates {
			s.Active = append(s.Active, copier.Active{Show: fmt.Sprintf("f%d.bin", i), Size: 1e6, Done: 5e5, Rate: r, RateOK: r > 0, Reading: true, Age: time.Second})
		}
		if huge {
			s.Active = append(s.Active, copier.Active{Show: "huge.img", Size: 20e12, Done: 1e12, Rate: 2e6, RateOK: true, Reading: true, Age: time.Second})
		}
		for _, l := range Render(Frame{W: 140, H: 60}, s, NewHistory(s.Start)) {
			if v := stripANSI(l); strings.Contains(v, "f0.bin") {
				return strings.Index(v, "B / ")
			}
		}
		return -1
	}
	want := at(90.4e3)
	for _, rates := range [][]float64{{102e3}, {7.9e3, 90.4e3}, {102e3, 8.4e3}, {0}} {
		if got := at(rates...); got != want {
			t.Errorf("rates %v: the next column starts at %d, want %d as with 90.4 kB/s", rates, got, want)
		}
	}
	huge = true
	if got := at(90.4e3); got != want {
		t.Errorf("with a 20 TB file on screen, the size column starts at %d, want %d", got, want)
	}
}

// v6's lines: the phase of a spinning source in place of the readers, the
// buffer, and a problem; at every width. No signing or mismatch line: those
// went with the hash records (qclone-v7.3 section 6).
func TestV6LinesShown(t *testing.T) {
	now := time.Now()
	s := fakeSnapshot(now)
	s.Phase, s.SkippedRanges, s.SkippedBytes, s.SkipSize, s.Sweeps = "sweep", 41, 2_300_000_000, 64<<20, 2
	s.Ordered, s.Layout, s.BufferHeld, s.BufferRAM, s.ScratchHeld, s.ScratchCap, s.Batches = true, "finder", 9_800_000_000, 17_100_000_000, 0, 931_000_000_000, 12
	s.Units, s.UnitsIn, s.UnitNow = 40, 7, "Photos/2019/"
	s.Verified = 1400
	s.SrcProblem = "a read took over 500ms: skipping ahead"
	h := NewHistory(s.Start)
	f := Frame{W: 140, H: 50, Sources: []string{"/Volumes/Old"}, Dst: "/Volumes/New"}
	lines := Render(f, s, h)
	checkFrame(t, lines, 140, 50, "v6")
	joined := stripANSI(strings.Join(lines, "\n"))
	for _, want := range []string{
		"PHASE  sweep   41 ranges skipped, 2.30 GB   skip 67.1 MB   sweep 2",
		"BUFFER RAM 9.80 GB of 17.1 GB   scratch 0 B of 931 GB   unit 7 of 40: Photos/2019/   finder layout, 12 batches",
		"PROBLEM source: a read took over 500ms: skipping ahead; nothing is written to it",
	} {
		if !strings.Contains(joined, want) {
			t.Errorf("frame lacks %q:\n%s", want, joined)
		}
	}
	if strings.Contains(joined, "SIGN") || strings.Contains(joined, "MISMATCH") {
		t.Error("a signing or mismatch line is still drawn")
	}
	if strings.Contains(joined, "FLYING") || strings.Contains(joined, "READS") {
		t.Error("v5's lanes shown for a spinning source")
	}
	for w := 20; w < 140; w++ {
		checkFrame(t, Render(Frame{W: w, H: 40, Sources: f.Sources, Dst: f.Dst}, s, h), w, 40, fmt.Sprintf("v6 at width %d", w))
	}
	sum := strings.Join(Summary(s), "\n")
	for _, want := range []string{"spinning source: 2 sweeps, 41 ranges skipped", "written in the finder layout", "1,400 files read back from the destination and checked (--verify)"} {
		if !strings.Contains(sum, want) {
			t.Errorf("summary lacks %q:\n%s", want, sum)
		}
	}
	if strings.Contains(sum, "hash") || strings.Contains(sum, "sign") {
		t.Errorf("summary still mentions hashes or signing:\n%s", sum)
	}
	if st := StatusLine(s); !strings.Contains(st, "phase sweep") || strings.Contains(st, "Photos") {
		t.Errorf("status line: %q", st)
	}
}

// The modes that walk folders without copying draw copy mode's display: a
// header naming the mode and the folder, the mode's own lines under the
// totals, its own Ctrl-C footer; the metadata-only modes count entries, not
// bytes, and read nothing, so they have no reader lines. At every width.
func TestModeFrames(t *testing.T) {
	now := time.Now()
	for _, c := range []struct {
		mode, unit, header, extra, footer string
	}{
		{"scan", "", "scan", "1,234 chunks", "writes what was counted, marked partial"},
		{"files-only", "", "scan, files only", "memory 1 GB", "writes what was counted"},
		{"study", "", "mask study", "6 mask candidates", "writes what was counted"},
		{"remove", "entries", "remove-revfs-xattrs", "records on 3 files", "what was removed stays removed"},
		{"survey", "entries", "survey", "file system apfs", "Ctrl-C stops"},
	} {
		s := fakeSnapshot(now)
		s.Mode, s.Unit = c.mode, c.unit
		s.Extra = []string{c.extra + " and more", "a second line"}
		label := map[string]string{"scan": "SCAN   ", "files-only": "SCAN   ", "study": "STUDY  ", "remove": "XATTRS ", "survey": "SURVEY "}[c.mode]
		if c.unit == "entries" {
			s.Active = []copier.Active{{Show: "Photos/2019/IMG_4400.CR2", Reading: true}}
		}
		h := NewHistory(s.Start)
		h.Record(now.Add(-2*time.Second), 900, true, 1)
		f := Frame{W: 120, H: 50, Sources: []string{"/Users/q/Photos"}}
		joined := stripANSI(strings.Join(Render(f, s, h), "\n"))
		for _, want := range []string{" qclone   " + c.header + "  /Users/q/Photos", label + c.extra + " and more", "        a second line", c.footer} {
			if !strings.Contains(joined, want) {
				t.Errorf("%s: the frame lacks %q:\n%s", c.mode, want, joined)
			}
		}
		if first := strings.SplitN(joined, "\n", 2)[0]; strings.Contains(first, "->") || strings.Contains(joined, "partial files are removed") {
			t.Errorf("%s: copy mode's header or footer:\n%s", c.mode, joined)
		}
		if c.unit == "entries" {
			if !strings.Contains(joined, "entries/s") || strings.Contains(joined, "READS") || !strings.Contains(joined, "IMG_4400.CR2") {
				t.Errorf("%s: entries, no reader lines, the entry in hand:\n%s", c.mode, joined)
			}
			if st := StatusLine(s); !strings.Contains(st, "entries") {
				t.Errorf("%s: status line %q", c.mode, st)
			}
		}
		for w := 20; w < 140; w++ {
			checkFrame(t, Render(Frame{W: w, H: 40, Sources: f.Sources}, s, h), w, 40, fmt.Sprintf("%s at width %d", c.mode, w))
		}
		s.Done = true
		if j := stripANSI(strings.Join(Render(f, s, h), "\n")); !strings.Contains(j, "DONE in") {
			t.Errorf("%s: a finished frame doesn't say DONE", c.mode)
		}
	}
}
