package ui

import (
	"fmt"
	"math"
	"strings"
	"time"
	"unicode/utf8"

	"qclone/internal/copier"
	"qclone/internal/tuner"
)

// Frame is the fixed context of the display.
type Frame struct {
	W, H    int
	Color   bool
	Sources []string // as typed
	Dst     string
}

type renderer struct {
	f Frame
	s copier.Snapshot
	h *History
	W int
}

func (r *renderer) nl() *line { return &line{color: r.f.Color} }

const labelW = 8 // " SOURCE " and the chart's "  512M |" prefix

// Render draws one frame as lines, each at most f.W columns wide.
func Render(f Frame, s copier.Snapshot, h *History) []string {
	W := f.W
	if W > 160 {
		W = 160
	}
	if W < 20 {
		W = 20
	}
	r := &renderer{f: f, s: s, h: h, W: W}

	top := append(r.header(), r.total()...)
	top = append(top, r.extra()...)
	tun := r.tuner()
	switch {
	case s.Mode == "remove" || s.Mode == "survey":
		tun = nil // no file data is read
	case s.Phase != "":
		tun = r.spinner() // a spinning source: v5's lanes don't run
	}
	tun = append(tun, r.v6()...)
	disks := r.disks()
	errs := r.errors()
	nActive := len(s.Active)
	if nActive > 4 {
		nActive = 4
	}

	// Height: the chart gets what's left after everything else and a few file
	// lines, and keeps it: its height only grows during a run, so it doesn't
	// jump as files come and go. The file list gives up lines instead, down to
	// one; only a terminal too small for that shrinks the chart.
	H := f.H
	fixed := len(top) + 1 + 1 + 1 + len(tun) + 1 + len(disks) + 1 + 1 + nActive + 1 + len(errs) + 1
	if len(tun) == 0 {
		fixed--
	}
	tall := H - fixed - 1 // the chart's rows and the readers strip's
	most := tall + max(nActive-1, 0)
	if h != nil {
		tall = max(tall, h.chartRoom)
	}
	tall = min(tall, most, 12+3)
	if h != nil {
		h.chartRoom = tall
	}
	readerRows := 3
	chartRows := tall - readerRows
	if chartRows < 4 {
		readerRows = 0
		chartRows = tall
	}
	var out []*line
	add := func(ls ...*line) { out = append(out, ls...) }
	blank := func() { add(r.nl()) }

	add(top...)
	blank()
	add(r.speedHeader())
	if chartRows >= 2 {
		add(r.chart(chartRows, readerRows)...)
	}
	blank()
	if len(tun) > 0 {
		add(tun...)
		blank()
	}
	add(disks...)
	blank()
	room := H - len(out) - 1 - len(errs) - 1
	add(r.files(room)...)
	blank()
	add(errs...)
	if len(out) < H {
		add(r.footer())
	}
	if len(out) > H && H > 0 {
		out = out[:H]
	}
	lines := make([]string, len(out))
	for i, l := range out {
		lines[i] = l.String()
		if l.w > W {
			lines[i] = clip(lines[i], W)
		}
	}
	return lines
}

// clip cuts a line with color codes to w visible characters.
func clip(s string, w int) string {
	var b strings.Builder
	n, esc := 0, false
	for i := 0; i < len(s); {
		if s[i] == 0x1b {
			j := i + 1
			for j < len(s) && !(s[j] >= 'a' && s[j] <= 'z' || s[j] >= 'A' && s[j] <= 'Z') {
				j++
			}
			if j < len(s) {
				j++
			}
			b.WriteString(s[i:j])
			esc = true
			i = j
			continue
		}
		if n == w {
			break
		}
		_, size := utf8.DecodeRuneInString(s[i:])
		b.WriteString(s[i : i+size])
		n++
		i += size
	}
	if esc {
		b.WriteString("\x1b[0m")
	}
	return b.String()
}

func (r *renderer) header() []*line {
	s := r.s
	l := r.nl()
	l.add(inverse, " qclone ")
	if s.Rescue {
		l.add(bred, " rescue")
	}
	l.add(plain, "  ")
	if s.Mode != "" {
		return r.modeHeader(l)
	}
	src := ""
	if len(r.f.Sources) == 1 {
		src = r.f.Sources[0]
	} else {
		src = fmt.Sprintf("%d sources", len(r.f.Sources))
	}
	state := "elapsed " + Clock(s.Now.Sub(s.Start))
	st := plain
	switch {
	case s.Canceled:
		state, st = "CANCELED after "+Clock(s.Now.Sub(s.Start)), byellow
	case s.Done:
		state, st = "DONE in "+Clock(s.Now.Sub(s.Start)), bgreen
	}
	room := r.W - l.w - len(state) - 2 - len(" -> ")
	a, b := Clean(src), Clean(r.f.Dst)
	if len(a)+len(b) > room {
		half := room / 2
		switch {
		case len(a) <= half:
			b = TruncLeft(b, room-len(a))
		case len(b) <= half:
			a = TruncLeft(a, room-len(b))
		default:
			a, b = TruncLeft(a, half), TruncLeft(b, room-half)
		}
	}
	l.add(bold, a).add(gray, " -> ").add(bold, b)
	l.right(st, state, r.W)
	rule := r.nl().add(gray, strings.Repeat("=", r.W))
	return []*line{l, rule}
}

// modeHeader is the header of a mode that walks folders without copying:
// what it is, then its folder (or how many).
func (r *renderer) modeHeader(l *line) []*line {
	s := r.s
	l.add(bold, modeName(s.Mode)).add(plain, "  ")
	state := "elapsed " + Clock(s.Now.Sub(s.Start))
	st := plain
	switch {
	case s.Canceled:
		state, st = "STOPPED after "+Clock(s.Now.Sub(s.Start)), byellow
	case s.Done:
		state, st = "DONE in "+Clock(s.Now.Sub(s.Start)), bgreen
	}
	what := fmt.Sprintf("%d folders", len(r.f.Sources))
	if len(r.f.Sources) == 1 {
		what = r.f.Sources[0]
	}
	l.add(bold, TruncLeft(Clean(what), max(r.W-l.w-len(state)-2, 8)))
	l.right(st, state, r.W)
	return []*line{l, r.nl().add(gray, strings.Repeat("=", r.W))}
}

func modeName(m string) string {
	switch m {
	case "files-only":
		return "scan, files only"
	case "study":
		return "mask study"
	case "remove":
		return "remove-revfs-xattrs"
	}
	return m
}

// extra is the mode's own lines, under the totals: the first labeled.
func (r *renderer) extra() []*line {
	s := r.s
	var out []*line
	label := map[string]string{"scan": " SCAN   ", "files-only": " SCAN   ", "study": " STUDY  ", "remove": " XATTRS ", "survey": " SURVEY "}[s.Mode]
	for i, e := range s.Extra {
		l := r.nl()
		if i == 0 {
			l.add(bcyan, label)
		} else {
			l.pad(labelW)
		}
		l.add(plain, TruncRight(Clean(e), max(r.W-labelW, 8)))
		out = append(out, l)
	}
	return out
}

// rate is a rate in the snapshot's unit.
func (r *renderer) rate(v float64) string {
	if r.s.Unit == "entries" {
		return Count(int64(v+0.5)) + " entries/s"
	}
	return Rate(v)
}

func (r *renderer) total() []*line {
	s := r.s
	if s.Unit == "entries" {
		return r.totalEntries()
	}
	frac := 0.0
	switch {
	case s.BytesTotal > 0:
		frac = float64(s.BytesDone+s.BytesFailed) / float64(s.BytesTotal)
	case s.Done && !s.Canceled:
		frac = 1
	}
	eta := ""
	switch {
	case s.Done:
	case s.Scanning:
		eta = "ETA after scan"
	case s.Avg > 0:
		rem := s.BytesTotal - s.BytesDone - s.BytesFailed
		eta = "ETA " + Clock(time.Duration(float64(rem)/s.Avg*float64(time.Second)))
	default:
		eta = "ETA --:--"
	}
	l := r.nl()
	l.add(bcyan, " TOTAL  ")
	tail := 2 + 6 + 2 + len(eta)
	fill := bgreen
	if s.FilesFailed > 0 {
		fill = byellow
	}
	bar(l, r.W-labelW-tail, frac, fill, "#")
	l.add(bold, fmt.Sprintf("  %6s", Percent(frac)))
	if eta != "" {
		l.add(plain, "  ").add(plain, eta)
	}

	st := r.nl().pad(labelW)
	st.add(bold, Bytes(s.BytesDone)).add(plain, " of ").add(plain, Bytes(s.BytesTotal))
	st.add(gray, "   ").add(bold, Count(s.FilesDone)).add(plain, " of ").add(plain, Count(s.FilesTotal)+" files")
	if s.FilesSkipped > 0 {
		skipped := " unchanged"
		if s.Mode != "" {
			skipped = " unique sizes, not read"
		}
		st.add(gray, "   ").add(plain, Count(s.FilesSkipped)+skipped)
		if s.BytesSkipped > 0 {
			st.add(gray, " ("+Bytes(s.BytesSkipped)+")")
		}
	}
	if s.FilesFailed > 0 {
		failed := " failed"
		if s.Mode != "" {
			failed = " unreadable or changed"
		}
		st.add(gray, "   ").add(bred, Count(s.FilesFailed)+failed)
	}
	if s.Links > 0 {
		st.add(gray, "   ").add(plain, Count(s.Links)+" links")
	}

	if s.Scanning {
		walking := "scanning..."
		if s.Mode != "" {
			walking = "walking..."
		}
		st.add(gray, "   ").add(yellow, walking)
	}
	out := []*line{l, st}
	// Rescue news gets its own line so it is never clipped off the end.
	if s.BytesResumed > 0 || s.BadRanges > 0 {
		rl := r.nl().pad(labelW)
		if s.BytesResumed > 0 {
			rl.add(plain, Bytes(s.BytesResumed)+" resumed from an earlier run")
		}
		if s.BadRanges > 0 {
			if s.BytesResumed > 0 {
				rl.add(gray, "   ")
			}
			rl.add(bred, fmt.Sprintf("%s unreadable (%s in %s)", Bytes(s.BadBytes), plural(int(s.BadRanges), "spot"), plural(int(s.BadFiles), "file")))
			if s.Rescue {
				rl.add(red, ", zero-filled")
			} else {
				rl.add(red, ", those files kept for a rerun")
			}
		}
		out = append(out, rl)
	}
	return out
}

// totalEntries is the totals of a mode that counts entries, not bytes: how
// many it has done of how many there are, once the walk has found them all.
func (r *renderer) totalEntries() []*line {
	s := r.s
	frac := 0.0
	switch {
	case s.Done && !s.Canceled:
		frac = 1
	case !s.Scanning && s.FilesTotal > 0:
		frac = float64(s.FilesDone) / float64(s.FilesTotal)
	}
	l := r.nl().add(bcyan, " TOTAL  ")
	bar(l, r.W-labelW-10, frac, bgreen, "#")
	l.add(bold, fmt.Sprintf("  %6s", Percent(frac)))
	st := r.nl().pad(labelW).add(bold, Count(s.FilesDone)).add(plain, " entries")
	if !s.Scanning && s.FilesTotal > 0 {
		st.add(plain, " of "+Count(s.FilesTotal))
	}
	if s.Scanning && !s.Done {
		st.add(gray, "   ").add(yellow, "walking...")
	}
	return []*line{l, st}
}

func (r *renderer) chartCols() int { return r.W - labelW - 1 }

func (r *renderer) speedHeader() *line {
	s := r.s
	l := r.nl()
	l.add(bcyan, " SPEED  ")
	switch {
	case !s.RateOK && s.Done && s.BadRanges > 0:
		l.add(byellow, "nothing new could be read")
	case !s.RateOK && s.Done:
		if s.Mode != "" {
			l.add(plain, "nothing read")
		} else {
			l.add(plain, "nothing to copy")
		}
	case s.Done:
		l.add(bold, r.rate(s.Avg)).add(plain, " avg")
		if s.Peak > 0 {
			l.add(gray, "   ").add(plain, r.rate(s.Peak)+" peak")
		}
	case !s.RateOK:
		l.add(byellow, "starting...")
	default:
		l.add(bgreen, r.rate(s.Rate)).add(plain, " now")
		if s.Idle > 5*time.Second && !s.Done {
			l.add(yellow, " (no read finished for "+Ago(s.Idle)+")")
		}
		l.add(gray, "   ").add(bold, r.rate(s.Avg)).add(plain, " avg")
		if s.Peak > 0 {
			l.add(gray, "   ").add(plain, r.rate(s.Peak)+" peak")
		}
	}
	_, per, span := r.h.window(r.chartCols())
	if span > 0 {
		each := fmt.Sprintf("%.0fs", per)
		switch {
		case per >= 90:
			each = fmt.Sprintf("%.1fm", per/60)
		case per < 9.95 && per != math.Trunc(per):
			each = fmt.Sprintf("%.1fs", per)
		}
		l.right(gray, fmt.Sprintf("log scale, last %s, %s per column", Span(time.Duration(span)*time.Second), each), r.W)
	}
	return l
}

// glyph is a chart cell filled to fraction f: ':' full, '.' partly, ' '
// empty.
func glyph(f float64) byte {
	switch {
	case f >= 1-1e-9:
		return ':'
	case f > 0:
		return '.'
	}
	return ' '
}

type cell struct {
	st style
	ch byte
}

func emit(l *line, cells []cell) {
	for i := 0; i < len(cells); {
		j := i
		var b []byte
		for j < len(cells) && cells[j].st == cells[i].st {
			b = append(b, cells[j].ch)
			j++
		}
		l.add(cells[i].st, string(b))
		i = j
	}
}

func (r *renderer) chart(rows, readerRows int) []*line {
	cols := r.chartCols()
	cs, _, _ := r.h.window(cols)
	// The scale follows the columns on screen: as fast and slow stretches
	// scroll in and out (or are averaged into wider columns), the axis and the
	// bars change with them. Only the chart's height is kept (Render).
	lo, hi := math.Inf(1), 0.0
	maxR := 1
	for _, c := range cs {
		if c.rate > 0 {
			lo = math.Min(lo, c.rate)
			hi = math.Max(hi, c.rate)
		}
		if c.readers > maxR {
			maxR = c.readers
		}
	}
	var out []*line
	bottom := ""
	if hi == 0 {
		for i := 0; i < rows; i++ {
			l := r.nl().add(gray, fmt.Sprintf("%6s |", ""))
			if i == rows/2 {
				if r.s.Done {
					l.add(gray, "  no data was read")
				} else {
					l.add(gray, "  waiting for the first chunk to land")
				}
			}
			out = append(out, l)
		}
	} else {
		b := ladder(lo/1.2, hi*1.02, rows)
		bottom = Short(b[0])
		for row := len(b) - 2; row >= 0; row-- {
			rlo, rhi := math.Log(b[row]), math.Log(b[row+1])
			l := r.nl().add(gray, fmt.Sprintf("%6s |", Short(b[row+1])))
			cells := make([]cell, cols)
			for i, c := range cs {
				cells[i] = cell{st: plain, ch: ' '}
				if c.rate <= 0 {
					continue
				}
				f := (math.Log(c.rate) - rlo) / (rhi - rlo)
				if f > 1 {
					f = 1
				}
				st := bgreen
				switch ratio := c.rate / hi; {
				case ratio < 0.02:
					st = bred
				case ratio < 0.25:
					st = byellow
				}
				cells[i] = cell{st: st, ch: glyph(f)}
			}
			emit(l, cells)
			out = append(out, l)
		}
	}
	axis := r.nl().add(gray, fmt.Sprintf("%6s +", bottom)+strings.Repeat("-", cols))
	if readerRows > 0 {
		axis = r.nl().add(gray, fmt.Sprintf("%6s +", bottom)+strings.Repeat("-", cols-10)+" readers -")
	}
	out = append(out, axis)
	for row := readerRows - 1; row >= 0; row-- {
		label := ""
		switch row {
		case readerRows - 1:
			label = fmt.Sprintf("%d", maxR)
		case 0:
			label = "1"
		}
		l := r.nl().add(gray, fmt.Sprintf("%6s |", label))
		per := float64(maxR) / float64(readerRows)
		cells := make([]cell, cols)
		for i, c := range cs {
			cells[i] = cell{st: plain, ch: ' '}
			if c.readers > 0 {
				cells[i] = cell{st: cyan, ch: glyph(math.Min(1, (float64(c.readers)-float64(row)*per)/per))}
			}
		}
		emit(l, cells)
		out = append(out, l)
	}
	return out
}

// ladder returns rows+1 row boundaries for a log-scale axis from lo to hi,
// evenly spaced, so every row of the chart's fixed height shows part of the
// range on screen (the labels aren't round numbers). A range narrower than 2x
// is widened to 2x around its middle, so a steady rate still has rows.
func ladder(lo, hi float64, rows int) []float64 {
	if rows < 1 {
		rows = 1
	}
	if hi < lo*2 {
		mid := math.Sqrt(lo * hi)
		lo, hi = mid/math.Sqrt2, mid*math.Sqrt2
	}
	b := make([]float64, rows+1)
	step := math.Log(hi/lo) / float64(rows)
	for i := range b {
		b[i] = lo * math.Exp(step*float64(i))
	}
	b[rows] = hi
	return b
}

// readersText is what's in flight right now, by lane, as in
// "4 flying + 12 slow + 3 trying + 8 probing x 64K".
func readersText(s copier.Snapshot) string {
	var parts []string
	for _, p := range []struct {
		n    int
		what string
	}{{s.InFly, "flying"}, {s.InSlow, "slow"}, {s.InTry, "trying"}, {s.InProbe, "probing"}} {
		if p.n > 0 {
			parts = append(parts, fmt.Sprintf("%d %s", p.n, p.what))
		}
	}
	if len(parts) == 0 {
		return "no reads in flight"
	}
	return strings.Join(parts, " + ") + " x " + Chunk(s.Chunk)
}

// queueText is Q and where it came from.
func queueText(s copier.Snapshot) string {
	switch s.QueueHow {
	case "measured":
		return fmt.Sprintf("queue %d, measured", s.Queue)
	case "default":
		return fmt.Sprintf("queue %d, not measured", s.Queue)
	}
	return fmt.Sprintf("queue %d", s.Queue)
}

func trialText(from, to int, noun string) string {
	dir := "more"
	if to < from {
		dir = "fewer"
	}
	return fmt.Sprintf("%s %s %d -> %d", dir, noun, from, to)
}

func decisionText(d tuner.Decision, noun string) (string, style) {
	what := trialText(d.From, d.To, noun)
	switch d.Note {
	case "kept":
		return fmt.Sprintf("%s: %s, kept", what, Gain(d.Gain)), green
	case "not kept":
		if d.Gain >= 0 {
			return fmt.Sprintf("%s: %s, not worth it", what, Gain(d.Gain)), plain
		}
		return fmt.Sprintf("%s: %s, slower", what, Gain(d.Gain)), plain
	case "too few flying reads":
		return "too few reads to test " + what, gray
	case "starved":
		return "not enough work to test " + what, gray
	}
	return what + ": " + d.Note, plain
}

// tuner is three lines, four once probing has begun: what's in flight and the
// queue; the flying reads' tuner (W); the slow lane's (R), or while slow work
// fills the queue, how much of it; the probes.
func (r *renderer) tuner() []*line {
	s := r.s
	head := r.nl().add(bcyan, " READS  ").add(bold, readersText(s))
	if s.Stuck > 0 {
		head.add(plain, fmt.Sprintf(", %d stuck", s.Stuck))
	}
	right := queueText(s)
	if s.Quarantined > 0 {
		right = fmt.Sprintf("%s %s quarantined, %s", Count(int64(s.Quarantined)), noun(s.Quarantined, "region"), right)
	}
	if head.w+3+len(right) <= r.W {
		head.right(gray, right, r.W)
	}
	fly := r.tunerLine(" FLYING ", s.Tuner, "flying reads", "")
	var slow *line
	if s.Filling {
		slow = r.nl().add(bcyan, " SLOW   ").add(plain, "filling the queue").
			add(gray, fmt.Sprintf(": everything's been tried and nothing is fresh; probes first on %d slots", s.Reserve))
	} else {
		slow = r.tunerLine(" SLOW   ", s.SlowTuner, "slow reads", "no slow lane: the queue is too short to keep one")
	}
	out := []*line{head, fly, slow}
	if s.Sweep > 0 {
		out = append(out, r.probes())
	}
	return out
}

// probes: how many are out, how far the current pass over the slow regions
// has got, and what they've found.
func (r *renderer) probes() *line {
	s := r.s
	l := r.nl().add(bcyan, " PROBES ").add(plain, fmt.Sprintf("%d out", s.InProbe))
	if s.SweepOf > 0 {
		l.add(plain, fmt.Sprintf("   pass %d: ", s.Sweep)).add(bold, Percent(float64(s.SweepDone)/float64(s.SweepOf))).
			add(plain, " of "+Count(int64(s.SweepOf))+" slow "+noun(s.SweepOf, "region"))
	}
	l.add(gray, "   "+Count(s.Probed)+" probed, ")
	if s.ProbedFresh > 0 {
		l.add(bgreen, Count(s.ProbedFresh)+" fresh")
	} else {
		l.add(gray, "none fresh")
	}
	return l
}

// tunerLine shows one tuner: its number and state, the test in progress with
// each arm's rate, or else its last verdict.
func (r *renderer) tunerLine(label string, st tuner.Status, noun, off string) *line {
	l := r.nl().add(bcyan, label)
	mode := st.Mode
	if r.s.Done && mode != "fixed" && mode != "off" {
		mode = "done"
	}
	arm := func(n int, rate float64, final bool) {
		lab := fmt.Sprintf(" [%d: ", n)
		switch {
		case final:
			l.add(plain, lab+Rate(rate)+"]")
		case rate > 0:
			l.add(byellow, lab+"measuring, "+Rate(rate)+"]")
		default:
			l.add(byellow, lab+"measuring]")
		}
	}
	switch mode {
	case "off":
		l.add(gray, off)
		return l
	case "fixed":
		l.add(plain, fmt.Sprintf("%d, fixed", st.Readers))
		return l
	case "warming up":
		l.add(plain, fmt.Sprintf("%d, warming up", st.Readers))
		return l
	case "measuring":
		l.add(plain, fmt.Sprintf("%d, measuring", st.Base))
		arm(st.Base, st.Rate, false)
		return l
	case "testing":
		l.add(plain, "testing ").add(byellow, trialText(st.Base, st.Candidate, noun))
		arm(st.Base, st.BaseRate, true)
		arm(st.Candidate, st.Rate, false)
		return l
	case "waiting for work":
		l.add(plain, fmt.Sprintf("%d", st.Readers)).add(gray, ", waiting for work")
	case "done":
		l.add(plain, fmt.Sprintf("%d, after %s", st.Readers, plural(st.Changes, "change")))
	default:
		l.add(plain, fmt.Sprintf("%d, holding", st.Readers))
		if st.NextCheck > time.Second {
			l.add(gray, " (next check in "+Ago(st.NextCheck)+")")
		}
	}
	if n := len(st.History); n > 0 {
		d := st.History[n-1]
		txt, sty := decisionText(d, noun)
		l.add(gray, "   last: ").add(sty, txt).add(gray, ", "+Ago(r.s.Now.Sub(r.s.Start)-d.At)+" ago")
	}
	return l
}

func medium(m string) string {
	switch m {
	case "Solid State":
		return "SSD"
	case "Rotational":
		return "HDD"
	}
	return m
}

func (r *renderer) disks() []*line {
	var single []*line
	fits := true
	for _, d := range r.s.Devices {
		one := r.nl()
		r.diskName(one, d)
		one.add(plain, "   ")
		r.diskStats(one, d)
		fits = fits && one.w <= r.W
		single = append(single, one)
	}
	if fits {
		return single
	}
	var out []*line
	for _, d := range r.s.Devices {
		l, m := r.nl(), r.nl().pad(labelW)
		r.diskName(l, d)
		r.diskStats(m, d)
		out = append(out, l, m)
	}
	return out
}

func (r *renderer) diskName(l *line, d copier.DeviceView) {
	role := map[string]string{"source": " SOURCE ", "dest": " DEST   ", "source+dest": " DISK   "}[d.Role]
	l.add(bcyan, role).add(bold, d.Info.Name)
	var desc []string
	for _, p := range []string{d.Info.Model, d.Info.Interconnect, medium(d.Info.Medium)} {
		if p != "" {
			desc = append(desc, p)
		}
	}
	l.add(plain, "  "+strings.Join(desc, ", "))
}

func (r *renderer) diskStats(m *line, d copier.DeviceView) {
	if !d.OK {
		m.add(gray, "measuring...")
		return
	}
	if d.Idle {
		m.add(gray, "idle for "+Ago(d.Window))
		if d.Errors > 0 || d.Retries > 0 {
			m.add(bred, fmt.Sprintf("  errors %d  retries %d", d.Errors, d.Retries))
		}
		return
	}
	rt := d.Rates
	if d.Role != "dest" {
		m.add(plain, "read ").add(bold, Rate(rt.ReadBps)).add(plain, fmt.Sprintf(", %.0f ops/s", rt.ReadIOPS))
		if rt.ReadIOPS >= 1 {
			m.add(plain, " of "+OpSize(rt.ReadBps/rt.ReadIOPS)) // bytes per command: what macOS cut the reads to
		}
		if rt.ReadLatency > 0 {
			m.add(plain, "  "+latency(rt.ReadLatency)+" each")
		}
	}
	if d.Role != "source" {
		if d.Role != "dest" {
			m.add(gray, "   ")
		}
		m.add(plain, "write ").add(bold, Rate(rt.WriteBps)).add(plain, fmt.Sprintf(", %.0f ops/s", rt.WriteIOPS))
	}
	m.add(plain, fmt.Sprintf("  queue %.1f", rt.QueueDepth))
	es := gray
	if d.Errors > 0 || d.Retries > 0 {
		es = bred
	}
	m.add(es, fmt.Sprintf("  errors %d  retries %d", d.Errors, d.Retries))
}

func noun(n int, word string) string {
	if n == 1 {
		return word
	}
	return word + "s"
}

func plural(n int, word string) string {
	if n == 1 {
		return "1 " + word
	}
	return fmt.Sprintf("%d %ss", n, word)
}

func latency(d time.Duration) string {
	switch {
	case d < time.Millisecond:
		return fmt.Sprintf("%.0f us", float64(d)/1e3)
	case d < 10*time.Millisecond:
		return fmt.Sprintf("%.1f ms", float64(d)/1e6)
	case d < time.Second:
		return fmt.Sprintf("%.0f ms", float64(d)/1e6)
	}
	return fmt.Sprintf("%.1f s", d.Seconds())
}

func (r *renderer) files(room int) []*line {
	s := r.s
	head := r.nl().add(bcyan, " FILES  ")
	switch {
	case len(s.Active) > 0 && s.Unit == "entries":
		head.add(plain, "working on")
	case len(s.Active) > 0:
		head.add(plain, fmt.Sprintf("%s on %s", plural(s.Reading, "read"), plural(len(s.Active), "file")))
		q := 0
		for _, a := range s.Active {
			if a.Quarantined {
				q++
			}
		}
		if q > 0 {
			head.add(gray, fmt.Sprintf(", %d quarantined", q))
		}
	case s.Done:
		head.add(plain, "finished")
	case s.Scanning:
		head.add(yellow, "scanning...")
	default:
		head.add(gray, "idle")
	}
	out := []*line{head}
	if room < 2 {
		return out
	}
	if s.Unit == "entries" { // the entry in hand: no bytes, no bar
		for i, a := range s.Active {
			if i >= room-1 {
				break
			}
			out = append(out, r.nl().add(plain, "  "+FitPath(Clean(a.Show), r.W-2)))
		}
		return out
	}
	n := len(s.Active)
	show := n
	if show > room-1 {
		show = room - 2
		if show < 1 {
			show = 1
		}
	}
	barW := 22
	if r.W < 90 {
		barW = 12
	}
	// Furthest along first; quarantined files sink after a while. A file
	// that's quarantined, or has no read in flight (parked behind others),
	// is grayed out; one that was slow and is reading fresh data again is
	// green, until it's quarantined again.
	//
	// The rate and size columns are right-aligned to the widest value on
	// screen: rates with one decimal and units of one width; the bytes each
	// file has left to copy (what the slow lane picks by) in MB with
	// thousands commas (kB under 1 MB), as wide as 99 TB; then "/" and its
	// size, short.
	type row struct {
		a                 copier.Active
		frac              float64
		rate, left, size  string
		rateSt, num, name style
		fill              style
	}
	var rows []row
	wRate, wLeft, wSize := len(RateCol(0)), 0, 0 // the rate column is as wide as a rate even when none shows, so it never moves
	for _, a := range r.h.sortFiles(s.Active)[:show] {
		w := row{a: a, left: LeftCol(max(a.Size-a.Done, 0)), size: SizeCol(a.Size)}
		if a.Size > 0 {
			w.frac = float64(a.Done) / float64(a.Size)
		}
		idle := a.Quarantined || !a.Reading
		w.fill, w.num, w.name = green, bold, plain
		switch {
		case a.Recovered:
			w.fill, w.num, w.name = green, bgreen, green
		case idle:
			w.fill, w.num, w.name = gray, gray, gray
		}
		switch {
		case a.RateOK:
			w.rate, w.rateSt = RateCol(a.Rate), w.num
		case a.Age < 1500*time.Millisecond:
			w.rate, w.rateSt = "starting", gray
		case idle:
			w.rate, w.rateSt = "wait "+Ago(a.Age), gray
		default:
			w.rate, w.rateSt = "wait "+Ago(a.Age), yellow
		}
		wRate = max(wRate, len(w.rate))
		wLeft = max(wLeft, len(w.left))
		wSize = max(wSize, len(w.size))
		rows = append(rows, w)
	}
	for _, w := range rows {
		l := r.nl().add(plain, "  ")
		bar(l, barW, w.frac, w.fill, "-")
		l.add(w.name, fmt.Sprintf(" %6s  ", Percent(w.frac)))
		l.add(w.rateSt, fmt.Sprintf("%*s", wRate, w.rate))
		l.add(gray, fmt.Sprintf("  %*s / %*s  ", wLeft, w.left, wSize, w.size))
		l.add(w.name, FitPath(Clean(w.a.Show), r.W-l.w))
		out = append(out, l)
	}
	if show < n {
		out = append(out, r.nl().add(gray, fmt.Sprintf("  ... and %d more", n-show)))
	}
	return out
}

func (r *renderer) errors() []*line {
	s := r.s
	l := r.nl().add(bcyan, " ERRORS ")
	if s.Errors == 0 {
		l.add(gray, "none")
		return []*line{l}
	}
	l.add(bred, Count(s.Errors)).add(plain, " -> ").add(bold, TruncLeft(Clean(s.ErrorFile), r.W-l.w-4))
	m := r.nl().pad(labelW).add(gray, "last: ")
	m.add(red, TruncRight(Clean(s.LastError), r.W-m.w))
	return []*line{l, m}
}

func (r *renderer) footer() *line {
	l := r.nl()
	if r.s.Done {
		return l
	}
	text := " Ctrl-C stops cleanly (reads in flight finish, partial files are removed); twice quits now"
	switch r.s.Mode {
	case "scan", "files-only", "study":
		text = " Ctrl-C stops cleanly and writes what was counted, marked partial; twice stops waiting for reads; three times quits now"
	case "remove":
		text = " Ctrl-C stops after the entry in hand; what was removed stays removed, and a rerun finishes"
	case "survey":
		text = " Ctrl-C stops"
	}
	return l.add(gray, TruncRight(text, r.W))
}
